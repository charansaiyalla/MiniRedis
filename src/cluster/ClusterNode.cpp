// ClusterNode: identity, the cluster bus (authentication, dispatch),
// membership and heartbeats, fencing, status and the CLUSTER command.
// Replication.cpp and Sharding.cpp hold the rest of ClusterNode::Impl.

#include "cluster/ClusterNode.hpp"

#include <algorithm>
#include <cctype>
#include <sstream>
#include <utility>

#include "ClusterNodeImpl.hpp"
#include "log/Logger.hpp"
#include "net/RespProtocol.hpp"
#include "security/Security.hpp"

namespace miniredis::cluster {

namespace {

constexpr std::string_view kLog = "cluster";
constexpr std::size_t kBusMaxRequestBytes = 64 * 1024 * 1024;
constexpr auto kForgetBan = std::chrono::seconds(60);

std::string upper(std::string text)
{
    for (char& c : text) {
        c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    }
    return text;
}

std::string encodeReply(const Reply& reply)
{
    std::string out;
    miniredis::net::appendRespReply(out, reply);
    return out;
}

bool validNonce(std::string_view nonce)
{
    return nonce.size() >= 16 && nonce.size() <= 128 &&
           std::all_of(nonce.begin(), nonce.end(), [](char c) { return std::isxdigit(static_cast<unsigned char>(c)); });
}

std::int64_t msSince(Clock::time_point then, Clock::time_point now)
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(now - then).count();
}

} // namespace

std::string_view migrationPhaseName(MigrationPhase phase) noexcept
{
    switch (phase) {
    case MigrationPhase::Preparing:
        return "preparing";
    case MigrationPhase::Copying:
        return "copying";
    case MigrationPhase::Verifying:
        return "verifying";
    case MigrationPhase::Committing:
        return "committing";
    case MigrationPhase::Cleaning:
        return "cleaning";
    case MigrationPhase::Aborting:
        return "aborting";
    case MigrationPhase::Done:
        return "done";
    case MigrationPhase::Failed:
        return "failed";
    }
    return "unknown";
}

std::string errorText(const Reply& reply)
{
    std::string_view text = reply.text;
    if (text.substr(0, 4) == "ERR ") {
        text.remove_prefix(4);
    }
    return std::string(text);
}

ReplyResult replyResult(Reply reply)
{
    const auto status = reply.type == Reply::Type::Error ? miniredis::processor::CommandStatus::ERROR
                                                        : miniredis::processor::CommandStatus::SUCCESS;
    return {status, std::move(reply)};
}

// --- BusClient ------------------------------------------------------------------

BusClient::BusClient(Endpoint endpoint, BusCredentials credentials)
    : endpoint_(std::move(endpoint)), credentials_(std::move(credentials)),
      client_(miniredis::client::ClientOptions{credentials_.connectTimeout, credentials_.requestTimeout, false, {}})
{
}

void BusClient::connect(const NodeId& expected)
{
    if (connected()) {
        if (!expected.empty() && expected != peerId_) {
            close();
        } else {
            return;
        }
    }
    authenticated_ = false;
    try {
        client_.connect(endpoint_.host, endpoint_.port);
        const std::string clientNonce = miniredis::security::randomToken(16);
        const Reply challenge = client_.execute(
            makeMessage(MessageType::Hello, {credentials_.self, credentials_.clusterName, clientNonce}));
        if (challenge.type == Reply::Type::Error) {
            throw BusError("handshake refused by " + endpoint_.text() + ": " + errorText(challenge), false);
        }
        if (challenge.type != Reply::Type::Array || challenge.elements.size() != 3) {
            throw BusError("malformed handshake reply from " + endpoint_.text(), false);
        }
        const std::string& serverId = challenge.elements[0].text;
        const std::string& serverNonce = challenge.elements[1].text;
        const std::string& serverProof = challenge.elements[2].text;
        if (!isValidNodeId(serverId) || !validNonce(serverNonce)) {
            throw BusError("malformed handshake reply from " + endpoint_.text(), false);
        }
        const std::string expectedProof = handshakeProof(credentials_.secret, "server", credentials_.clusterName,
                                                         clientNonce, serverNonce, serverId, credentials_.self);
        if (!miniredis::security::constantTimeEquals(serverProof, expectedProof)) {
            throw BusError("node at " + endpoint_.text() + " failed authentication (wrong cluster secret?)", false);
        }
        if (serverId == credentials_.self) {
            throw BusError(endpoint_.text() + " is this node itself", false);
        }
        if (!expected.empty() && serverId != expected) {
            throw BusError("node at " + endpoint_.text() + " is " + shortId(serverId) + ", expected " +
                               shortId(expected),
                           false);
        }
        const Reply accepted = client_.execute(makeMessage(
            MessageType::Auth, {handshakeProof(credentials_.secret, "client", credentials_.clusterName, clientNonce,
                                               serverNonce, credentials_.self, serverId)}));
        if (accepted.type == Reply::Type::Error) {
            throw BusError("authentication refused by " + endpoint_.text() + ": " + errorText(accepted), false);
        }
        peerId_ = serverId;
        authenticated_ = true;
    } catch (const BusError&) {
        close();
        throw;
    } catch (const std::exception& error) {
        close();
        throw BusError("cannot reach " + endpoint_.text() + ": " + error.what(), false);
    }
}

Reply BusClient::call(MessageType type, std::vector<std::string> fields)
{
    connect();
    try {
        return client_.execute(makeMessage(type, std::move(fields)));
    } catch (const std::exception& error) {
        close();
        throw BusError(std::string(messageTypeName(type)) + " to " + endpoint_.text() + " failed: " + error.what(),
                       true);
    }
}

void BusClient::close() noexcept
{
    client_.disconnect();
    authenticated_ = false;
}

// --- Construction ---------------------------------------------------------------

