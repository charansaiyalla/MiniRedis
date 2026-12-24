#pragma once

// Promotion coordination (docs/replication.md, "Coordinated promotion"):
// which node may be the primary of a replication group, decided by a fixed
// set of voter nodes (MINIREDIS_CLUSTER_VOTERS, the same list on every
// node) instead of by each node's own view of the cluster.
//
//   Epochs    Every primary of a group owns one epoch. A promotion asks
//             the voters for a new, higher epoch; each voter promises an
//             epoch of a group to at most one node, writes that promise to
//             disk before answering, and never takes it back. A node that
//             gets a majority (the quorum) of promises owns the epoch: two
//             majorities always share a voter, so two nodes cannot both win
//             the same epoch.
//
//   Leases    A primary may accept writes only while it holds a write lease:
//             a majority of voters confirmed, within the last lease period,
//             that it still owns its epoch. A voter that confirmed a lease
//             refuses to vote for another node of that group until the
//             lease has run out (FORCE makes the vote wait for it instead),
//             and once it promised a newer epoch it refuses to renew the old
//             one. So a primary that was replaced loses its lease before the
//             new primary starts, even if it never hears about the new one.
//
//   Basis     A vote request names the epoch the candidate saw last. A voter
//             that already promised a newer epoch to another node refuses
//             it: of several promotions started from the same view, at most
//             one wins, even when their requests arrive at the same moment.
//
//   Commit    A write changes the store only if the lease is valid at its
//             commit point: a check under the storage engine's lock, in the
//             same critical section as the change (StorageEngine::
//             setWriteGuard). A write that waited past the lease's end is
//             refused and changes nothing.
//
// Assumptions (docs/replication.md, "Assumptions and what is not
// guaranteed"): lease clocks run at about the same rate on every node (a
// voter keeps a lease 50% longer than the primary counts on it, which covers
// rate differences up to that much; the clocks need not agree on the time);
// a voter's cluster directory survives its restarts and is never rolled
// back (a voter that loses votes.state may promise an epoch twice); and the
// lease clock (LeaseClock) does not stop while real time goes on.
//
// These classes only decide; ClusterNode does the messaging, the locking and
// the writing to disk.

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include "cluster/ClusterTypes.hpp"

namespace miniredis::cluster {

// The clock of votes and write leases: monotonic, and, unlike
// std::chrono::steady_clock on Linux, it keeps counting while the machine
// is suspended, so a primary whose host slept wakes up with its lease
// expired instead of trusting it for the time it slept. Linux:
// CLOCK_BOOTTIME; Windows: interrupt time (QueryInterruptTimePrecise, which
// includes sleep and hibernation); elsewhere std::chrono::steady_clock.
struct LeaseClock {
    using duration = std::chrono::nanoseconds;
    using rep = duration::rep;
    using period = duration::period;
    using time_point = std::chrono::time_point<LeaseClock>;
    static constexpr bool is_steady = true;
    [[nodiscard]] static time_point now() noexcept;
    // Which source now() reads, for logs and diagnostics.
    [[nodiscard]] static const char* source() noexcept;
};
using SteadyTime = LeaseClock::time_point;

// Voters that must agree: more than half of them.
[[nodiscard]] std::size_t quorumOf(std::size_t voters) noexcept;
// Fingerprint of a voter list (order does not matter), sent with every vote
// and lease request: nodes configured with different lists refuse each
// other instead of counting majorities of different sets.
[[nodiscard]] std::string voterSetHash(std::vector<NodeId> voters);
// How long a voter keeps a lease it confirmed: the lease and half of it again.
[[nodiscard]] std::chrono::milliseconds leaseHold(std::chrono::milliseconds lease) noexcept;

// An epoch of a group, promised to one node.
struct Promise {
    std::uint64_t epoch = 0;
    NodeId candidate;
    bool operator==(const Promise&) const = default;
};

struct VoteDecision {
    bool granted = false;
    // Granted while another node's lease still runs here (FORCE): the
    // candidate may take over only after this long.
    std::chrono::milliseconds wait{0};
    // Refused: "<CODE> <details>" (see VoterState::decideVote).
    std::string refusal;
    Promise promise;     // granted: the promise to record
    bool record = false; // granted with a promise not on disk yet
};

struct LeaseDecision {
    bool granted = false;
    std::string refusal; // "SUPERSEDED <epoch> <node id> ..."
    Promise promise;
    bool record = false;
};

// One voter's promises (kept on disk) and the leases it confirmed (in
// memory only: after a restart it votes again only once any lease it may
// have confirmed before has run out).
class VoterState {
public:
    VoterState(std::chrono::milliseconds lease, SteadyTime readyAt);

