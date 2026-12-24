// ClusterNode promotion coordination: answering as a voter, elections,
// and a primary's write lease. The decisions themselves are in
// Coordination.cpp; see include/cluster/Coordination.hpp and
// docs/replication.md ("Coordinated promotion").

#include <algorithm>
#include <ostream>
#include <sstream>

#include "ClusterNodeImpl.hpp"
#include "log/Logger.hpp"

namespace miniredis::cluster {

namespace {

constexpr std::string_view kLog = "coordination";

std::int64_t ticks(SteadyTime time)
{
    return time.time_since_epoch().count();
}

// "<CODE> <number> <node id> details": the first three words of a refusal.
struct Refusal {
    std::string code;
    std::uint64_t number = 0;
    NodeId node;
    std::string details; // the words after the code and its arguments
};

Refusal parseRefusal(const std::string& text)
{
    Refusal refusal;
    std::istringstream in(text);
    in >> refusal.code;
    std::size_t arguments = 0;
    if (refusal.code == "PROMISED" || refusal.code == "SUPERSEDED" || refusal.code == "LEASED") {
        arguments = 2;
    } else if (refusal.code == "RESTARTED") {
        arguments = 1;
    }
    std::string word;
    if (arguments >= 1 && in >> word) {
        refusal.number = parseUnsigned(word).value_or(0);
    }
    if (arguments >= 2 && in >> word && isValidNodeId(word)) {
        refusal.node = word;
    }
    std::getline(in >> std::ws, refusal.details);
    if (refusal.details.empty()) {
        refusal.details = text;
    }
    return refusal;
}

std::chrono::milliseconds renewInterval(std::chrono::milliseconds lease)
{
    return std::max(std::chrono::milliseconds(25), lease / 4);
}

} // namespace

// --- Voter -----------------------------------------------------------------------------------

void ClusterNode::Impl::loadVotes()
{
    const auto text = store_->readFile("votes.state");
    if (!text) {
        return;
    }
    std::string error;
    if (!voter_.load(*text, error)) {
        throw ClusterError(error + " (in " + store_->directory().string() +
                           "). A voter must never forget an epoch it promised; restore the file from a backup, "
                           "or remove this node from MINIREDIS_CLUSTER_VOTERS on every node first");
    }
}

bool ClusterNode::Impl::isVoter(const NodeId& id) const
{
    return std::find(config_.voters.begin(), config_.voters.end(), id) != config_.voters.end();
}

Reply ClusterNode::Impl::voteRequest(const NodeId& group, std::uint64_t epoch, const NodeId& candidate,
                                     std::uint64_t basedOn, bool force, const std::string& votersHash)
{
    if (!coordinated_ || !isVoter(id_)) {
        ++counters_.votesRefused;
        return errorReply("NOTVOTER node " + shortId(id_) + " is not one of this cluster's voters");
    }
    if (votersHash != votersHash_) {
        ++counters_.votesRefused;
        return errorReply("MISMATCH this node's MINIREDIS_CLUSTER_VOTERS (fingerprint " + votersHash_ +
                          ") differs from the requester's (" + votersHash + "); every node needs the same list");
    }
    const auto now = LeaseClock::now();
    const std::lock_guard lock(votesMutex_);
    const VoteDecision decision = voter_.decideVote(group, epoch, candidate, basedOn, force, now);
    if (!decision.granted) {
        ++counters_.votesRefused;
        miniredis::log::info(kLog, "Refused to promise epoch " + std::to_string(epoch) + " of group " +
                                       shortId(group) + " to node " + shortId(candidate) + ": " + decision.refusal);
        return errorReply(decision.refusal);
    }
    if (decision.record) {
        try {
            store_->writeFile("votes.state", voter_.encodeWith(group, decision.promise));
        } catch (const std::exception& error) {
            ++counters_.votesRefused;
            miniredis::log::error(kLog, "Could not record a vote; refused it", error);
            return errorReply(std::string("UNRECORDED this voter could not record the promise on disk: ") +
                              error.what());
        }
        voter_.recordPromise(group, decision.promise);
    }
    ++counters_.votesGranted;
    miniredis::log::info(kLog, "Promised epoch " + std::to_string(epoch) + " of group " + shortId(group) +
                                   " to node " + shortId(candidate) +
                                   (decision.wait.count() > 0
                                        ? " (FORCE: it takes over once the current write lease here ends, in " +
                                              std::to_string(decision.wait.count()) + " ms)"
                                        : std::string()));
    return Reply::bulk("GRANTED " + std::to_string(decision.wait.count()));
}

Reply ClusterNode::Impl::leaseRequest(const NodeId& group, std::uint64_t epoch, const NodeId& holder,
                                      const std::string& votersHash)
{
    if (!coordinated_ || !isVoter(id_)) {
        return errorReply("NOTVOTER node " + shortId(id_) + " is not one of this cluster's voters");
    }
    if (votersHash != votersHash_) {
        return errorReply("MISMATCH this node's MINIREDIS_CLUSTER_VOTERS (fingerprint " + votersHash_ +
                          ") differs from the requester's (" + votersHash + "); every node needs the same list");
    }
    bool selfHolds = false; // this node is the primary at `epoch` itself
    {
        const std::lock_guard lock(mutex_);
        selfHolds = role_ == Role::Primary && epoch_ == epoch;
    }
    const std::lock_guard lock(votesMutex_);
    const LeaseDecision decision = voter_.decideLease(group, epoch, holder, id_, selfHolds);
    if (!decision.granted) {
        return errorReply(decision.refusal);
    }
    if (decision.record) {
        try {
            store_->writeFile("votes.state", voter_.encodeWith(group, decision.promise));
        } catch (const std::exception& error) {
            miniredis::log::error(kLog, "Could not record a primary's epoch; lease refused", error);
            return errorReply(std::string("UNRECORDED this voter could not record the epoch on disk: ") +
                              error.what());
        }
        voter_.recordPromise(group, decision.promise);
        miniredis::log::info(kLog, "Recorded node " + shortId(holder) + " as the primary of group " + shortId(group) +
                                       " at epoch " + std::to_string(epoch));
    }
    voter_.recordLease(group, holder, epoch, LeaseClock::now());
    return Reply::simple("OK");
}

Reply ClusterNode::Impl::onVote(const BusSession& session, const Message& message)
{
    const auto& f = message.fields;
    const auto epoch = parseUnsigned(f[1]);
    const auto basedOn = parseUnsigned(f[2]);
    if (!isValidNodeId(f[0]) || !epoch || !basedOn || (f[3] != "0" && f[3] != "1")) {
        ++counters_.busProtocolErrors;
        return errorReply("PROTOCOL VOTE takes a group id, an epoch, the epoch it is based on and 0 or 1");
    }
    return voteRequest(f[0], *epoch, session.peer, *basedOn, f[3] == "1", f[4]);
}

Reply ClusterNode::Impl::onLease(const BusSession& session, const Message& message)
{
    const auto& f = message.fields;
    const auto epoch = parseUnsigned(f[1]);
    if (!isValidNodeId(f[0]) || !epoch) {
        ++counters_.busProtocolErrors;
        return errorReply("PROTOCOL LEASE takes a group id and an epoch");
    }
    return leaseRequest(f[0], *epoch, session.peer, f[2]);
}

// --- Asking the voters -----------------------------------------------------------------------

BusCredentials ClusterNode::Impl::voterCredentials() const
{
    BusCredentials quick = credentials();
    const auto bound = std::max(std::chrono::milliseconds(200), config_.lease / 2);
    quick.connectTimeout = std::min(quick.connectTimeout, bound);
    quick.requestTimeout = std::min(quick.requestTimeout, bound);
    return quick;
}

std::optional<Endpoint> ClusterNode::Impl::voterEndpoint(const NodeId& id) const
{
    if (auto endpoint = endpointOf(id)) {
        return endpoint;
    }
    const std::lock_guard lock(mutex_);
    const auto known = knownPeers_.find(id);
    if (known != knownPeers_.end()) {
        return known->second;
    }
    return std::nullopt;
}

std::vector<ClusterNode::Impl::VoterAnswer> ClusterNode::Impl::askVoters(MessageType type,
                                                                          const std::vector<std::string>& fields)
{
    std::vector<VoterAnswer> answers(config_.voters.size());
    std::vector<std::thread> threads;
    for (std::size_t i = 0; i < config_.voters.size(); ++i) {
        const NodeId& voter = config_.voters[i];
        if (voter == id_) {
            continue; // answered below, by this node itself
        }
        const auto endpoint = voterEndpoint(voter);
        if (!endpoint) {
            answers[i].problem = "its address is not known yet (no heartbeat heard from it)";
            continue;
        }
        threads.emplace_back([this, &answers, &fields, type, i, voter, address = *endpoint] {
            try {
                BusClient client(address, voterCredentials());
                client.connect(voter);
                answers[i].reply = client.call(type, fields);
                answers[i].at = LeaseClock::now();
                answers[i].answered = true;
            } catch (const std::exception& error) {
                answers[i].problem = error.what();
            }
        });
    }
    for (std::size_t i = 0; i < config_.voters.size(); ++i) {
        if (config_.voters[i] != id_) {
            continue;
        }
        const auto epoch = parseUnsigned(fields[1]).value_or(0);
        if (type == MessageType::Vote) {
            answers[i].reply = voteRequest(fields[0], epoch, id_, parseUnsigned(fields[2]).value_or(0),
                                           fields[3] == "1", fields[4]);
        } else {
            answers[i].reply = leaseRequest(fields[0], epoch, id_, fields[2]);
        }
        answers[i].at = LeaseClock::now();
        answers[i].answered = true;
    }
    for (auto& thread : threads) {
        thread.join();
    }
    return answers;
}

ClusterNode::Impl::Election ClusterNode::Impl::elect(const NodeId& group, std::uint64_t epoch, std::uint64_t basedOn,
                                                     bool force)
{
    const auto answers = askVoters(MessageType::Vote, {group, std::to_string(epoch), std::to_string(basedOn),
                                                       force ? "1" : "0", votersHash_});
    Election election;
    election.notBefore = LeaseClock::now();
    std::uint64_t seen = 0;
    std::ostringstream report;
    for (std::size_t i = 0; i < answers.size(); ++i) {
        const auto& answer = answers[i];
        report << (i == 0 ? "" : "; ") << shortId(config_.voters[i]) << (config_.voters[i] == id_ ? " (this node)" : "")
               << ": ";
        if (!answer.answered) {
            report << "no answer (" << answer.problem << ")";
            continue;
        }
        if (answer.reply.type != Reply::Type::Error && answer.reply.text.rfind("GRANTED ", 0) == 0) {
            ++election.granted;
            const auto wait = parseUnsigned(answer.reply.text.substr(8)).value_or(0);
            election.wait = std::max(election.wait, std::chrono::milliseconds(wait));
            // Counted from that voter's answer, not from the slowest one.
            election.notBefore = std::max(election.notBefore, answer.at + std::chrono::milliseconds(wait));
            report << "granted" << (wait > 0 ? " (after the current lease ends, in " + std::to_string(wait) + " ms)" : "");
            continue;
        }
        const Refusal refusal = parseRefusal(errorText(answer.reply));
        if (refusal.code == "PROMISED" || refusal.code == "SUPERSEDED") {
            seen = std::max(seen, refusal.number);
        }
        report << "refused, " << refusal.details;
    }
    if (seen > 0) {
        const std::lock_guard lock(mutex_);
        auto& known = seenPromises_[group];
        known = std::max(known, seen);
    }
    election.won = election.granted >= quorumOf(config_.voters.size());
    election.report = report.str();
    return election;
}

bool ClusterNode::Impl::confirmLease(const NodeId& group, std::uint64_t epoch,
                                     std::vector<std::pair<std::size_t, SteadyTime>>& confirmations,
                                     std::string& report)
{
    const auto sentAt = LeaseClock::now();
    const auto answers = askVoters(MessageType::Lease, {group, std::to_string(epoch), votersHash_});
    std::ostringstream out;
    for (std::size_t i = 0; i < answers.size(); ++i) {
        out << (i == 0 ? "" : "; ") << shortId(config_.voters[i]) << ": ";
        if (!answers[i].answered) {
            out << "no answer (" << answers[i].problem << ")";
        } else if (answers[i].reply.type == Reply::Type::Error) {
            out << "refused, " << parseRefusal(errorText(answers[i].reply)).details;
        } else {
            out << "confirmed";
            confirmations.emplace_back(i, sentAt);
        }
    }
    report = out.str();
    return confirmations.size() >= quorumOf(config_.voters.size());
}

// --- The primary's write lease -------------------------------------------------------------

void ClusterNode::Impl::startLease(std::uint64_t epoch,
                                   const std::vector<std::pair<std::size_t, SteadyTime>>& confirmations)
{
    const std::lock_guard lock(leaseMutex_);
    lease_.reset(epoch);
    superseded_.reset();
    for (const auto& [voter, sentAt] : confirmations) {
        lease_.confirmed(voter, epoch, sentAt);
    }
    updateLeaseLocked();
}

void ClusterNode::Impl::updateLeaseLocked()
{
    // Only the confirmations count. A voter that promised a newer epoch
    // stops confirming; once fewer than a quorum still do, the lease ends -
    // and a successor needs that same quorum's promises, so it cannot start
    // earlier. A refusal from one voter alone (a promotion that failed) does
    // not end a lease a majority still confirms.
    const auto until = lease_.validUntil();
    leaseUntil_.store(!until ? 0 : ticks(*until));
}

void ClusterNode::Impl::noteLease(std::size_t voter, std::uint64_t epoch, SteadyTime sentAt, const Reply& reply)
{
    const std::lock_guard lock(leaseMutex_);
    if (epoch != lease_.epoch()) {
        return; // an answer for an earlier term
    }
    if (reply.type != Reply::Type::Error) {
        lease_.confirmed(voter, epoch, sentAt);
    } else {
        lease_.revoked(voter);
        const Refusal refusal = parseRefusal(errorText(reply));
        if (refusal.code == "SUPERSEDED" && refusal.number > epoch &&
            (!superseded_ || superseded_->epoch < refusal.number)) {
            superseded_ = Promise{refusal.number, refusal.node};
            ++counters_.leaseLosses;
            miniredis::log::warning(kLog, "Voter " + shortId(config_.voters[voter]) + " promised epoch " +
                                              std::to_string(refusal.number) + " of this group to node " +
                                              shortId(refusal.node) +
                                              " and no longer confirms this primary's write lease; writes stop once "
                                              "fewer than a quorum of voters confirm it (this node steps down when "
                                              "it hears from a new primary; if none took over, CLUSTER PROMOTE on "
                                              "this node reclaims the lease)");
        } else if (refusal.code != "SUPERSEDED") {
            miniredis::log::debug(kLog, "Lease refused by " + shortId(config_.voters[voter]) + ": " +
                                            errorText(reply));
        }
    }
    updateLeaseLocked();
}

void ClusterNode::Impl::leaseWorker(std::size_t index)
{
    const NodeId voter = config_.voters[index];
    const auto interval = renewInterval(config_.lease);
    std::unique_ptr<BusClient> client;
    while (!stopping_.load()) {
        NodeId group;
        std::uint64_t epoch = 0;
        bool primary = false;
        {
            const std::lock_guard lock(mutex_);
            primary = role_ == Role::Primary && selfState_ != NodeState::Leaving && selfState_ != NodeState::Stopped;
            group = group_;
            epoch = epoch_;
        }
        if (primary) {
            const auto sentAt = LeaseClock::now();
            if (voter == id_) {
                noteLease(index, epoch, sentAt, leaseRequest(group, epoch, id_, votersHash_));
            } else if (const auto endpoint = voterEndpoint(voter)) {
                try {
                    if (!client || !(client->endpoint() == *endpoint)) {
                        client = std::make_unique<BusClient>(*endpoint, voterCredentials());
                    }
                    if (!client->connected()) {
                        client->connect(voter);
                    }
                    noteLease(index, epoch, sentAt,
                              client->call(MessageType::Lease, {group, std::to_string(epoch), votersHash_}));
                } catch (const std::exception&) {
                    client.reset(); // reconnects next time; an earlier confirmation still counts until it ends
                }
            }
        } else {
            client.reset();
        }
        if (!sleepFor(interval)) {
            break;
        }
    }
}

bool ClusterNode::Impl::leaseValid() const
{
    const std::int64_t until = leaseUntil_.load();
    return until != 0 && ticks(LeaseClock::now()) < until;
}

std::string ClusterNode::Impl::leaseRefusal() const
{
    const std::lock_guard lock(leaseMutex_);
    if (superseded_ && lease_.confirmedAt(LeaseClock::now()) < quorumOf(config_.voters.size())) {
        return "its write lease ended: epoch " + std::to_string(superseded_->epoch) +
               " of this group was promised to node " + shortId(superseded_->candidate) +
               " (it steps down when it hears from that node; if that node never took over, CLUSTER PROMOTE on "
               "this node reclaims the lease)";
    }
    return "it holds no write lease: " + std::to_string(lease_.confirmedAt(LeaseClock::now())) + " of " +
           std::to_string(config_.voters.size()) + " voters confirmed it in the last " +
           std::to_string(config_.lease.count()) + " ms, " + std::to_string(quorumOf(config_.voters.size())) +
           " needed";
}

std::pair<std::uint64_t, std::uint64_t> ClusterNode::Impl::nextEpoch(const NodeId& group)
{
    std::uint64_t basedOn = 0;
    {
        const std::lock_guard lock(mutex_);
        basedOn = epoch_;
        if (const auto seen = seenPromises_.find(group); seen != seenPromises_.end()) {
            basedOn = std::max(basedOn, seen->second);
        }
    }
    std::uint64_t highest = basedOn;
    for (const auto& member : membership_->members()) {
        highest = std::max(highest, member.info.epoch);
    }
    std::optional<Promise> own; // this node's own voter, if it is one
    {
        const std::lock_guard lock(votesMutex_);
        own = voter_.promise(group);
    }
    if (own && own->candidate != id_) {
        highest = std::max(highest, own->epoch);
    }
    // A retry asks again for the epoch an unfinished attempt of this node
    // already asked for (voters grant the same request twice), so a refusal
    // that only meant "not yet" does not use up epochs.
    if (own && own->candidate == id_ && own->epoch > highest) {
        return {own->epoch, basedOn};
    }
    return {highest + 1, basedOn};
}

Reply ClusterNode::Impl::reclaim(bool force)
{
    NodeId group;
    {
        const std::lock_guard lock(mutex_);
        group = group_;
    }
    for (const auto& member : membership_->members()) {
        const bool reachable = member.state == NodeState::Healthy || member.state == NodeState::Unhealthy;
        if (reachable && member.info.role == Role::Primary && member.info.group == group && member.info.id != id_) {
            return errorReply("Node " + shortId(member.info.id) + " (" + member.info.bus.text() +
                              ") is the primary of this group at epoch " + std::to_string(member.info.epoch) +
                              "; this node steps down and follows it.");
        }
    }
    const auto [epoch, basedOn] = nextEpoch(group);
    const Election election = elect(group, epoch, basedOn, force);
    if (!election.won) {
        return errorReply("Could not reclaim the write lease: " + std::to_string(election.granted) + " of " +
                          std::to_string(config_.voters.size()) + " voters promised epoch " + std::to_string(epoch) +
                          ", " + std::to_string(quorumOf(config_.voters.size())) + " needed. " + election.report +
                          ". If a voter names a promotion that never finished, running CLUSTER PROMOTE again "
                          "supersedes it.");
    }
    if (LeaseClock::now() < election.notBefore &&
        !sleepFor(std::chrono::duration_cast<std::chrono::milliseconds>(election.notBefore - LeaseClock::now()) +
                  std::chrono::milliseconds(10))) {
        return errorReply("The node is stopping.");
    }
    std::vector<std::pair<std::size_t, SteadyTime>> confirmations;
    std::string report;
    if (!confirmLease(group, epoch, confirmations, report)) {
        return errorReply("Won epoch " + std::to_string(epoch) +
                          " but a newer promotion overtook it before the lease was confirmed: " + report + ".");
    }
    {
        const std::lock_guard lock(mutex_);
        if (role_ != Role::Primary) {
            return errorReply("This node stepped down while reclaiming its lease.");
        }
        epoch_ = epoch;
    }
    startLease(epoch, confirmations);
    persistState(false);
    ++counters_.promotions;
    const std::string text = "Reclaimed the write lease at epoch " + std::to_string(epoch) + " (" +
                             std::to_string(election.granted) + " of " + std::to_string(config_.voters.size()) +
                             " voters); the data and replication history are unchanged.";
    miniredis::log::warning(kLog, text);
    return Reply::bulk(text);
}

void ClusterNode::Impl::coordinationStatus(ReplicationStatus& status) const
{
    status.coordinated = coordinated_;
    if (!coordinated_) {
        return;
    }
    status.voters = config_.voters.size();
    status.quorum = quorumOf(config_.voters.size());
    status.voter = isVoter(id_);
    status.leaseMs = config_.lease.count();
    if (status.role != Role::Primary) {
        return;
    }
    const auto now = LeaseClock::now();
    const std::int64_t until = leaseUntil_.load();
    bool superseded = false;
    {
        const std::lock_guard lock(leaseMutex_);
        superseded = superseded_.has_value();
        status.leaseConfirmedBy = lease_.confirmedAt(now);
    }
    const bool valid = until != 0 && ticks(now) < until;
    status.writeLease = valid ? "valid" : superseded ? "superseded" : "none";
    status.leaseMsLeft =
        valid ? std::chrono::duration_cast<std::chrono::milliseconds>(LeaseClock::duration(until) - now.time_since_epoch())
                    .count()
              : 0;
}

} // namespace miniredis::cluster