ClusterNode::Impl::Impl(ClusterNode& owner, ClusterConfig config, miniredis::server::MiniRedisService& service,
                        bool persistence)
    : owner_(owner), config_(std::move(config)), service_(service), persistence_(persistence),
      startedUnixMs_(wallNowMs()), log_(config_.backlogBytes), coordinated_(!config_.voters.empty()),
      votersHash_(voterSetHash(config_.voters)),
      // After a restart a voter waits out any lease it may have confirmed
      // before it votes again (it does not remember them).
      voter_(config_.lease, LeaseClock::now() + leaseHold(config_.lease)), lease_(config_.voters.size(), config_.lease)
{
    store_ = std::make_unique<NodeStore>(config_.dataDirectory);
    const bool hadVotes = store_->readFile("votes.state").has_value();
    loadVotes();
    const std::optional<PersistedNodeState> stored = store_->loadState();
    if (stored) {
        if (stored->clusterName != config_.name) {
            throw ClusterError("the cluster directory " + config_.dataDirectory.string() + " belongs to cluster '" +
                               stored->clusterName + "', not '" + config_.name + "'");
        }
        if (config_.nodeId && *config_.nodeId != stored->id) {
            throw ClusterError("MINIREDIS_NODE_ID " + *config_.nodeId + " differs from the id stored in " +
                               config_.dataDirectory.string() + " (" + stored->id +
                               "); a node keeps its identity - use a new directory for a new node");
        }
        id_ = stored->id;
        epoch_ = stored->epoch;
        group_ = stored->group;
        for (const KnownPeer& peer : stored->knownPeers) {
            knownPeers_[peer.id] = peer.bus;
        }
    } else {
        id_ = config_.nodeId.value_or(generateNodeId());
    }
    // A promotion or demotion is recorded with a raised epoch; it overrides
    // the configured role, which describes the node's first start.
    if (stored && stored->epoch > 0) {
        role_ = stored->role;
        replicaOf_ = stored->replicaOf;
        primaryId_ = stored->primaryId;
        if (role_ != config_.role) {
            miniredis::log::warning(kLog, "Configured role is " + std::string(roleName(config_.role)) +
                                              ", but this node became " + std::string(roleName(role_)) +
                                              " at epoch " + std::to_string(epoch_) + "; keeping " +
                                              std::string(roleName(role_)));
        }
    } else {
        role_ = config_.role;
        replicaOf_ = config_.replicaOf;
        primaryId_ = stored && stored->replicaOf == config_.replicaOf ? stored->primaryId : NodeId{};
    }
    if (role_ == Role::Primary && group_.empty()) {
        group_ = id_;
    }
    // A voter's promises live in votes.state. node.state remembers that this
    // node already ran as a voter of this voter list (voted_with), so a
    // votes.state that disappeared since (a lost file, a directory restored
    // from an old backup without it) stops the node instead of letting it
    // promise again epochs it may already have promised to another node.
    if (coordinated_ && isVoter(id_)) {
        if (!hadVotes && stored && stored->votedWith == votersHash_) {
            throw ClusterError("votes.state is missing from " + config_.dataDirectory.string() +
                               ", but this node already served as a voter of this voter list. A voter must never "
                               "forget an epoch it promised; restore the file from a backup, or remove this node "
                               "from MINIREDIS_CLUSTER_VOTERS on every node first");
        }
        if (!hadVotes) {
            store_->writeFile("votes.state", voter_.encode()); // written before node.state records voted_with
        }
    }
    // The recorded position belongs to the role the node had: a replica's is
    // its primary's history. A node that now starts in the other role (a
    // replica reconfigured as a primary at epoch 0) must not continue that
    // history as its own, or two primaries would send different records
    // under the same history id and offsets.
    if (stored && stored->cleanShutdown && persistence_ && !stored->replId.empty() && stored->role == role_) {
        startedFromCleanState_ = true;
        recoveredReplId_ = stored->replId;
        recoveredOffset_ = stored->replOffset;
    }
    // A primary that restarts into a cluster it knew must first find out
    // whether it was replaced while it was away.
    if (role_ == Role::Primary && stored && !knownPeers_.empty()) {
        fenced_ = true;
        fenceReason_ = "restarted; waiting to hear from a majority of the known members";
    }
    if (auto map = store_->loadMap()) {
        map_ = std::move(*map);
    }
    migrating_.assign(kSlotCount, false);
    membership_ = std::make_unique<Membership>(id_, config_.name, config_.failureTimeout);
    // From now until a clean shutdown, a crash must not leave a replication
    // position behind that the data may not match.
    persistState(false);
}

ClusterNode::Impl::~Impl()
{
    stop();
}

BusCredentials ClusterNode::Impl::credentials() const
{
    return BusCredentials{id_, config_.name, config_.secret, config_.connectTimeout, config_.requestTimeout};
}

void ClusterNode::Impl::persistState(bool clean) const
{
    // Held across building and writing, so a state captured earlier is
    // never written over a later one.
    const std::lock_guard persisting(persistMutex_);
    PersistedNodeState state;
    {
        const std::lock_guard lock(mutex_);
        state.id = id_;
        state.clusterName = config_.name;
        state.epoch = epoch_;
        state.role = role_;
        state.replicaOf = replicaOf_;
        state.primaryId = primaryId_;
        state.group = group_;
        if (coordinated_ && isVoter(id_)) {
            state.votedWith = votersHash_;
        }
        for (const auto& [peerId, bus] : knownPeers_) {
            state.knownPeers.push_back(KnownPeer{peerId, bus});
        }
        state.cleanShutdown = clean && persistence_;
        if (state.cleanShutdown) {
            if (role_ == Role::Primary) {
                const auto position = log_.position();
                state.replId = position.replId;
                state.replOffset = position.offset;
            } else if (!linkReplId_.empty()) {
                // The history and offset of the last record applied here
                // (cleared whenever the data stops matching a history).
                state.replId = linkReplId_;
                state.replOffset = linkOffset_;
            }
        }
    }
    store_->saveState(state);
}

// --- Lifecycle ----------------------------------------------------------------------

void ClusterNode::Impl::start()
{
    if (started_.exchange(true)) {
        return;
    }
    miniredis::net::TcpServerConfig bus;
    bus.host = config_.bindHost;
    bus.port = config_.port;
    // Replicas hold a worker while they long-poll for records.
    bus.workerCount = 16;
    bus.maxConnections = 512;
    bus.maxRequestBytes = kBusMaxRequestBytes;
    bus.maxResponseBytes = 4 * kBusMaxRequestBytes;
    bus_ = std::make_unique<miniredis::net::TcpServer>(
        miniredis::net::makeRespProtocol(kBusMaxRequestBytes),
        [this](miniredis::net::Request& request) { return handleBus(request); }, bus);
    const std::uint16_t port = bus_->start();
    {
        const std::lock_guard lock(mutex_);
        config_.port = port;
        selfState_ = NodeState::Joining;
    }
    startReplication();
    if (coordinated_) {
        std::uint64_t epoch = 0;
        {
            const std::lock_guard lock(mutex_);
            epoch = epoch_;
        }
        startLease(epoch); // writes wait for the first confirmations
        for (std::size_t i = 0; i < config_.voters.size(); ++i) {
            leaseWorkers_.emplace_back([this, i] { leaseWorker(i); });
        }
        miniredis::log::info(kLog, "Promotions are coordinated by " + std::to_string(config_.voters.size()) +
                                       " voters (quorum " + std::to_string(quorumOf(config_.voters.size())) +
                                       ", write lease " + std::to_string(config_.lease.count()) + " ms" +
                                       (isVoter(id_) ? ", this node votes" : "") + "; lease clock: " +
                                       LeaseClock::source() + ")");
    } else {
        miniredis::log::info(kLog, "No voters configured: promotions are not coordinated (CLUSTER PROMOTE needs "
                                   "UNCOORDINATED)");
    }
    service_.addWriteGate(&owner_);
    // The commit point: with voters, a write changes the store only if the
    // write lease is valid at the moment it runs, under the engine's lock
    // (see StorageEngine::setWriteGuard and docs/replication.md).
    service_.storage().setWriteGuard([this]() -> std::optional<std::string> {
        if (ownsWrites()) {
            return std::nullopt;
        }
        return "CLUSTERDOWN Writes are refused on this primary: " + leaseRefusal() + ".";
    });
    service_.setRouter(&owner_);
    for (const Endpoint& peer : config_.peers) {
        ensureLink(peer, true);
    }
    std::vector<Endpoint> remembered;
    {
        const std::lock_guard lock(mutex_);
        for (const auto& [peerId, peerBus] : knownPeers_) {
            remembered.push_back(peerBus);
        }
        if (replicaOf_) {
            remembered.push_back(*replicaOf_);
        }
    }
    for (const Endpoint& peer : remembered) {
        ensureLink(peer, false);
    }
    monitor_ = std::thread([this] { monitorLoop(); });
    resumeMigration();
    miniredis::log::info(kLog, "Node " + id_ + " (" + std::string(roleName(role_)) + ", epoch " +
                                   std::to_string(epoch_) + ") on cluster bus " + config_.bindHost + ":" +
                                   std::to_string(port) + ", cluster '" + config_.name + "'");
}

void ClusterNode::Impl::announceLeave()
{
    for (const auto& member : membership_->members()) {
        if (member.state != NodeState::Healthy && member.state != NodeState::Unhealthy) {
            continue;
        }
        try {
            BusCredentials quick = credentials();
            quick.connectTimeout = std::min(quick.connectTimeout, std::chrono::milliseconds(500));
            quick.requestTimeout = std::min(quick.requestTimeout, std::chrono::milliseconds(1000));
            BusClient client(member.info.bus, quick);
            client.connect(member.info.id);
            (void)client.call(MessageType::Leave, {id_});
        } catch (const std::exception&) {
            // Best effort: it will notice the silence instead.
        }
    }
}