    // votes.state: "MRVOTES 1" then "<group> <epoch> <node id>" per group.
    [[nodiscard]] std::string encode() const;
    [[nodiscard]] std::string encodeWith(const NodeId& group, const Promise& promise) const;
    // False, with `error` set, for a damaged file.
    [[nodiscard]] bool load(const std::string& text, std::string& error);

    // A candidate asks for `epoch` of `group`, having seen `basedOn` last.
    // Refusal codes:
    //   RESTARTED <ms>          this voter restarted recently and may have
    //                           confirmed a lease it no longer remembers
    //   PROMISED <epoch> <id>   it promised a newer epoch to another node
    //                           (another promotion, or a newer primary)
    //   LEASED <ms> <id>        node <id> holds a write lease here for
    //                           another <ms>; it is alive (FORCE waits)
    //   PROTOCOL ...            the request is malformed
    [[nodiscard]] VoteDecision decideVote(const NodeId& group, std::uint64_t epoch, const NodeId& candidate,
                                          std::uint64_t basedOn, bool force, SteadyTime now) const;
    // A primary renews its lease for `epoch`. Refused only if a newer epoch
    // (or the same one, to another node) was promised. A primary at an
    // epoch this voter never promised (the group's first primary, or a
    // majority this voter was not part of) is recorded as promised.
    //
    // `self` is the node this voter runs in. If this voter promised `epoch`
    // to `self` and `self` does not hold it (`selfHolds` false), another
    // node holding that epoch means `self` lost that election - two nodes
    // cannot both win an epoch - so the voter records the holder instead
    // (the loser of a race would otherwise refuse the winner forever).
    [[nodiscard]] LeaseDecision decideLease(const NodeId& group, std::uint64_t epoch, const NodeId& holder,
                                            const NodeId& self = {}, bool selfHolds = false) const;

    void recordPromise(const NodeId& group, const Promise& promise);
    void recordLease(const NodeId& group, const NodeId& holder, std::uint64_t epoch, SteadyTime now);

    [[nodiscard]] std::optional<Promise> promise(const NodeId& group) const;
    [[nodiscard]] const std::map<NodeId, Promise>& promises() const noexcept { return promises_; }
    [[nodiscard]] SteadyTime readyAt() const noexcept { return readyAt_; }

private:
    struct Lease {
        NodeId holder;
        std::uint64_t epoch = 0;
        SteadyTime until{};
    };
    std::chrono::milliseconds hold_;
    SteadyTime readyAt_;
    std::map<NodeId, Promise> promises_;
    std::map<NodeId, Lease> leases_;
};

// A primary's view of its lease: when each voter last confirmed it (the
// time the request was sent, which is never later than the voter's own
// view). The lease runs until `lease` after the quorum-th most recent
// confirmation of the current epoch.
class LeaseTracker {
public:
    LeaseTracker(std::size_t voters, std::chrono::milliseconds lease);

    // A new epoch: confirmations of earlier ones no longer count.
    void reset(std::uint64_t epoch);
    // Ignored unless `epoch` is the current one.
    void confirmed(std::size_t voter, std::uint64_t epoch, SteadyTime sentAt);
    void revoked(std::size_t voter);

    [[nodiscard]] std::uint64_t epoch() const noexcept { return epoch_; }
    // nullopt: fewer than a quorum of voters ever confirmed this epoch.
    [[nodiscard]] std::optional<SteadyTime> validUntil() const;
    // Voters whose confirmation still runs at `now`.
    [[nodiscard]] std::size_t confirmedAt(SteadyTime now) const;

private:
    std::chrono::milliseconds lease_;
    std::uint64_t epoch_ = 0;
    std::vector<std::optional<SteadyTime>> sent_;
};

} // namespace miniredis::cluster
