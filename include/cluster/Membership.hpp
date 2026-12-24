#pragma once

// Cluster membership and failure detection (docs/cluster.md).
//
// Every node keeps a table of the other members: what each last said about
// itself (NodeInfo), the state this node believes it is in, and when it
// last heard from it. "Heard" means a heartbeat exchange succeeded in
// either direction. The state follows the silence:
//
//     silence <= failureTimeout / 2   Healthy
//     silence >  failureTimeout / 2   Unhealthy   (suspected)
//     silence >  failureTimeout       Unreachable
//
// This is suspicion, not knowledge: a slow network, a paused process or a
// one-way partition looks the same as a crash, so a member can be marked
// Unreachable while it is alive (a false positive), and nothing here is
// used to take destructive action automatically. Members are never removed
// because they are silent - only by an administrator (CLUSTER FORGET) - and
// a member that is heard from again simply becomes Healthy.
//
// Thread-safe: every method takes the table's lock, so heartbeat threads,
// the bus server and status readers may call it at once.

#include <chrono>
#include <cstdint>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "cluster/ClusterTypes.hpp"

namespace miniredis::cluster {

class Membership {
public:
    using Clock = std::chrono::steady_clock;

    struct Member {
        NodeInfo info;              // as the member last described itself
        NodeState state = NodeState::Joining; // as this node believes
        Clock::time_point lastHeard{};
        bool everHeard = false;
        std::uint64_t failures = 0; // failed exchanges since the last success
        std::string lastError;
    };

    struct Transition {
        NodeId id;
        NodeState from;
        NodeState to;
    };

    Membership(NodeId self, std::string clusterName, std::chrono::milliseconds failureTimeout);

    // A heartbeat exchange with the member described by `info` succeeded.
    // Adds it if it is new. Refused (false) for this node's own id, another
    // cluster's name, or a new member when the table is full.
    bool heard(const NodeInfo& info, Clock::time_point now, std::vector<Transition>* transitions = nullptr);
    // An exchange with a known member failed.
    void failed(const NodeId& id, const std::string& error);
    // The member announced it is leaving (LEAVE), or said so in its info.
    void left(const NodeId& id, std::vector<Transition>* transitions = nullptr);
    // Removes a member (CLUSTER FORGET). False if unknown.
    bool forget(const NodeId& id);

    // Re-evaluates every member's state from its silence.
    std::vector<Transition> tick(Clock::time_point now);

    [[nodiscard]] std::vector<Member> members() const; // sorted by id
    [[nodiscard]] std::optional<Member> find(const NodeId& id) const;
    [[nodiscard]] std::size_t size() const;
    // Transitions refused by canTransition (should stay 0; for tests and
    // metrics).
    [[nodiscard]] std::uint64_t refusedTransitions() const;

private:
    bool moveLocked(Member& member, NodeState to, std::vector<Transition>* transitions);

    const NodeId self_;
    const std::string clusterName_;
    const std::chrono::milliseconds failureTimeout_;
    mutable std::mutex mutex_;
    std::map<NodeId, Member> members_;
    std::uint64_t refused_ = 0;
};

} // namespace miniredis::cluster