void ClusterNode::Impl::stop()
{
    if (!started_.load() || stopping_.exchange(true)) {
        return;
    }
    {
        const std::lock_guard lock(mutex_);
        selfState_ = NodeState::Leaving;
    }
    service_.setRouter(nullptr);
    announceLeave();
    wakeAll();
    log_.close();
    acksChanged_.notify_all();
    stopReplication();
    if (migrationThread_.joinable()) {
        migrationThread_.join();
    }
    if (monitor_.joinable()) {
        monitor_.join();
    }
    for (auto& worker : leaseWorkers_) {
        if (worker.joinable()) {
            worker.join();
        }
    }
    leaseWorkers_.clear();
    std::map<std::string, std::unique_ptr<PeerLink>> links;
    {
        const std::lock_guard lock(linksMutex_);
        links.swap(links_);
    }
    for (auto& [name, link] : links) {
        if (link->thread.joinable()) {
            link->thread.join();
        }
    }
    if (bus_) {
        bus_->stop();
    }
    {
        const std::lock_guard lock(poolMutex_);
        pool_.clear();
    }
    service_.removeWriteGate(&owner_);
    service_.storage().setWriteGuard({});
    service_.storage().setObserver({});
    cleanupSyncs(true);
    {
        const std::lock_guard lock(mutex_);
        selfState_ = NodeState::Stopped;
    }
    miniredis::log::info(kLog, "Left the cluster");
}

void ClusterNode::Impl::markCleanShutdown()
{
    persistState(true);
}

void ClusterNode::Impl::wakeAll()
{
    const std::lock_guard lock(wakeMutex_);
    wake_.notify_all();
}

bool ClusterNode::Impl::sleepFor(std::chrono::milliseconds duration)
{
    std::unique_lock lock(wakeMutex_);
    wake_.wait_for(lock, duration, [this] { return stopping_.load(); });
    return !stopping_.load();
}

// --- Bus server --------------------------------------------------------------------

miniredis::net::EncodedReply ClusterNode::Impl::handleBus(miniredis::net::Request& request)
{
    miniredis::net::ConnectionContext* context = miniredis::net::currentConnection();
    BusSession scratch;
    BusSession* session = &scratch;
    if (context != nullptr) {
        if (!context->state.has_value()) {
            context->state = BusSession{};
        }
        session = std::any_cast<BusSession>(&context->state);
        if (session == nullptr) {
            session = &scratch;
        }
    }
    auto parsed = parseMessage(std::move(request));
    if (auto* problem = std::get_if<std::string>(&parsed)) {
        ++counters_.busProtocolErrors;
        miniredis::log::warning(kLog, "Rejected a cluster bus message" +
                                          (context ? " from " + context->peer : std::string()) + ": " + *problem);
        return {encodeReply(errorReply(*problem)), true};
    }
    Reply reply;
    try {
        reply = dispatch(*session, std::get<Message>(parsed));
    } catch (const std::exception& error) {
        miniredis::log::error(kLog, "Cluster bus request failed", error);
        reply = errorReply(std::string("internal error: ") + error.what());
    }
    return {encodeReply(reply), session->close};
}

Reply ClusterNode::Impl::dispatch(BusSession& session, Message& message)
{
    if (message.type == MessageType::Hello) {
        return onHello(session, message);
    }
    if (message.type == MessageType::Auth) {
        return onAuth(session, message);
    }
    if (!session.authenticated) {
        ++counters_.busAuthFailures;
        session.close = true;
        return errorReply("NOAUTH cluster bus authentication required");
    }
    switch (message.type) {
    case MessageType::Heartbeat:
        return onHeartbeat(session, message);
    case MessageType::Leave:
        if (message.fields[0] != session.peer) {
            return errorReply("PROTOCOL LEAVE for another node");
        }
        {
            std::vector<Membership::Transition> transitions;
            membership_->left(session.peer, &transitions);
            for (const auto& t : transitions) {
                miniredis::log::info(kLog, "Node " + shortId(t.id) + ": " + std::string(nodeStateName(t.from)) +
                                               " -> " + std::string(nodeStateName(t.to)) + " (it is leaving)");
            }
        }
        return Reply::simple("OK");
    case MessageType::Fetch:
        return onFetch(message);
    case MessageType::SyncStart:
        return onSyncStart(message);
    case MessageType::SyncRead:
        return onSyncRead(message);
    case MessageType::SyncDone:
        return onSyncDone(message);
    case MessageType::GetMap:
        return onGetMap();
    case MessageType::PushMap:
        return onPushMap(message);
    case MessageType::Forward:
        return onForward(message);
    case MessageType::MigratePrepare:
        return onMigratePrepare(message);
    case MessageType::MigrateData:
        return onMigrateData(message);
    case MessageType::MigrateCheck:
        return onMigrateCheck(message);
    case MessageType::MigrateAbort:
        return onMigrateAbort(message);
    case MessageType::Vote:
        return onVote(session, message);
    case MessageType::Lease:
        return onLease(session, message);
    case MessageType::Hello:
    case MessageType::Auth:
        break;
    }
    return errorReply("PROTOCOL unexpected message");
}

Reply ClusterNode::Impl::onHello(BusSession& session, const Message& message)
{
    if (session.authenticated || !session.pendingPeer.empty()) {
        session.close = true;
        return errorReply("PROTOCOL HELLO sent twice");
    }
    const std::string& peer = message.fields[0];
    const std::string& cluster = message.fields[1];
    const std::string& clientNonce = message.fields[2];
    if (!isValidNodeId(peer) || !validNonce(clientNonce)) {
        session.close = true;
        return errorReply("PROTOCOL malformed HELLO");
    }
    if (cluster != config_.name) {
        ++counters_.busAuthFailures;
        session.close = true;
        miniredis::log::warning(kLog, "Refused a node of cluster '" + cluster + "'");
        return errorReply("CLUSTERNAME this node belongs to another cluster");
    }
    if (peer == id_) {
        session.close = true;
        return errorReply("SAMEID the connecting node has this node's id");
    }
    session.pendingPeer = peer;
    session.clientNonce = clientNonce;
    session.serverNonce = miniredis::security::randomToken(16);
    const std::string proof =
        handshakeProof(config_.secret, "server", config_.name, clientNonce, session.serverNonce, id_, peer);
    return Reply::array({Reply::bulk(id_), Reply::bulk(session.serverNonce), Reply::bulk(proof)});
}

Reply ClusterNode::Impl::onAuth(BusSession& session, const Message& message)
{
    if (session.authenticated || session.pendingPeer.empty()) {
        session.close = true;
        return errorReply("PROTOCOL AUTH without HELLO");
    }
    const std::string expected = handshakeProof(config_.secret, "client", config_.name, session.clientNonce,
                                                session.serverNonce, session.pendingPeer, id_);
    if (!miniredis::security::constantTimeEquals(message.fields[0], expected)) {
        ++counters_.busAuthFailures;
        session.close = true;
        const auto* context = miniredis::net::currentConnection();
        miniredis::log::warning(kLog, "Cluster bus authentication failed" +
                                          (context ? " from " + context->peer : std::string()) +
                                          " (wrong cluster secret?)");
        return errorReply("AUTHFAILED cluster bus authentication failed");
    }
    session.authenticated = true;
    session.peer = session.pendingPeer;
    return Reply::simple("OK");
}

Reply ClusterNode::Impl::heartbeatReply() const
{
    std::vector<std::string> fields;
    appendNodeInfo(fields, selfInfo());
    std::vector<Reply> info;
    info.reserve(fields.size());
    for (auto& field : fields) {
        info.push_back(Reply::bulk(std::move(field)));
    }
    std::vector<Reply> others;
    for (const auto& member : membership_->members()) {
        if (member.state != NodeState::Stopped) {
            others.push_back(Reply::bulk(member.info.id + " " + member.info.bus.text()));
        }
    }
    return Reply::array({Reply::array(std::move(info)), Reply::array(std::move(others))});
}

Reply ClusterNode::Impl::onHeartbeat(const BusSession& session, const Message& message)
{
    std::string error;
    auto info = decodeNodeInfo(message.fields, error);
    if (!info) {
        ++counters_.busProtocolErrors;
        return errorReply("PROTOCOL " + error);
    }
    if (info->id != session.peer) {
        ++counters_.busProtocolErrors;
        return errorReply("PROTOCOL heartbeat for another node");
    }
    learned(*info, {});
    // A member that contacts this node is a member this node contacts too.
    ensureLink(info->bus, false, info->id);
    return heartbeatReply();
}

