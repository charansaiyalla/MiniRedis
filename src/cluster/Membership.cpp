#include "cluster/Membership.hpp"

#include <utility>

namespace miniredis::cluster {

Membership::Membership(NodeId self, std::string clusterName, std::chrono::milliseconds failureTimeout)
    : self_(std::move(self)), clusterName_(std::move(clusterName)), failureTimeout_(failureTimeout)
{
}

bool Membership::moveLocked(Member& member, NodeState to, std::vector<Transition>* transitions)
{
    if (member.state == to) {
        return true;
    }
    if (!canTransition(member.state, to)) {
        ++refused_;
        return false;
    }
    if (transitions != nullptr) {
        transitions->push_back({member.info.id, member.state, to});
    }
    member.state = to;
    return true;
}

bool Membership::heard(const NodeInfo& info, Clock::time_point now, std::vector<Transition>* transitions)
{
    if (info.id == self_ || info.clusterName != clusterName_ || !isValidNodeId(info.id)) {
        return false;
    }
    const std::lock_guard lock(mutex_);
    auto it = members_.find(info.id);
    if (it == members_.end()) {
        if (members_.size() + 1 >= kMaxMembers) {
            return false;
        }
        it = members_.emplace(info.id, Member{}).first;
        it->second.info.id = info.id;
        if (transitions != nullptr) {
            transitions->push_back({info.id, NodeState::Starting, NodeState::Joining});
        }
    }
    Member& member = it->second;
    member.info = info;
    member.lastHeard = now;
    member.everHeard = true;
    member.failures = 0;
    member.lastError.clear();
    // What the member says about itself wins for the states only it can
    // know: it is leaving, or it stopped.
    if (info.state == NodeState::Leaving || info.state == NodeState::Stopped) {
        if (member.state == NodeState::Stopped && info.state == NodeState::Leaving) {
            return true;
        }
        if (member.state != NodeState::Leaving && member.state != NodeState::Stopped) {
            (void)moveLocked(member, NodeState::Leaving, transitions);
        }
        if (info.state == NodeState::Stopped) {
            (void)moveLocked(member, NodeState::Stopped, transitions);
        }
        return true;
    }
    if (member.state == NodeState::Stopped || member.state == NodeState::Leaving) {
        // It left and came back: a restart.
        if (member.state == NodeState::Leaving) {
            (void)moveLocked(member, NodeState::Stopped, transitions);
        }
        (void)moveLocked(member, NodeState::Joining, transitions);
    }
    (void)moveLocked(member, NodeState::Healthy, transitions);
    return true;
}

void Membership::failed(const NodeId& id, const std::string& error)
{
    const std::lock_guard lock(mutex_);
    const auto it = members_.find(id);
    if (it == members_.end()) {
        return;
    }
    ++it->second.failures;
    it->second.lastError = error;
}

void Membership::left(const NodeId& id, std::vector<Transition>* transitions)
{
    const std::lock_guard lock(mutex_);
    const auto it = members_.find(id);
    if (it == members_.end()) {
        return;
    }
    if (it->second.state != NodeState::Leaving && it->second.state != NodeState::Stopped) {
        (void)moveLocked(it->second, NodeState::Leaving, transitions);
    }
    (void)moveLocked(it->second, NodeState::Stopped, transitions);
}

bool Membership::forget(const NodeId& id)
{
    const std::lock_guard lock(mutex_);
    return members_.erase(id) > 0;
}

std::vector<Membership::Transition> Membership::tick(Clock::time_point now)
{
    std::vector<Transition> transitions;
    const std::lock_guard lock(mutex_);
    for (auto& [id, member] : members_) {
        if (member.state == NodeState::Leaving || member.state == NodeState::Stopped) {
            continue; // it said goodbye; silence is expected
        }
        if (!member.everHeard) {
            continue;
        }
        const auto silence = now - member.lastHeard;
        if (silence > failureTimeout_) {
            (void)moveLocked(member, NodeState::Unreachable, &transitions);
        } else if (silence > failureTimeout_ / 2 && member.state == NodeState::Healthy) {
            (void)moveLocked(member, NodeState::Unhealthy, &transitions);
        }
    }
    return transitions;
}

std::vector<Membership::Member> Membership::members() const
{
    const std::lock_guard lock(mutex_);
    std::vector<Member> result;
    result.reserve(members_.size());
    for (const auto& [id, member] : members_) {
        result.push_back(member);
    }
    return result;
}

std::optional<Membership::Member> Membership::find(const NodeId& id) const
{
    const std::lock_guard lock(mutex_);
    const auto it = members_.find(id);
    if (it == members_.end()) {
        return std::nullopt;
    }
    return it->second;
}

std::size_t Membership::size() const
{
    const std::lock_guard lock(mutex_);
    return members_.size();
}

std::uint64_t Membership::refusedTransitions() const
{
    const std::lock_guard lock(mutex_);
    return refused_;
}

} // namespace miniredis::cluster
