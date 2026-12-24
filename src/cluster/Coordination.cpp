// Promotion coordination: voter decisions and lease bookkeeping. See
// include/cluster/Coordination.hpp and docs/replication.md.

#include "cluster/Coordination.hpp"

#include <algorithm>
#include <bit>
#include <cstdio>
#include <functional>
#include <sstream>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <time.h>
#endif

namespace miniredis::cluster {

// --- LeaseClock ---------------------------------------------------------------------------

namespace {

#ifdef _WIN32
using QueryInterruptTime = void(WINAPI*)(PULONGLONG);

// QueryInterruptTimePrecise (Windows 10 and later), looked up at run time;
// null on older systems.
QueryInterruptTime interruptTimeFunction() noexcept
{
    static const QueryInterruptTime function = [] {
        for (const wchar_t* module : {L"kernelbase.dll", L"kernel32.dll"}) {
            if (const HMODULE handle = GetModuleHandleW(module)) {
                if (const FARPROC address = GetProcAddress(handle, "QueryInterruptTimePrecise")) {
                    return std::bit_cast<QueryInterruptTime>(address);
                }
            }
        }
        return QueryInterruptTime{};
    }();
    return function;
}
#endif

} // namespace

LeaseClock::time_point LeaseClock::now() noexcept
{
#ifdef _WIN32
    if (const QueryInterruptTime function = interruptTimeFunction()) {
        ULONGLONG hundreds = 0; // 100 ns units since boot, sleep included
        function(&hundreds);
        return time_point(duration(static_cast<rep>(hundreds) * 100));
    }
#elif defined(CLOCK_BOOTTIME)
    timespec now{};
    if (::clock_gettime(CLOCK_BOOTTIME, &now) == 0) {
        return time_point(duration(static_cast<rep>(now.tv_sec) * 1'000'000'000 + now.tv_nsec));
    }
#endif
    return time_point(std::chrono::duration_cast<duration>(std::chrono::steady_clock::now().time_since_epoch()));
}

const char* LeaseClock::source() noexcept
{
#ifdef _WIN32
    return interruptTimeFunction() ? "interrupt time (counts sleep)" : "steady_clock (may stop during sleep)";
#elif defined(CLOCK_BOOTTIME)
    return "CLOCK_BOOTTIME (counts suspend)";
#else
    return "steady_clock";
#endif
}

namespace {

std::int64_t millisLeft(SteadyTime until, SteadyTime now)
{
    // Rounded up, so a caller that waits this long is never early.
    const auto left = until - now;
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(left);
    return ms.count() + (left > ms ? 1 : 0);
}

} // namespace

std::size_t quorumOf(std::size_t voters) noexcept
{
    return voters / 2 + 1;
}

std::string voterSetHash(std::vector<NodeId> voters)
{
    std::sort(voters.begin(), voters.end());
    // FNV-1a, 64 bits: a fingerprint against configuration mistakes, not a
    // security measure (the bus is authenticated).
    std::uint64_t hash = 14695981039346656037ULL;
    for (const NodeId& id : voters) {
        for (const char c : id + ",") {
            hash ^= static_cast<unsigned char>(c);
            hash *= 1099511628211ULL;
        }
    }
    char text[17];
    std::snprintf(text, sizeof text, "%016llx", static_cast<unsigned long long>(hash));
    return text;
}

std::chrono::milliseconds leaseHold(std::chrono::milliseconds lease) noexcept
{
    return lease + lease / 2;
}

// --- VoterState --------------------------------------------------------------------------

VoterState::VoterState(std::chrono::milliseconds lease, SteadyTime readyAt) : hold_(leaseHold(lease)), readyAt_(readyAt)
{
}

std::string VoterState::encode() const
{
    std::ostringstream out;
    out << "MRVOTES 1\n";
    for (const auto& [group, promise] : promises_) {
        out << group << ' ' << promise.epoch << ' ' << promise.candidate << '\n';
    }
    return out.str();
}

std::string VoterState::encodeWith(const NodeId& group, const Promise& promise) const
{
    VoterState copy = *this;
    copy.promises_[group] = promise;
    return copy.encode();
}

bool VoterState::load(const std::string& text, std::string& error)
{
    std::istringstream in(text);
    std::string line;
    std::map<NodeId, Promise> promises;
    if (!std::getline(in, line) || (line != "MRVOTES 1" && line != "MRVOTES 1\r")) {
        error = "votes.state does not start with MRVOTES 1";
        return false;
    }
    int number = 1;
    while (std::getline(in, line)) {
        ++number;
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        if (line.empty()) {
            continue;
        }
        std::istringstream fields(line);
        std::string group;
        std::string epochText;
        std::string candidate;
        std::string extra;
        fields >> group >> epochText >> candidate;
        const auto epoch = parseUnsigned(epochText);
        if (!isValidNodeId(group) || !epoch || !isValidNodeId(candidate) || (fields >> extra) ||
            promises.count(group) != 0) {
            error = "votes.state line " + std::to_string(number) + " is damaged: '" + line.substr(0, 120) + "'";
            return false;
        }
        promises[group] = Promise{*epoch, candidate};
    }
    promises_ = std::move(promises);
    return true;
}

VoteDecision VoterState::decideVote(const NodeId& group, std::uint64_t epoch, const NodeId& candidate,
                                    std::uint64_t basedOn, bool force, SteadyTime now) const
{
    VoteDecision decision;
    if (now < readyAt_) {
        const auto ms = millisLeft(readyAt_, now);
        decision.refusal = "RESTARTED " + std::to_string(ms) +
                           " this voter restarted recently and may have confirmed a write lease it no longer "
                           "remembers; it votes again in " +
                           std::to_string(ms) + " ms";
        return decision;
    }
    if (epoch <= basedOn || !isValidNodeId(group) || !isValidNodeId(candidate)) {
        decision.refusal = "PROTOCOL the requested epoch must be higher than the epoch it is based on";
        return decision;
    }
    const Promise current = promise(group).value_or(Promise{});
    const bool newerElsewhere = current.epoch > basedOn && current.candidate != candidate;
    const bool tooLow = current.epoch >= epoch && !(current.epoch == epoch && current.candidate == candidate);
    if (newerElsewhere || tooLow) {
        decision.refusal = "PROMISED " + std::to_string(current.epoch) + " " + current.candidate + " epoch " +
                           std::to_string(current.epoch) + " of this group is already promised to node " +
                           shortId(current.candidate) +
                           (newerElsewhere ? " (a newer primary, or another promotion that started first)"
                                           : " (ask for a higher epoch)");
        return decision;
    }
    if (const auto lease = leases_.find(group);
        lease != leases_.end() && lease->second.until > now && lease->second.holder != candidate) {
        const auto ms = millisLeft(lease->second.until, now);
        if (!force) {
            decision.refusal = "LEASED " + std::to_string(ms) + " " + lease->second.holder + " node " +
                               shortId(lease->second.holder) + " holds a write lease for epoch " +
                               std::to_string(lease->second.epoch) + " here for another " + std::to_string(ms) +
                               " ms: it was alive and in charge moments ago";
            return decision;
        }
        decision.wait = std::chrono::milliseconds(ms);
    }
    decision.granted = true;
    decision.promise = Promise{epoch, candidate};
    decision.record = !(current == decision.promise);
    return decision;
}

LeaseDecision VoterState::decideLease(const NodeId& group, std::uint64_t epoch, const NodeId& holder,
                                      const NodeId& self, bool selfHolds) const
{
    LeaseDecision decision;
    const Promise current = promise(group).value_or(Promise{});
    const bool selfLost = !self.empty() && current.epoch == epoch && current.candidate == self && holder != self &&
                          !selfHolds;
    if (selfLost) {
        decision.granted = true;
        decision.promise = Promise{epoch, holder};
        decision.record = true;
        return decision;
    }
    if (current.epoch > epoch || (current.epoch == epoch && !current.candidate.empty() && current.candidate != holder)) {
        decision.refusal = "SUPERSEDED " + std::to_string(current.epoch) + " " + current.candidate + " epoch " +
                           std::to_string(current.epoch) + " of this group was promised to node " +
                           shortId(current.candidate) + "; epoch " + std::to_string(epoch) + " is over";
        return decision;
    }
    decision.granted = true;
    decision.promise = Promise{epoch, holder};
    decision.record = !(current == decision.promise);
    return decision;
}

void VoterState::recordPromise(const NodeId& group, const Promise& promise)
{
    promises_[group] = promise;
}

void VoterState::recordLease(const NodeId& group, const NodeId& holder, std::uint64_t epoch, SteadyTime now)
{
    leases_[group] = Lease{holder, epoch, now + hold_};
}

std::optional<Promise> VoterState::promise(const NodeId& group) const
{
    const auto it = promises_.find(group);
    if (it == promises_.end()) {
        return std::nullopt;
    }
    return it->second;
}

// --- LeaseTracker ------------------------------------------------------------------------

LeaseTracker::LeaseTracker(std::size_t voters, std::chrono::milliseconds lease) : lease_(lease), sent_(voters)
{
}

void LeaseTracker::reset(std::uint64_t epoch)
{
    epoch_ = epoch;
    std::fill(sent_.begin(), sent_.end(), std::nullopt);
}

void LeaseTracker::confirmed(std::size_t voter, std::uint64_t epoch, SteadyTime sentAt)
{
    if (epoch != epoch_ || voter >= sent_.size()) {
        return;
    }
    if (!sent_[voter] || *sent_[voter] < sentAt) {
        sent_[voter] = sentAt;
    }
}

void LeaseTracker::revoked(std::size_t voter)
{
    if (voter < sent_.size()) {
        sent_[voter].reset();
    }
}

std::optional<SteadyTime> LeaseTracker::validUntil() const
{
    std::vector<SteadyTime> times;
    for (const auto& sent : sent_) {
        if (sent) {
            times.push_back(*sent);
        }
    }
    const std::size_t quorum = quorumOf(sent_.size());
    if (sent_.empty() || times.size() < quorum) {
        return std::nullopt;
    }
    std::sort(times.begin(), times.end(), std::greater<>());
    return times[quorum - 1] + lease_;
}

std::size_t LeaseTracker::confirmedAt(SteadyTime now) const
{
    return static_cast<std::size_t>(
        std::count_if(sent_.begin(), sent_.end(), [&](const auto& sent) { return sent && *sent + lease_ > now; }));
}

} // namespace miniredis::cluster