NodeInfo ClusterNode::Impl::selfInfo() const
{
    NodeInfo info;
    const std::lock_guard lock(mutex_);
    info.id = id_;
    info.clusterName = config_.name;
    info.bus = config_.advertise ? *config_.advertise : Endpoint{config_.bindHost, config_.port};
    info.state = selfState_;
    info.role = role_;
    info.primaryId = primaryId_;
    info.epoch = epoch_;
    if (role_ == Role::Primary) {
        const auto position = log_.position();
        info.replId = position.replId;
        info.replOffset = position.offset;
    } else {
        info.replId = linkReplId_;
        info.replOffset = linkOffset_;
    }
    info.fenced = fenced_;
    info.synced = role_ == Role::Replica && linkSynced_;
    info.clientHost = config_.clientHost;
    info.respPort = config_.respPort;
    info.tcpPort = config_.tcpPort;
    info.httpPort = config_.httpPort;
    info.mapVersion = map_.version();
    info.mapHash = map_.empty() ? std::string() : map_.hash();
    info.startedUnixMs = startedUnixMs_;
    info.group = group_;
    return info;
}

// --- Peer links ------------------------------------------------------------------------

bool ClusterNode::Impl::banned(const NodeId& id)
{
    if (id.empty()) {
        return false;
    }
    const std::lock_guard lock(mutex_);
    const auto it = banned_.find(id);
    if (it == banned_.end()) {
        return false;
    }
    if (Clock::now() >= it->second) {
        banned_.erase(it);
        return false;
    }
    return true;
}

void ClusterNode::Impl::ensureLink(const Endpoint& endpoint, bool seed, const NodeId& id)
{
    if (stopping_.load() || id == id_ || banned(id)) {
        return;
    }
    const std::lock_guard lock(linksMutex_);
    if (links_.size() >= kMaxMembers * 2) {
        return;
    }
    const std::string key = endpoint.text();
    if (links_.contains(key)) {
        return;
    }
    if (!id.empty()) {
        for (auto& [name, link] : links_) {
            if (link->id == id && !link->retired.load()) {
                return; // already linked under another address
            }
        }
    }
    auto link = std::make_unique<PeerLink>();
    link->endpoint = endpoint;
    link->id = id;
    link->seed = seed;
    PeerLink* raw = link.get();
    link->thread = std::thread([this, raw] { peerLoop(*raw); });
    links_.emplace(key, std::move(link));
}

void ClusterNode::Impl::peerLoop(PeerLink& link)
{
    Endpoint endpoint;
    {
        const std::lock_guard lock(linksMutex_);
        endpoint = link.endpoint;
    }
    auto client = std::make_unique<BusClient>(endpoint, credentials());
    while (!stopping_.load() && !link.retired.load()) {
        NodeId known;
        {
            const std::lock_guard lock(linksMutex_);
            known = link.id;
            if (!(link.endpoint == endpoint)) {
                endpoint = link.endpoint;
                client = std::make_unique<BusClient>(endpoint, credentials());
            }
        }
        if (banned(known)) {
            link.retired = true;
            break;
        }
        try {
            heartbeat(*client, link);
        } catch (const BusError& error) {
            ++counters_.heartbeatFailures;
            client->close();
            const std::string text = error.what();
            if (!known.empty()) {
                membership_->failed(known, text);
            }
            if (text.find("is this node itself") != std::string::npos) {
                link.retired = true; // a seed list that names this node
                break;
            }
            miniredis::log::debug(kLog, "Heartbeat: " + text);
        } catch (const std::exception& error) {
            ++counters_.heartbeatFailures;
            client->close();
            miniredis::log::warning(kLog, std::string("Heartbeat failed: ") + error.what());
        }
        if (!sleepFor(config_.heartbeatInterval)) {
            break;
        }
    }
}

void ClusterNode::Impl::heartbeat(BusClient& client, PeerLink& link)
{
    if (!client.connected()) {
        client.connect();
        const NodeId peer = client.peerId();
        const std::lock_guard lock(linksMutex_);
        for (auto& [name, other] : links_) {
            if (other.get() != &link && other->id == peer && !other->retired.load()) {
                link.retired = true; // another link already serves that node
                return;
            }
        }
        link.id = peer;
    }
    std::vector<std::string> fields;
    appendNodeInfo(fields, selfInfo());
    const Reply reply = client.call(MessageType::Heartbeat, std::move(fields));
    ++counters_.heartbeatsSent;
    if (reply.type == Reply::Type::Error) {
        throw BusError("heartbeat refused by " + client.endpoint().text() + ": " + errorText(reply), true);
    }
    if (reply.type != Reply::Type::Array || reply.elements.size() != 2 ||
        reply.elements[0].type != Reply::Type::Array || reply.elements[1].type != Reply::Type::Array) {
        throw BusError("malformed heartbeat reply from " + client.endpoint().text(), true);
    }
    std::vector<std::string> infoFields;
    for (const Reply& field : reply.elements[0].elements) {
        infoFields.push_back(field.text);
    }
    std::string error;
    auto info = decodeNodeInfo(infoFields, error);
    if (!info || info->id != client.peerId()) {
        throw BusError("malformed heartbeat reply from " + client.endpoint().text() + ": " +
                           (info ? std::string("wrong node id") : error),
                       true);
    }
    std::vector<std::pair<NodeId, Endpoint>> others;
    for (const Reply& entry : reply.elements[1].elements) {
        const std::size_t space = entry.text.find(' ');
        if (space == std::string::npos) {
            continue;
        }
        auto endpoint = parseEndpoint(std::string_view(entry.text).substr(space + 1));
        const std::string id = entry.text.substr(0, space);
        if (endpoint && isValidNodeId(id)) {
            others.emplace_back(id, std::move(*endpoint));
        }
    }
    learned(*info, others);
}

void ClusterNode::Impl::learned(const NodeInfo& info, const std::vector<std::pair<NodeId, Endpoint>>& others)
{
    if (banned(info.id)) {
        return;
    }
    // A member that restarted (new start time) or moved: idle pooled
    // connections lead to the old process or address. Reusing one would
    // turn the next forwarded command into an "unknown outcome" error.
    if (const auto previous = membership_->find(info.id);
        previous && (previous->info.startedUnixMs != info.startedUnixMs || !(previous->info.bus == info.bus))) {
        dropPooled(previous->info.bus);
    }
    std::vector<Membership::Transition> transitions;
    if (!membership_->heard(info, Clock::now(), &transitions)) {
        return;
    }
    for (const auto& t : transitions) {
        miniredis::log::info(kLog, "Node " + shortId(t.id) + " (" + info.bus.text() + "): " +
                                       std::string(nodeStateName(t.from)) + " -> " +
                                       std::string(nodeStateName(t.to)));
    }
    // Keep the link pointed at the address the member advertises now.
    {
        const std::lock_guard lock(linksMutex_);
        for (auto& [name, link] : links_) {
            if (link->id == info.id && !(link->endpoint == info.bus) && !link->retired.load()) {
                link->endpoint = info.bus;
            }
        }
    }
    bool stepDownNeeded = false;
    bool follow = false;
    bool peersChanged = false;
    {
        const std::lock_guard lock(mutex_);
        // One entry per node: a node that comes back on another address
        // replaces its old one rather than looking like another member.
        const auto known = knownPeers_.find(info.id);
        if (known == knownPeers_.end()) {
            if (info.state != NodeState::Leaving && info.state != NodeState::Stopped) {
                knownPeers_.emplace(info.id, info.bus);
                peersChanged = true;
            }
        } else if (!(known->second == info.bus)) {
            known->second = info.bus;
            peersChanged = true;
        }
        if (selfState_ == NodeState::Joining) {
            selfState_ = NodeState::Healthy;
        }
        // Shard map: newer versions are pulled (by the monitor thread);
        // the same version with different contents is a conflict.
        if (info.mapVersion > map_.version()) {
            if (std::find(pendingMapPulls_.begin(), pendingMapPulls_.end(), info.bus) == pendingMapPulls_.end()) {
                pendingMapPulls_.push_back(info.bus);
            }
        } else if (info.mapVersion != 0 && info.mapVersion == map_.version() && info.mapHash != map_.hash()) {
            if (!mapConflict_) {
                ++mapConflicts_;
                miniredis::log::error(kLog, "Shard map conflict: node " + shortId(info.id) + " has version " +
                                                std::to_string(info.mapVersion) + " with hash " + info.mapHash +
                                                ", this node has " + map_.hash() +
                                                "; routing is refused until the nodes agree (docs/sharding.md, "
                                                "shard map conflicts)");
            }
            mapConflict_ = true;
            mapConflictDetail_ = "version " + std::to_string(info.mapVersion) + ": hash " + map_.hash() +
                                 " here, " + info.mapHash + " on " + shortId(info.id);
        }
        // A replica learns its group and the epoch from its primary - while
        // that is still a primary. One that stepped down reports the epoch
        // of its successor; adopting it here would hide that successor (a
        // primary at the same epoch is not "newer"), and this replica would
        // never follow it.
        if (role_ == Role::Replica && info.id == primaryId_ && info.role == Role::Primary) {
            if (!info.group.empty()) {
                group_ = info.group;
            }
            epoch_ = std::max(epoch_, info.epoch);
        }
        // Another member of this replica's group was promoted: follow it.
        if (role_ == Role::Replica && info.role == Role::Primary && !group_.empty() && info.group == group_ &&
            info.epoch > epoch_ && info.id != primaryId_ && info.state != NodeState::Leaving &&
            info.state != NodeState::Stopped) {
            follow = true;
        }
        // A primary of this node's own group at a higher epoch replaced it.
        if (role_ == Role::Primary && info.role == Role::Primary && info.group == group_ && info.epoch > epoch_ &&
            info.state != NodeState::Leaving && info.state != NodeState::Stopped) {
            stepDownNeeded = true;
        }
    }
    if (peersChanged) {
        // Kept at once: after a crash, the node must still know how big
        // the cluster is to fence itself correctly.
        try {
            persistState(false);
        } catch (const std::exception& error) {
            miniredis::log::error(kLog, "Could not record the known nodes", error);
        }
    }
    if (stepDownNeeded) {
        stepDown(info);
    }
    if (follow) {
        followPrimary(info.bus, info.id, info.epoch);
    }
    for (const auto& [id, endpoint] : others) {
        if (id != id_ && !membership_->find(id)) {
            ensureLink(endpoint, false, id);
        }
    }
}

// --- Monitoring and fencing ---------------------------------------------------------------

void ClusterNode::Impl::monitorLoop()
{
    const auto period = std::max(std::chrono::milliseconds(50), config_.heartbeatInterval / 2);
    while (sleepFor(period)) {
        try {
            for (const auto& t : membership_->tick(Clock::now())) {
                const auto member = membership_->find(t.id);
                const std::string where = member ? " (" + member->info.bus.text() + ")" : std::string();
                const std::string text = "Node " + shortId(t.id) + where + ": " +
                                         std::string(nodeStateName(t.from)) + " -> " +
                                         std::string(nodeStateName(t.to)) + " (suspected: no heartbeat)";
                if (t.to == NodeState::Unreachable) {
                    miniredis::log::warning(kLog, text);
                    if (member) {
                        dropPooled(member->info.bus);
                    }
                } else {
                    miniredis::log::info(kLog, text);
                }
            }
            evaluateFence();
            reviewMapConflict();
            std::vector<Endpoint> pulls;
            {
                const std::lock_guard lock(mutex_);
                pulls.swap(pendingMapPulls_);
            }
            for (const Endpoint& endpoint : pulls) {
                (void)pullMap(endpoint);
            }
            cleanupSyncs(false);
        } catch (const std::exception& error) {
            miniredis::log::error(kLog, "Cluster monitor", error);
        }
    }
}

// A conflict lasts while some member's last report has this node's map
// version with other contents. It ends when that member adopts this map,
// moves to another version, or is forgotten; a member that is down keeps
// its last report, so stopping the wrong node does not end it by itself.
void ClusterNode::Impl::reviewMapConflict()
{
    const auto members = membership_->members();
    const std::lock_guard lock(mutex_);
    if (!mapConflict_) {
        return;
    }
    for (const auto& member : members) {
        if (member.info.mapVersion != 0 && member.info.mapVersion == map_.version() &&
            member.info.mapHash != map_.hash()) {
            return;
        }
    }
    miniredis::log::info(kLog, "Shard map conflict resolved: every known node agrees with version " +
                                   std::to_string(map_.version()) + " (" + map_.hash() + ")");
    mapConflict_ = false;
    mapConflictDetail_.clear();
}

void ClusterNode::Impl::evaluateFence()
{
    const auto members = membership_->members();
    std::size_t reachable = 0;
    for (const auto& member : members) {
        if (member.state == NodeState::Healthy || member.state == NodeState::Unhealthy) {
            ++reachable;
        }
    }
    const std::lock_guard lock(mutex_);
    if (role_ != Role::Primary) {
        return;
    }
    // A reachable member that reports this group at a newer epoch (its new
    // primary, or a replica that already follows it) means this node was
    // replaced: the fence stays until it steps down.
    std::optional<NodeId> newer;
    for (const auto& member : members) {
        const bool heard = member.state == NodeState::Healthy || member.state == NodeState::Unhealthy;
        if (heard && !group_.empty() && member.info.group == group_ && member.info.epoch > epoch_) {
            newer = member.info.id;
        }
    }
    // Nodes this one knows about (itself included). Members that left
    // cleanly still count: a majority is of the configured cluster.
    std::set<NodeId> nodes;
    for (const auto& [peerId, bus] : knownPeers_) {
        nodes.insert(peerId);
    }
    for (const auto& member : members) {
        nodes.insert(member.info.id);
    }
    const std::size_t total = nodes.size() + 1;
    const bool majority = reachable + 1 > total / 2;
    if (fenced_) {
        if (fenceReason_.rfind("restarted", 0) == 0 || fenceReason_.rfind("minority", 0) == 0) {
            if (majority && newer) {
                fenceReason_ = "restarted; node " + shortId(*newer) + " reports this group at a newer epoch";
            } else if (majority) {
                miniredis::log::info(kLog, "Write fence lifted: " + std::to_string(reachable + 1) + " of " +
                                               std::to_string(total) +
                                               " nodes reachable and no newer primary of this group");
                fenced_ = false;
                fenceReason_.clear();
            }
        }
        return;
    }
    // With three or more nodes, a primary cut off from the majority stops
    // accepting writes: the majority side may promote a replica.
    if (total >= 3 && !majority) {
        fenced_ = true;
        fenceReason_ = "minority partition: only " + std::to_string(reachable + 1) + " of " + std::to_string(total) +
                       " nodes reachable";
        miniredis::log::warning(kLog, "Writes fenced: " + fenceReason_);
    }
}

// --- Bus client pool -----------------------------------------------------------------------

std::unique_ptr<BusClient> ClusterNode::Impl::acquire(const Endpoint& endpoint)
{
    {
        const std::lock_guard lock(poolMutex_);
        auto it = pool_.find(endpoint.text());
        if (it != pool_.end() && !it->second.empty()) {
            auto client = std::move(it->second.back());
            it->second.pop_back();
            return client;
        }
    }
    return std::make_unique<BusClient>(endpoint, credentials());
}

void ClusterNode::Impl::dropPooled(const Endpoint& endpoint)
{
    std::vector<std::unique_ptr<BusClient>> stale;
    {
        const std::lock_guard lock(poolMutex_);
        if (auto it = pool_.find(endpoint.text()); it != pool_.end()) {
            stale.swap(it->second);
        }
    }
    // Closed here, outside the lock (as the destructors run).
}

void ClusterNode::Impl::release(std::unique_ptr<BusClient> client)
{
    if (!client || !client->connected() || stopping_.load()) {
        return;
    }
    const std::lock_guard lock(poolMutex_);
    auto& idle = pool_[client->endpoint().text()];
    if (idle.size() < 8) {
        idle.push_back(std::move(client));
    }
}

std::optional<Endpoint> ClusterNode::Impl::endpointOf(const NodeId& id) const
{
    if (const auto member = membership_->find(id)) {
        return member->info.bus;
    }
    return std::nullopt;
}

// --- Status ---------------------------------------------------------------------------------

std::string ClusterNode::Impl::healthText(std::vector<std::string>* problems, bool* degraded, bool* failed) const
{
    *degraded = false;
    *failed = false;
    const auto add = [&](std::string problem, bool fatal) {
        problems->push_back(std::move(problem));
        (fatal ? *failed : *degraded) = true;
    };
    const auto members = membership_->members();
    std::map<NodeId, NodeState> states;
    for (const auto& member : members) {
        states[member.info.id] = member.state;
        if (member.state == NodeState::Unreachable) {
            add("node " + shortId(member.info.id) + " (" + member.info.bus.text() + ") is unreachable", false);
        } else if (member.state == NodeState::Unhealthy) {
            add("node " + shortId(member.info.id) + " (" + member.info.bus.text() + ") is suspected (late heartbeats)",
                false);
        }
    }
    const std::lock_guard lock(mutex_);
    if (selfState_ == NodeState::Stopped || selfState_ == NodeState::Leaving) {
        add("this node is " + std::string(nodeStateName(selfState_)), true);
    }
    if (fenced_) {
        add("writes are fenced: " + fenceReason_, false);
    }
    if (coordinated_ && role_ == Role::Primary && !leaseValid()) {
        add("writes are refused: " + leaseRefusal(), false);
    }
    if (role_ == Role::Replica && !linkSynced_) {
        add("replica is not in sync with its primary (" + linkState_ + (linkError_.empty() ? "" : ": " + linkError_) +
                ")",
            false);
    }
    if (mapConflict_) {
        add("shard map conflict (" + mapConflictDetail_ + ")", true);
    }
    if (!map_.empty()) {
        const std::size_t assigned = map_.assignedSlots();
        if (assigned < kSlotCount) {
            add(std::to_string(kSlotCount - assigned) + " hash slots have no owner", true);
        }
        for (const NodeId& owner : map_.owners()) {
            if (owner == id_) {
                continue;
            }
            const auto it = states.find(owner);
            if (it == states.end() || it->second == NodeState::Unreachable || it->second == NodeState::Stopped) {
                add("the owner of " + std::to_string(map_.slotsOwnedBy(owner)) + " slots (" + shortId(owner) +
                        ") is unreachable: those keys are unavailable",
                    true);
            }
        }
    }
    if (migration_) {
        add("slot migration " + migration_->id + " in progress (" +
                std::string(migrationPhaseName(migration_->phase)) + ")",
            false);
    }
    return *failed ? "fail" : *degraded ? "degraded" : "ok";
}

ClusterStatus ClusterNode::Impl::status() const
{
    ClusterStatus status;
    bool degraded = false;
    bool failed = false;
    status.health = healthText(&status.problems, &degraded, &failed);
    status.name = config_.name;
    status.self = id_;
    const auto now = Clock::now();
    MemberStatus self;
    self.info = selfInfo();
    self.state = self.info.state;
    self.self = true;
    self.lastHeardMsAgo = 0;
    status.state = self.state;
    status.members.push_back(std::move(self));
    for (const auto& member : membership_->members()) {
        MemberStatus entry;
        entry.info = member.info;
        entry.state = member.state;
        entry.lastHeardMsAgo = member.everHeard ? msSince(member.lastHeard, now) : -1;
        entry.failures = member.failures;
        entry.lastError = member.lastError;
        status.members.push_back(std::move(entry));
    }
    status.replication = replicationStatus();
    {
        const std::lock_guard lock(mutex_);
        status.mapVersion = map_.version();
        status.mapHash = map_.empty() ? std::string() : map_.hash();
        status.ranges = map_.ranges();
        status.slotsAssigned = map_.assignedSlots();
        status.mapConflict = mapConflict_;
        status.mapConflictDetail = mapConflictDetail_;
        status.migrations = pastMigrations_;
        if (migration_) {
            status.migrations.push_back(*migration_);
        }
    }
    const Counters& c = counters_;
    status.counters = ClusterCounters{c.forwarded.load(),     c.forwardFailures.load(),   c.routingErrors.load(),
                                      c.crossSlot.load(),     c.staleRoutes.load(),       c.heartbeatsSent.load(),
                                      c.heartbeatFailures.load(), c.busAuthFailures.load(), c.busProtocolErrors.load(),
                                      c.fullSyncs.load(),     c.partialSyncs.load(),      c.promotions.load(),
                                      c.demotions.load(),     c.ackTimeouts.load(),       c.migrationsDone.load(),
                                      c.migrationsFailed.load(), c.keysMigrated.load(),   c.votesGranted.load(),
                                      c.votesRefused.load(),  c.leaseLosses.load()};
    return status;
}

// --- CLUSTER command ----------------------------------------------------------------------------

Reply ClusterNode::Impl::clusterCommand(const std::vector<std::string>& arguments)
{
    if (arguments.empty()) {
        return errorReply("CLUSTER needs a subcommand; CLUSTER HELP lists them.");
    }
    const std::string sub = upper(arguments[0]);
    const auto expect = [&](std::size_t count, const char* usage) -> std::optional<Reply> {
        if (arguments.size() != count) {
            return errorReply(std::string("Usage: ") + usage);
        }
        return std::nullopt;
    };
    if (sub == "HELP") {
        static const char* const lines[] = {
            "CLUSTER INFO                      cluster state and this node's view",
            "CLUSTER NODES                     every known node, one per line",
            "CLUSTER HEALTH                    ok, degraded or fail, and why",
            "CLUSTER MYID                      this node's id",
            "CLUSTER REPLICATION               role, offsets, replicas and lag",
            "CLUSTER SHARDS                    slot ranges and their owners",
            "CLUSTER KEYSLOT key               the hash slot of a key",
            "CLUSTER ROUTING key               where a key's commands are executed",
            "CLUSTER MIGRATIONS                slot migrations, current and recent",
            "CLUSTER SETUP                     (admin) assign all slots evenly to the primaries",
            "CLUSTER MIGRATE ranges node-id    (admin) move slots to another primary",
            "CLUSTER REBALANCE                 (admin) migrate slots until primaries own equal shares",
            "CLUSTER PROMOTE [FORCE] [ACCEPT-DATA-LOSS] [UNCOORDINATED]  (admin) make this replica the primary "
            "(manual failover, decided by the voters); on a primary that lost its write lease, reclaim it",
            "CLUSTER UNFENCE                   (admin) allow writes on a fenced primary",
            "CLUSTER FORGET node-id            (admin) remove a node from this node's member list",
        };
        std::vector<Reply> items;
        for (const char* line : lines) {
            items.push_back(Reply::bulk(line));
        }
        return Reply::array(std::move(items));
    }
    if (sub == "MYID") {
        if (auto usage = expect(1, "CLUSTER MYID")) {
            return *usage;
        }
        return Reply::bulk(id_);
    }
    if (sub == "INFO") {
        if (auto usage = expect(1, "CLUSTER INFO")) {
            return *usage;
        }
        const ClusterStatus s = status();
        std::size_t healthy = 0;
        std::size_t suspected = 0;
        std::size_t unreachable = 0;
        for (const auto& member : s.members) {
            if (member.self) {
                continue;
            }
            healthy += member.state == NodeState::Healthy ? 1 : 0;
            suspected += member.state == NodeState::Unhealthy ? 1 : 0;
            unreachable += member.state == NodeState::Unreachable ? 1 : 0;
        }
        std::ostringstream out;
        out << "cluster_enabled:1\n"
            << "cluster_name:" << s.name << "\n"
            << "cluster_state:" << s.health << "\n"
            << "cluster_known_nodes:" << s.members.size() << "\n"
            << "cluster_healthy_nodes:" << healthy + 1 << "\n"
            << "cluster_suspected_nodes:" << suspected << "\n"
            << "cluster_unreachable_nodes:" << unreachable << "\n"
            << "cluster_slots_assigned:" << s.slotsAssigned << "\n"
            << "cluster_shard_map_version:" << s.mapVersion << "\n"
            << "cluster_shard_map_conflict:" << (s.mapConflict ? 1 : 0) << "\n"
            << "my_id:" << s.self << "\n"
            << "my_state:" << nodeStateName(s.state) << "\n"
            << "my_role:" << roleName(s.replication.role) << "\n"
            << "my_epoch:" << s.replication.epoch << "\n"
            << "my_fenced:" << (s.replication.fenced ? 1 : 0) << "\n"
            << "my_bus:" << s.members.front().info.bus.text() << "\n"
            << "failure_detection:suspicion (heartbeat " << config_.heartbeatInterval.count() << " ms, timeout "
            << config_.failureTimeout.count() << " ms)\n";
        for (const auto& problem : s.problems) {
            out << "problem:" << problem << "\n";
        }
        std::string text = out.str();
        text.pop_back();
        return Reply::bulk(std::move(text));
    }
    if (sub == "NODES") {
        if (auto usage = expect(1, "CLUSTER NODES")) {
            return *usage;
        }
        const ClusterStatus s = status();
        std::string text;
        for (const auto& member : s.members) {
            const NodeInfo& i = member.info;
            std::string flags = member.self ? "myself" : "";
            const auto flag = [&](bool on, const char* name) {
                if (on) {
                    flags += (flags.empty() ? "" : ",") + std::string(name);
                }
            };
            flag(i.fenced, "fenced");
            flag(i.role == Role::Replica && i.synced, "synced");
            std::string slots;
            for (const auto& [range, owner] : s.ranges) {
                if (owner == i.id) {
                    slots += (slots.empty() ? "" : ",") + range.text();
                }
            }
            text += i.id + " " + i.bus.text() + " " + (i.clientHost.empty() ? "-" : i.clientHost) + ":" +
                    std::to_string(i.respPort) + " " + std::string(roleName(i.role)) + " " +
                    std::string(nodeStateName(member.state)) + " epoch=" + std::to_string(i.epoch) +
                    " primary=" + (i.primaryId.empty() ? "-" : shortId(i.primaryId)) +
                    " offset=" + std::to_string(i.replOffset) + " flags=" + (flags.empty() ? "-" : flags) +
                    " slots=" + (slots.empty() ? "-" : slots) + " heard=" +
                    (member.self ? std::string("now")
                                 : member.lastHeardMsAgo < 0 ? std::string("never")
                                                             : std::to_string(member.lastHeardMsAgo) + "ms") +
                    "\n";
        }
        if (!text.empty()) {
            text.pop_back();
        }
        return Reply::bulk(std::move(text));
    }
    if (sub == "HEALTH") {
        if (auto usage = expect(1, "CLUSTER HEALTH")) {
            return *usage;
        }
        std::vector<std::string> problems;
        bool degraded = false;
        bool failed = false;
        std::string text = healthText(&problems, &degraded, &failed);
        for (const auto& problem : problems) {
            text += "\n" + problem;
        }
        return Reply::bulk(std::move(text));
    }
    if (sub == "FORGET") {
        if (auto usage = expect(2, "CLUSTER FORGET node-id")) {
            return *usage;
        }
        const NodeId& target = arguments[1];
        if (target == id_) {
            return errorReply("A node cannot forget itself.");
        }
        if (!membership_->forget(target)) {
            return errorReply("Unknown node " + target + ".");
        }
        {
            const std::lock_guard lock(mutex_);
            banned_[target] = Clock::now() + kForgetBan;
            knownPeers_.erase(target); // no longer part of the majority
        }
        try {
            persistState(false);
        } catch (const std::exception& error) {
            miniredis::log::error(kLog, "Could not record the forgotten node", error);
        }
        {
            const std::lock_guard lock(linksMutex_);
            for (auto& [name, link] : links_) {
                if (link->id == target) {
                    link->retired = true;
                }
            }
        }
        miniredis::log::info(kLog, "Forgot node " + target + " (ignored for 60 s; forget it on every node)");
        return Reply::simple("OK");
    }
    if (sub == "UNFENCE") {
        if (auto usage = expect(1, "CLUSTER UNFENCE")) {
            return *usage;
        }
        const std::lock_guard lock(mutex_);
        if (role_ != Role::Primary) {
            return errorReply("Only a primary can be fenced.");
        }
        if (!fenced_) {
            return Reply::simple("OK");
        }
        miniredis::log::warning(kLog, "Write fence lifted by an administrator (was: " + fenceReason_ + ")");
        fenced_ = false;
        fenceReason_.clear();
        return Reply::simple("OK");
    }
    if (sub == "REPLICATION") {
        if (auto usage = expect(1, "CLUSTER REPLICATION")) {
            return *usage;
        }
        return replicationText();
    }
    if (sub == "PROMOTE") {
        bool force = false;
        bool acceptDataLoss = false;
        bool uncoordinated = false;
        for (std::size_t i = 1; i < arguments.size(); ++i) {
            const std::string option = upper(arguments[i]);
            if (option == "FORCE" && !force) {
                force = true;
            } else if (option == "ACCEPT-DATA-LOSS" && !acceptDataLoss) {
                acceptDataLoss = true;
            } else if (option == "UNCOORDINATED" && !uncoordinated) {
                uncoordinated = true;
            } else {
                return errorReply("Usage: CLUSTER PROMOTE [FORCE] [ACCEPT-DATA-LOSS] [UNCOORDINATED]");
            }
        }
        return promote(force, acceptDataLoss, uncoordinated);
    }
    if (sub == "SHARDS") {
        if (auto usage = expect(1, "CLUSTER SHARDS")) {
            return *usage;
        }
        return shardsText();
    }
    if (sub == "KEYSLOT") {
        if (auto usage = expect(2, "CLUSTER KEYSLOT key")) {
            return *usage;
        }
        return Reply::number(keySlot(arguments[1]));
    }
    if (sub == "ROUTING") {
        if (auto usage = expect(2, "CLUSTER ROUTING key")) {
            return *usage;
        }
        return routingText(arguments[1]);
    }
    if (sub == "MIGRATIONS") {
        if (auto usage = expect(1, "CLUSTER MIGRATIONS")) {
            return *usage;
        }
        return migrationsText();
    }
    if (sub == "SETUP") {
        if (auto usage = expect(1, "CLUSTER SETUP")) {
            return *usage;
        }
        return setupSlots();
    }
    if (sub == "MIGRATE") {
        if (auto usage = expect(3, "CLUSTER MIGRATE slot-ranges node-id")) {
            return *usage;
        }
        auto ranges = parseSlotRanges(arguments[1]);
        if (!ranges) {
            return errorReply("Invalid slot ranges '" + arguments[1] + "' (use e.g. 0-99,200).");
        }
        return startMigration(*ranges, arguments[2]);
    }
    if (sub == "REBALANCE") {
        if (auto usage = expect(1, "CLUSTER REBALANCE")) {
            return *usage;
        }
        return rebalance();
    }
    return errorReply("Unknown CLUSTER subcommand '" + arguments[0] + "'. Try CLUSTER HELP.");
}

// --- ClusterNode ------------------------------------------------------------------------------

ClusterNode::ClusterNode(ClusterConfig config, miniredis::server::MiniRedisService& service, bool persistence)
    : impl_(std::make_unique<Impl>(*this, std::move(config), service, persistence))
{
}

ClusterNode::~ClusterNode() = default;

void ClusterNode::start()
{
    impl_->start();
}

void ClusterNode::stop()
{
    impl_->stop();
}

void ClusterNode::markCleanShutdown()
{
    impl_->markCleanShutdown();
}

void ClusterNode::setClientAddress(std::string host, std::uint16_t respPort, std::uint16_t tcpPort,
                                   std::uint16_t httpPort)
{
    const std::lock_guard lock(impl_->mutex_);
    auto& config = impl_->config_;
    // A wildcard listen address is not one a client can dial: prefer the
    // address other nodes use for this one.
    if (host == "0.0.0.0" || host == "::" || host.empty()) {
        host = config.advertise ? config.advertise->host : config.bindHost;
    }
    config.clientHost = std::move(host);
    config.respPort = respPort;
    config.tcpPort = tcpPort;
    config.httpPort = httpPort;
}

const NodeId& ClusterNode::id() const noexcept
{
    return impl_->id_;
}

std::uint16_t ClusterNode::busPort() const
{
    const std::lock_guard lock(impl_->mutex_);
    return impl_->config_.port;
}

ClusterStatus ClusterNode::status() const
{
    return impl_->status();
}

Reply ClusterNode::clusterCommand(const std::vector<std::string>& arguments)
{
    return impl_->clusterCommand(arguments);
}

std::optional<ReplyResult> ClusterNode::route(const miniredis::parser::Command& command, std::shared_ptr<void>& hold)
{
    return impl_->route(command, hold);
}

std::optional<std::string> ClusterNode::beforeWrite()
{
    return impl_->gateBeforeWrite();
}

std::optional<std::string> ClusterNode::afterWrite()
{
    return impl_->gateAfterWrite();
}

miniredis::server::HealthMonitor::Probe ClusterNode::healthProbe()
{
    return [this] {
        std::vector<std::string> problems;
        bool degraded = false;
        bool failed = false;
        (void)impl_->healthText(&problems, &degraded, &failed);
        miniredis::server::ComponentHealth health;
        health.name = "cluster";
        health.state = failed     ? miniredis::server::HealthState::Down
                       : degraded ? miniredis::server::HealthState::Degraded
                                  : miniredis::server::HealthState::Ok;
        health.detail = problems.empty() ? std::string("ok") : problems.front();
        if (problems.size() > 1) {
            health.detail += " (+" + std::to_string(problems.size() - 1) + " more)";
        }
        return health;
    };
}

std::vector<miniredis::metrics::Registration> ClusterNode::registerMetrics(miniredis::metrics::MetricsRegistry& registry)
{
    using miniredis::metrics::Type;
    std::vector<miniredis::metrics::Registration> out;
    Impl* impl = impl_.get();
    const auto counter = [&](const std::string& name, const std::string& help, std::atomic<std::uint64_t>& value,
                             miniredis::metrics::Labels labels = {}) {
        out.push_back(registry.function(Type::Counter, name, help, labels,
                                        [&value] { return static_cast<double>(value.load()); }));
    };
    auto& c = impl->counters_;
    counter("miniredis_cluster_forwarded_total", "Commands forwarded to the node that owns their slot", c.forwarded);
    counter("miniredis_cluster_forward_failures_total", "Forwarded commands whose owner could not be reached",
            c.forwardFailures);
    counter("miniredis_cluster_routing_errors_total", "Commands refused by routing", c.routingErrors,
            {{"reason", "other"}});
    counter("miniredis_cluster_routing_errors_total", "Commands refused by routing", c.crossSlot,
            {{"reason", "crossslot"}});
    counter("miniredis_cluster_routing_errors_total", "Commands refused by routing", c.staleRoutes,
            {{"reason", "stale_map"}});
    counter("miniredis_cluster_heartbeats_total", "Heartbeat exchanges by outcome", c.heartbeatsSent,
            {{"outcome", "ok"}});
    counter("miniredis_cluster_heartbeats_total", "Heartbeat exchanges by outcome", c.heartbeatFailures,
            {{"outcome", "failed"}});
    counter("miniredis_cluster_bus_auth_failures_total", "Cluster bus connections that failed authentication",
            c.busAuthFailures);
    counter("miniredis_cluster_bus_protocol_errors_total", "Malformed cluster bus messages", c.busProtocolErrors);
    counter("miniredis_replication_syncs_total", "Replica synchronisations by kind", c.fullSyncs, {{"kind", "full"}});
    counter("miniredis_replication_syncs_total", "Replica synchronisations by kind", c.partialSyncs,
            {{"kind", "partial"}});
    counter("miniredis_replication_promotions_total", "Times this node was promoted to primary", c.promotions);
    counter("miniredis_replication_demotions_total", "Times this node stepped down to replica", c.demotions);
    counter("miniredis_replication_ack_timeouts_total", "Writes that did not get enough replica acknowledgements",
            c.ackTimeouts);
    counter("miniredis_migrations_total", "Slot migrations by outcome", c.migrationsDone, {{"outcome", "done"}});
    counter("miniredis_migrations_total", "Slot migrations by outcome", c.migrationsFailed, {{"outcome", "failed"}});
    counter("miniredis_migration_keys_total", "Keys copied by slot migrations", c.keysMigrated);
    counter("miniredis_promotion_votes_total", "Promotion votes this node answered, as a voter, by outcome",
            c.votesGranted, {{"outcome", "granted"}});
    counter("miniredis_promotion_votes_total", "Promotion votes this node answered, as a voter, by outcome",
            c.votesRefused, {{"outcome", "refused"}});
    counter("miniredis_write_lease_losses_total",
            "Times a voter told this primary that a newer epoch of its group was promised", c.leaseLosses);
    const auto gauge = [&](const std::string& name, const std::string& help, std::function<double()> read,
                           miniredis::metrics::Labels labels = {}) {
        out.push_back(registry.function(Type::Gauge, name, help, labels, std::move(read)));
    };
    for (const NodeState state : {NodeState::Healthy, NodeState::Unhealthy, NodeState::Unreachable,
                                  NodeState::Joining, NodeState::Leaving, NodeState::Stopped}) {
        gauge("miniredis_cluster_nodes", "Other known nodes by state as this node sees them",
              [impl, state] {
                  double count = 0;
                  for (const auto& member : impl->membership_->members()) {
                      count += member.state == state ? 1 : 0;
                  }
                  return count;
              },
              {{"state", std::string(nodeStateName(state))}});
    }
    gauge("miniredis_cluster_epoch", "This node's configuration epoch", [impl] {
        const std::lock_guard lock(impl->mutex_);
        return static_cast<double>(impl->epoch_);
    });
    gauge("miniredis_cluster_fenced", "1 while this primary refuses writes (fenced)", [impl] {
        const std::lock_guard lock(impl->mutex_);
        return impl->fenced_ ? 1.0 : 0.0;
    });
    gauge("miniredis_cluster_is_primary", "1 if this node is a primary", [impl] {
        const std::lock_guard lock(impl->mutex_);
        return impl->role_ == Role::Primary ? 1.0 : 0.0;
    });
    gauge("miniredis_cluster_shard_map_version", "Version of the shard map this node uses", [impl] {
        const std::lock_guard lock(impl->mutex_);
        return static_cast<double>(impl->map_.version());
    });
    gauge("miniredis_cluster_slots_owned", "Hash slots this node owns", [impl] {
        const std::lock_guard lock(impl->mutex_);
        return static_cast<double>(impl->map_.slotsOwnedBy(impl->id_));
    });
    gauge("miniredis_replication_offset", "Last replication offset (primary: written; replica: applied)", [impl] {
        return static_cast<double>(impl->replicationStatus().offset);
    });
    gauge("miniredis_replication_lag_records", "A replica's distance from its primary, in records", [impl] {
        return static_cast<double>(impl->replicationStatus().lagRecords);
    });
    gauge("miniredis_replication_connected_replicas", "Replicas streaming from this primary", [impl] {
        double count = 0;
        for (const auto& replica : impl->replicationStatus().replicas) {
            count += replica.online ? 1 : 0;
        }
        return count;
    });
    gauge("miniredis_replication_backlog_bytes", "Bytes of replication history kept in memory", [impl] {
        return static_cast<double>(impl->log_.position().backlogBytes);
    });
    return out;
}

} // namespace miniredis::cluster
