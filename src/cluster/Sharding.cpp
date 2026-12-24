// ClusterNode sharding: key routing and forwarding, shard map propagation,
// slot assignment and controlled slot migration. See docs/sharding.md.

#include <algorithm>
#include <cstdlib>
#include <set>
#include <sstream>

#include "ClusterNodeImpl.hpp"
#include "log/Logger.hpp"
#include "parser/CommandTable.hpp"
#include "persistence/FileIo.hpp"
#include "security/Security.hpp"

namespace miniredis::cluster {

namespace {

constexpr std::string_view kLog = "sharding";
constexpr std::size_t kMigrationBatchBytes = 4 * 1024 * 1024;
constexpr std::size_t kMigrationBatchKeys = 2000;
constexpr std::size_t kMaxPastMigrations = 20;

using miniredis::parser::Command;
using miniredis::parser::CommandType;
using miniredis::storage::Mutation;

// FOR TESTS ONLY (docs/testing.md, "Fault injection"): with
// MINIREDIS_TEST_MIGRATION_HALT set to one of the points below, the source
// of a migration ends the process at once (no clean-up, as a crash would)
// when it reaches that point, so tests can interrupt a migration exactly
// there. Never set it outside tests. Points: "verified" (the target
// confirmed its copy; nothing committed), "committing" (the commit is
// recorded, the new map not yet installed), "committed" (the new map is
// installed and saved here; the source's keys are not yet deleted).
void haltForTest(std::string_view point)
{
    static const char* const configured = std::getenv("MINIREDIS_TEST_MIGRATION_HALT");
    if (configured != nullptr && point == configured) {
        miniredis::log::error(kLog, "MINIREDIS_TEST_MIGRATION_HALT: halting the process at '" + std::string(point) +
                                        "' (fault injection for tests)");
        std::_Exit(86);
    }
}

bool inRanges(std::uint16_t slot, const std::vector<SlotRange>& ranges)
{
    return std::any_of(ranges.begin(), ranges.end(), [slot](const SlotRange& r) { return r.contains(slot); });
}

// The key arguments of a command (empty for keyless commands).
std::vector<std::string_view> commandKeys(const Command& command)
{
    std::vector<std::string_view> keys;
    const auto* info = miniredis::parser::findCommand(command.type);
    if (info == nullptr || command.type == CommandType::CLUSTER) {
        return keys;
    }
    for (std::size_t i = 0; i < command.arguments.size(); ++i) {
        if (miniredis::parser::isKeyPosition(info->rule, i)) {
            keys.push_back(command.arguments[i]);
        }
    }
    return keys;
}

bool isWrite(const Command& command)
{
    const auto* info = miniredis::parser::findCommand(command.type);
    return info != nullptr && info->writes;
}

std::string slotsText(const std::set<std::uint16_t>& slots)
{
    std::string text;
    std::size_t shown = 0;
    for (const auto slot : slots) {
        if (shown++ == 5) {
            text += ", ...";
            break;
        }
        text += (text.empty() ? "" : ", ") + std::to_string(slot);
    }
    return text;
}

} // namespace

// --- Routing ---------------------------------------------------------------------------

std::optional<ReplyResult> ClusterNode::Impl::route(const Command& command, std::shared_ptr<void>& hold)
{
    if (command.type == CommandType::CLUSTER) {
        return replyResult(clusterCommand(command.arguments));
    }
    if (commandKeys(command).empty()) {
        return std::nullopt; // keyless commands act on this node only
    }
    bool sharded = false;
    {
        const std::lock_guard lock(mutex_);
        sharded = !map_.empty();
    }
    if (!sharded) {
        if (!isWrite(command)) {
            if (auto refusal = replicaReadRefusal()) {
                ++counters_.routingErrors;
                return replyResult(errorReply(*refusal));
            }
        }
        return std::nullopt; // writes on a replica are refused by the gate
    }
    return routeKeys(command, hold, false);
}

std::optional<ReplyResult> ClusterNode::Impl::routeKeys(const Command& command, std::shared_ptr<void>& hold,
                                                        bool retried)
{
    const bool write = isWrite(command);
    std::set<std::uint16_t> slots;
    for (const auto key : commandKeys(command)) {
        slots.insert(keySlot(key));
    }
    // A write holds the barrier while it executes, so a migration that
    // starts marks its slots only after admitted writes have finished.
    std::shared_ptr<std::shared_lock<std::shared_mutex>> barrier;
    if (write) {
        barrier = std::make_shared<std::shared_lock<std::shared_mutex>>(writeBarrier_);
    }
    NodeId owner;
    bool local = false;
    {
        const std::lock_guard lock(mutex_);
        if (mapConflict_) {
            ++counters_.routingErrors;
            return replyResult(errorReply("CLUSTERDOWN The shard map is in conflict (" + mapConflictDetail_ +
                                          "); routing is refused until an administrator resolves it."));
        }
        std::set<NodeId> owners;
        for (const auto slot : slots) {
            const auto slotOwner = map_.owner(slot);
            if (!slotOwner) {
                ++counters_.routingErrors;
                return replyResult(errorReply("CLUSTERDOWN Hash slot " + std::to_string(slot) +
                                              " has no owner in shard map version " +
                                              std::to_string(map_.version()) + "."));
            }
            owners.insert(*slotOwner);
        }
        if (owners.size() > 1) {
            ++counters_.crossSlot;
            return replyResult(errorReply("CROSSSLOT Keys in request don't hash to the same shard (slots " +
                                          slotsText(slots) +
                                          " have different owners); use a {hash tag} to keep related keys "
                                          "together."));
        }
        owner = *owners.begin();
        if (write) {
            for (const auto slot : slots) {
                if (migrating_[slot]) {
                    ++counters_.routingErrors;
                    return replyResult(errorReply("TRYAGAIN Hash slot " + std::to_string(slot) +
                                                  " is being migrated; writes to it are paused. Retry shortly."));
                }
            }
        }
        // A replica serves reads of its own group's slots; writes go to the
        // group's primary, like writes for any other group.
        local = owner == id_ || (!write && role_ == Role::Replica && owner == primaryId_);
    }
    if (local) {
        if (!write) {
            if (auto refusal = replicaReadRefusal()) {
                ++counters_.routingErrors;
                return replyResult(errorReply(*refusal));
            }
        }
        hold = barrier;
        return std::nullopt;
    }
    barrier.reset();
    return forward(owner, command, retried, hold);
}

ReplyResult ClusterNode::Impl::forward(const NodeId& owner, const Command& command, bool retried,
                                       std::shared_ptr<void>& hold)
{
    const auto member = membership_->find(owner);
    if (!member) {
        ++counters_.forwardFailures;
        return replyResult(errorReply("CLUSTERDOWN The node that owns this key (" + shortId(owner) +
                                      ") is not known to this node yet."));
    }
    if (member->state == NodeState::Unreachable || member->state == NodeState::Stopped) {
        ++counters_.forwardFailures;
        return replyResult(errorReply("CLUSTERDOWN The node that owns this key (" + shortId(owner) + ", " +
                                      member->info.bus.text() + ") is " +
                                      std::string(nodeStateName(member->state)) + "."));
    }
    const auto* info = miniredis::parser::findCommand(command.type);
    std::uint64_t version = 0;
    {
        const std::lock_guard lock(mutex_);
        version = map_.version();
    }
    std::vector<std::string> fields;
    fields.reserve(command.arguments.size() + 2);
    fields.push_back(std::to_string(version));
    fields.emplace_back(info->name);
    fields.insert(fields.end(), command.arguments.begin(), command.arguments.end());
    auto client = acquire(member->info.bus);
    Reply reply;
    try {
        client->connect(owner);
        reply = client->call(MessageType::Forward, std::move(fields));
    } catch (const BusError& error) {
        ++counters_.forwardFailures;
        if (!error.sent()) {
            return replyResult(errorReply("CLUSTERDOWN Cannot reach the node that owns this key (" +
                                          shortId(owner) + "): " + error.what()));
        }
        // Never retried: the owner may have executed it.
        return replyResult(errorReply("CLUSTERDOWN The node that owns this key (" + shortId(owner) +
                                      ") did not answer; the command may or may not have been executed."));
    }
    release(std::move(client));
    if (reply.type == Reply::Type::Error && reply.text.rfind("STALEMAP ", 0) == 0) {
        // The owner did not execute it: this node's map is out of date.
        ++counters_.staleRoutes;
        (void)pullMap(member->info.bus);
        if (!retried) {
            if (auto rerouted = routeKeys(command, hold, true)) {
                return std::move(*rerouted);
            }
            return service_.executeLocal(command);
        }
        return replyResult(errorReply("TRYAGAIN The shard map changed while routing; retry."));
    }
    ++counters_.forwarded;
    if (reply.type == Reply::Type::Error) {
        reply.text = errorText(reply);
    }
    return replyResult(std::move(reply));
}

// --- Forwarded commands (on the owner) ---------------------------------------------------

std::optional<Reply> ClusterNode::Impl::admitForwarded(const Command& command, std::uint64_t requesterVersion,
                                                       std::shared_ptr<void>& hold)
{
    const bool write = isWrite(command);
    std::shared_ptr<std::shared_lock<std::shared_mutex>> barrier;
    if (write) {
        barrier = std::make_shared<std::shared_lock<std::shared_mutex>>(writeBarrier_);
    }
    const std::lock_guard lock(mutex_);
    if (mapConflict_) {
        return errorReply("CLUSTERDOWN The shard map is in conflict on the owning node.");
    }
    for (const auto key : commandKeys(command)) {
        const std::uint16_t slot = keySlot(key);
        const auto owner = map_.owner(slot);
        if (!owner || *owner != id_) {
            if (requesterVersion > map_.version()) {
                // The sender knows a newer map: fetch it, and let it retry.
                return errorReply("TRYAGAIN The owning node is updating its shard map (version " +
                                  std::to_string(map_.version()) + " < " + std::to_string(requesterVersion) +
                                  "); retry.");
            }
            return errorReply("STALEMAP Hash slot " + std::to_string(slot) + " is owned by " +
                              (owner ? *owner : std::string("nobody")) + " in shard map version " +
                              std::to_string(map_.version()) + " (sender has version " +
                              std::to_string(requesterVersion) + ").");
        }
        if (write && migrating_[slot]) {
            return errorReply("TRYAGAIN Hash slot " + std::to_string(slot) +
                              " is being migrated; writes to it are paused. Retry shortly.");
        }
    }
    hold = barrier;
    return std::nullopt;
}

Reply ClusterNode::Impl::onForward(Message& message)
{
    const auto version = parseUnsigned(message.fields[0]);
    if (!version) {
        return errorReply("PROTOCOL malformed FORWARD");
    }
    std::vector<std::string> arguments(std::make_move_iterator(message.fields.begin() + 1),
                                       std::make_move_iterator(message.fields.end()));
    auto parsed = parser_.parseArguments(std::move(arguments));
    if (const auto* error = std::get_if<miniredis::parser::ParseError>(&parsed)) {
        return errorReply(error->message);
    }
    const Command& command = std::get<Command>(parsed);
    if (commandKeys(command).empty()) {
        return errorReply("PROTOCOL only key commands are forwarded");
    }
    {
        bool behind = false;
        {
            const std::lock_guard lock(mutex_);
            behind = *version > map_.version();
        }
        if (behind) {
            // Learn the newer map from the members before deciding.
            for (const auto& member : membership_->members()) {
                if (member.info.mapVersion >= *version) {
                    (void)pullMap(member.info.bus);
                    break;
                }
            }
        }
    }
    std::shared_ptr<void> hold;
    if (auto refusal = admitForwarded(command, *version, hold)) {
        return *refusal;
    }
    return service_.executeLocal(command).reply;
}

// --- Shard map propagation -------------------------------------------------------------------

Reply ClusterNode::Impl::onGetMap() const
{
    const std::lock_guard lock(mutex_);
    return Reply::bulk(map_.encode());
}

Reply ClusterNode::Impl::onPushMap(const Message& message)
{
    std::string error;
    auto map = ShardMap::decode(message.fields[0], error);
    if (!map) {
        return errorReply("PROTOCOL invalid shard map: " + error);
    }
    (void)adoptMap(*map, "a pushed update");
    return Reply::simple("OK");
}

bool ClusterNode::Impl::adoptMap(const ShardMap& map, const std::string& from)
{
    const std::lock_guard lock(mutex_);
    if (map.version() < map_.version() || map.empty()) {
        return false;
    }
    if (map.version() == map_.version()) {
        if (map.hash() != map_.hash()) {
            if (!mapConflict_) {
                ++mapConflicts_;
                miniredis::log::error(kLog, "Shard map conflict at version " + std::to_string(map.version()) +
                                                " (" + from + ")");
            }
            mapConflict_ = true;
            mapConflictDetail_ = "version " + std::to_string(map.version()) + ": hash " + map_.hash() + " here, " +
                                 map.hash() + " from " + from;
            return false;
        }
        return true;
    }
    // While receiving slots (a migration target), a newer map that gives
    // them to this node ends the reception.
    if (incoming_) {
        bool allMine = true;
        for (const auto& range : incoming_->second) {
            for (std::uint32_t slot = range.first; slot <= range.last; ++slot) {
                if (map.owner(static_cast<std::uint16_t>(slot)) != id_) {
                    allMine = false;
                }
            }
        }
        if (allMine) {
            incoming_.reset();
        }
    }
    store_->saveMap(map);
    map_ = map;
    mapConflict_ = false;
    mapConflictDetail_.clear();
    miniredis::log::info(kLog, "Using shard map version " + std::to_string(map_.version()) + " (" + map_.hash() +
                                   ") from " + from);
    return true;
}

bool ClusterNode::Impl::pullMap(const Endpoint& endpoint)
{
    try {
        auto client = acquire(endpoint);
        const Reply reply = client->call(MessageType::GetMap, {});
        release(std::move(client));
        if (reply.type != Reply::Type::BulkString) {
            return false;
        }
        std::string error;
        auto map = ShardMap::decode(reply.text, error);
        if (!map) {
            miniredis::log::warning(kLog, "Invalid shard map from " + endpoint.text() + ": " + error);
            return false;
        }
        return adoptMap(*map, endpoint.text());
    } catch (const std::exception& error) {
        miniredis::log::debug(kLog, "Shard map pull from " + endpoint.text() + " failed: " + error.what());
        return false;
    }
}

void ClusterNode::Impl::pushMapToMembers()
{
    std::string encoded;
    {
        const std::lock_guard lock(mutex_);
        encoded = map_.encode();
    }
    for (const auto& member : membership_->members()) {
        if (member.state != NodeState::Healthy && member.state != NodeState::Unhealthy) {
            continue; // it pulls the map when it is heard from again
        }
        try {
            auto client = acquire(member.info.bus);
            client->connect(member.info.id);
            (void)client->call(MessageType::PushMap, {encoded});
            release(std::move(client));
        } catch (const std::exception& error) {
            miniredis::log::warning(kLog, "Could not push the shard map to " + shortId(member.info.id) + ": " +
                                              error.what() + " (it will pull it after the next heartbeat)");
        }
    }
}

std::uint64_t ClusterNode::Impl::nextMapVersion() const
{
    std::uint64_t version = 0;
    {
        const std::lock_guard lock(mutex_);
        version = map_.version();
    }
    for (const auto& member : membership_->members()) {
        version = std::max(version, member.info.mapVersion);
    }
    return version + 1;
}

std::uint64_t ClusterNode::Impl::newestMapBase()
{
    std::uint64_t newest = 0;
    std::vector<Endpoint> ahead;
    std::uint64_t mine = 0;
    {
        const std::lock_guard lock(mutex_);
        mine = map_.version();
    }
    for (const auto& member : membership_->members()) {
        newest = std::max(newest, member.info.mapVersion);
        if (member.info.mapVersion > mine) {
            ahead.push_back(member.info.bus);
        }
    }
    for (const Endpoint& endpoint : ahead) {
        if (pullMap(endpoint)) {
            break;
        }
    }
    {
        const std::lock_guard lock(mutex_);
        mine = map_.version();
        if (mapConflict_) {
            throw ClusterError("there is an unresolved shard map conflict (" + mapConflictDetail_ + ")");
        }
    }
    if (mine < newest) {
        throw ClusterError("another member reports shard map version " + std::to_string(newest) + ", but this node "
                           "has only version " + std::to_string(mine) + " and could not fetch the newer one");
    }
    return mine;
}

// --- Administration ------------------------------------------------------------------------------

Reply ClusterNode::Impl::setupSlots()
{
    std::vector<NodeId> primaries;
    {
        const std::lock_guard lock(mutex_);
        if (!map_.empty()) {
            return errorReply("A shard map already exists (version " + std::to_string(map_.version()) +
                              "); use CLUSTER MIGRATE or CLUSTER REBALANCE to change it.");
        }
        if (role_ != Role::Primary || fenced_ || !ownsWrites()) {
            return errorReply("Run CLUSTER SETUP on an unfenced primary that holds its write lease.");
        }
        primaries.push_back(id_);
    }
    for (const auto& member : membership_->members()) {
        if (member.info.mapVersion != 0) {
            return errorReply("Node " + shortId(member.info.id) + " already has shard map version " +
                              std::to_string(member.info.mapVersion) + "; wait for it to propagate.");
        }
        if (member.state == NodeState::Unreachable || member.state == NodeState::Unhealthy) {
            return errorReply("Node " + shortId(member.info.id) + " is " +
                              std::string(nodeStateName(member.state)) +
                              "; every member must be healthy for CLUSTER SETUP.");
        }
        if (member.state == NodeState::Healthy && member.info.role == Role::Primary && !member.info.fenced) {
            primaries.push_back(member.info.id);
        }
    }
    std::sort(primaries.begin(), primaries.end());
    ShardMap map;
    const std::size_t count = primaries.size();
    std::size_t first = 0;
    for (std::size_t i = 0; i < count; ++i) {
        const std::size_t size = kSlotCount / count + (i < kSlotCount % count ? 1 : 0);
        map.assign(SlotRange{static_cast<std::uint16_t>(first), static_cast<std::uint16_t>(first + size - 1)},
                   primaries[i]);
        first += size;
    }
    map.setVersion(nextMapVersion());
    // Keys already here that now belong to another node would be unreachable.
    std::size_t stranded = 0;
    for (const auto& entry : service_.storage().snapshot().entries) {
        if (map.owner(keySlot(entry.key)) != id_) {
            ++stranded;
        }
    }
    if (stranded > 0) {
        return errorReply("This node holds " + std::to_string(stranded) +
                          " keys whose slots would belong to other nodes; set up sharding on empty nodes (or "
                          "clear them first).");
    }
    if (!adoptMap(map, "CLUSTER SETUP")) {
        return errorReply("The shard map could not be installed.");
    }
    pushMapToMembers();
    miniredis::log::info(kLog, "CLUSTER SETUP: " + std::to_string(kSlotCount) + " slots over " +
                                   std::to_string(count) + " primaries, map version " +
                                   std::to_string(map.version()));
    return Reply::simple("OK " + std::to_string(kSlotCount) + " slots assigned to " + std::to_string(count) +
                         " primaries (shard map version " + std::to_string(map.version()) + ")");
}

Reply ClusterNode::Impl::shardsText() const
{
    const std::lock_guard lock(mutex_);
    if (map_.empty()) {
        return Reply::bulk("shard_map_version:0\nslots_assigned:0\n(no shard map: every node holds its own data; "
                           "run CLUSTER SETUP to shard)");
    }
    std::ostringstream out;
    out << "shard_map_version:" << map_.version() << "\n"
        << "shard_map_hash:" << map_.hash() << "\n"
        << "slots_assigned:" << map_.assignedSlots() << "\n";
    for (const auto& [range, owner] : map_.ranges()) {
        std::string address = "-";
        std::string state = owner == id_ ? "myself" : "unknown";
        if (owner != id_) {
            if (const auto member = membership_->find(owner)) {
                address = member->info.bus.text();
                state = std::string(nodeStateName(member->state));
            }
        } else {
            address = (config_.advertise ? *config_.advertise : Endpoint{config_.bindHost, config_.port}).text();
        }
        bool migrating = false;
        for (std::uint32_t slot = range.first; slot <= range.last && !migrating; ++slot) {
            migrating = migrating_[slot];
        }
        out << range.text() << " " << owner << " " << address << " " << state << (migrating ? " migrating" : "")
            << "\n";
    }
    std::string text = out.str();
    text.pop_back();
    return Reply::bulk(std::move(text));
}

Reply ClusterNode::Impl::routingText(const std::string& key) const
{
    const std::uint16_t slot = keySlot(key);
    const std::lock_guard lock(mutex_);
    std::ostringstream out;
    out << "slot:" << slot << "\n";
    const std::string_view tag = hashTag(key);
    out << "hash_tag:" << (tag.size() == key.size() ? std::string("-") : std::string(tag)) << "\n";
    if (map_.empty()) {
        out << "owner:-\nroute:local (no shard map)";
        return Reply::bulk(out.str());
    }
    const auto owner = map_.owner(slot);
    out << "map_version:" << map_.version() << "\n"
        << "owner:" << (owner ? *owner : std::string("-")) << "\n";
    if (!owner) {
        out << "route:unavailable (unassigned slot)";
    } else if (*owner == id_) {
        out << "route:local" << (migrating_[slot] ? " (migrating: writes paused)" : "");
    } else {
        const auto member = membership_->find(*owner);
        out << "route:forward to " << (member ? member->info.bus.text() : std::string("unknown node"))
            << (migrating_[slot] ? " (migrating: writes paused)" : "");
    }
    return Reply::bulk(out.str());
}

Reply ClusterNode::Impl::migrationsText() const
{
    const std::lock_guard lock(mutex_);
    std::vector<MigrationStatus> all = pastMigrations_;
    if (migration_) {
        all.push_back(*migration_);
    }
    if (all.empty()) {
        return Reply::bulk("(no migrations)");
    }
    std::string text;
    for (const auto& m : all) {
        text += m.id + " slots=" + m.ranges + " source=" + shortId(m.source) + " target=" + shortId(m.target) +
                " phase=" + std::string(migrationPhaseName(m.phase)) + " keys=" + std::to_string(m.keysCopied) +
                "/" + std::to_string(m.keysTotal) + " bytes=" + std::to_string(m.bytesCopied) +
                (m.error.empty() ? "" : " error=\"" + m.error + "\"") + "\n";
    }
    text.pop_back();
    return Reply::bulk(std::move(text));
}

// --- Migration (source side) ------------------------------------------------------------------------

Reply ClusterNode::Impl::startMigration(const std::vector<SlotRange>& ranges, const NodeId& target)
{
    MigrationStatus status;
    {
        const std::lock_guard lock(mutex_);
        if (map_.empty()) {
            return errorReply("There is no shard map; run CLUSTER SETUP first.");
        }
        if (mapConflict_) {
            return errorReply("The shard map is in conflict; resolve that first.");
        }
        if (role_ != Role::Primary || fenced_ || !ownsWrites()) {
            return errorReply("Only an unfenced primary that holds its write lease can migrate its slots.");
        }
        if (migration_) {
            return errorReply("Migration " + migration_->id + " is still running.");
        }
        for (const auto& range : ranges) {
            for (std::uint32_t slot = range.first; slot <= range.last; ++slot) {
                if (map_.owner(static_cast<std::uint16_t>(slot)) != id_) {
                    return errorReply("Slot " + std::to_string(slot) +
                                      " is not owned by this node; run CLUSTER MIGRATE on its owner.");
                }
            }
        }
        status.id = miniredis::security::randomToken(6);
        status.ranges = slotRangesText(ranges);
        status.source = id_;
        status.target = target;
        status.phase = MigrationPhase::Preparing;
        status.startedUnixMs = wallNowMs();
    }
    if (target == id_) {
        return errorReply("The target is this node.");
    }
    const auto member = membership_->find(target);
    if (!member || member->state != NodeState::Healthy || member->info.role != Role::Primary ||
        member->info.fenced) {
        return errorReply("The target " + target + " must be a known, healthy, unfenced primary.");
    }
    {
        const std::lock_guard lock(mutex_);
        if (migration_) {
            return errorReply("Migration " + migration_->id + " is still running.");
        }
        migration_ = status;
    }
    if (migrationThread_.joinable()) {
        migrationThread_.join();
    }
    migrationThread_ = std::thread([this, status, ranges] { (void)runMigration(status, ranges); });
    return Reply::simple("OK migration " + status.id + " of slots " + status.ranges + " to " + shortId(target) +
                         " started; follow it with CLUSTER MIGRATIONS");
}

void ClusterNode::Impl::deleteSlots(const std::vector<SlotRange>& ranges)
{
    std::vector<Mutation> group;
    for (const auto& entry : service_.storage().snapshot().entries) {
        if (inRanges(keySlot(entry.key), ranges)) {
            Mutation mutation;
            mutation.kind = Mutation::Kind::Delete;
            mutation.key = entry.key;
            group.push_back(std::move(mutation));
            if (group.size() >= kMigrationBatchKeys) {
                (void)service_.storage().applyGroup(group);
                group.clear();
            }
        }
    }
    if (!group.empty()) {
        (void)service_.storage().applyGroup(group);
    }
}

std::pair<std::uint64_t, std::uint64_t> ClusterNode::Impl::slotChecksum(const std::vector<SlotRange>& ranges,
                                                                        std::int64_t cutoffMs) const
{
    // Order-independent: a sum of per-entry CRC-32s (keys and values; keys
    // that expire before the cutoff are left out on both sides). It detects
    // lost, extra and altered entries with high probability; it is not a
    // cryptographic proof.
    std::uint64_t count = 0;
    std::uint64_t sum = 0;
    const std::int64_t now = wallNowMs();
    for (const auto& entry : service_.storage().snapshot().entries) {
        if (!inRanges(keySlot(entry.key), ranges)) {
            continue;
        }
        if (entry.ttl && now + entry.ttl->count() < cutoffMs) {
            continue;
        }
        ++count;
        std::uint32_t crc = miniredis::persistence::crc32(entry.key);
        crc = miniredis::persistence::crc32(std::string_view("\0", 1), crc);
        crc = miniredis::persistence::crc32(entry.value, crc);
        sum += crc;
    }
    return {count, sum};
}

bool ClusterNode::Impl::runMigration(MigrationStatus status, std::vector<SlotRange> ranges)
{
    const auto save = [&](MigrationPhase phase, std::uint64_t newVersion = 0) {
        {
            const std::lock_guard lock(mutex_);
            status.phase = phase;
            if (migration_) {
                migration_->phase = phase;
            }
        }
        store_->saveMigration(
            MigrationRecord{status.id, status.ranges, status.target, std::string(migrationPhaseName(phase)), newVersion});
    };
    const auto setMigrating = [&](bool on) {
        // Exclusive: waits for every admitted write to finish.
        const std::unique_lock barrier(writeBarrier_);
        const std::lock_guard lock(mutex_);
        for (const auto& range : ranges) {
            for (std::uint32_t slot = range.first; slot <= range.last; ++slot) {
                migrating_[slot] = on;
            }
        }
    };
    const auto member = membership_->find(status.target);
    if (!member) {
        finishMigration(status, false);
        return false;
    }
    const Endpoint target = member->info.bus;
    BusClient client(target, credentials());
    bool committed = false;
    try {
        save(MigrationPhase::Preparing);
        setMigrating(true);
        client.connect(status.target);
        Reply reply = client.call(MessageType::MigratePrepare, {status.id, status.ranges, id_});
        if (reply.type == Reply::Type::Error) {
            throw ClusterError("the target refused: " + errorText(reply));
        }

        save(MigrationPhase::Copying);
        std::vector<miniredis::storage::SnapshotEntry> entries;
        for (auto& entry : service_.storage().snapshot().entries) {
            if (inRanges(keySlot(entry.key), ranges)) {
                entries.push_back(std::move(entry));
            }
        }
        {
            const std::lock_guard lock(mutex_);
            migration_->keysTotal = entries.size();
        }
        std::vector<Mutation> batch;
        std::size_t batchBytes = 0;
        std::uint64_t copied = 0;
        std::uint64_t bytes = 0;
        const auto flush = [&] {
            if (batch.empty()) {
                return;
            }
            std::string record;
            miniredis::persistence::appendAofRecord(record, 1, batch, wallNowMs());
            const Reply sent = client.call(MessageType::MigrateData, {status.id, record});
            if (sent.type == Reply::Type::Error) {
                throw ClusterError("the target refused data: " + errorText(sent));
            }
            copied += batch.size();
            bytes += record.size();
            batch.clear();
            batchBytes = 0;
            const std::lock_guard lock(mutex_);
            migration_->keysCopied = copied;
            migration_->bytesCopied = bytes;
        };
        for (const auto& entry : entries) {
            Mutation mutation;
            mutation.kind = Mutation::Kind::Set;
            mutation.key = entry.key;
            mutation.value = entry.value;
            mutation.version = entry.version;
            mutation.ttl = entry.ttl;
            batchBytes += entry.key.size() + entry.value.size() + 32;
            batch.push_back(std::move(mutation));
            if (batch.size() >= kMigrationBatchKeys || batchBytes >= kMigrationBatchBytes) {
                flush();
            }
            if (stopping_.load()) {
                throw ClusterError("the node is stopping");
            }
        }
        flush();
        entries.clear();

        save(MigrationPhase::Verifying);
        const std::int64_t cutoff = wallNowMs() + 5000;
        const auto [count, sum] = slotChecksum(ranges, cutoff);
        reply = client.call(MessageType::MigrateCheck, {status.id, status.ranges, std::to_string(cutoff)});
        if (reply.type != Reply::Type::Array || reply.elements.size() != 2) {
            throw ClusterError("the target could not verify the data: " +
                               (reply.type == Reply::Type::Error ? errorText(reply) : std::string("bad reply")));
        }
        const auto theirCount = parseUnsigned(reply.elements[0].text);
        const auto theirSum = parseUnsigned(reply.elements[1].text);
        if (!theirCount || !theirSum || *theirCount != count || *theirSum != sum) {
            throw ClusterError("verification failed: source has " + std::to_string(count) + " keys (checksum " +
                               std::to_string(sum) + "), target has " + reply.elements[0].text + " (checksum " +
                               reply.elements[1].text + ")");
        }

        haltForTest("verified");
        // A source that was replaced meanwhile must not hand its slots away
        // (its successor owns them now): it aborts instead.
        {
            const std::lock_guard lock(mutex_);
            if (role_ != Role::Primary || !ownsWrites()) {
                throw ClusterError("this node is no longer a primary that holds its write lease");
            }
        }
        // Commit: a new map version gives the slots to the target. It must
        // be built on the newest map in the cluster, or it would undo a
        // change made elsewhere (another migration, a promotion): a member
        // that reports a newer version is asked for it first, and the
        // migration aborts if this node still cannot catch up.
        const std::uint64_t base = newestMapBase();
        const std::uint64_t version = base + 1;
        // Recorded before the map changes, so a crash from here on resumes
        // from the map this node finds on disk (resumeMigration).
        save(MigrationPhase::Committing, version);
        haltForTest("committing");
        ShardMap updated;
        {
            const std::lock_guard lock(mutex_);
            updated = map_;
        }
        if (updated.version() != base) {
            throw ClusterError("the shard map changed while committing (version " + std::to_string(updated.version()) +
                               ", expected " + std::to_string(base) + "); retry the migration");
        }
        for (const auto& range : ranges) {
            updated.assign(range, status.target);
        }
        updated.setVersion(version);
        {
            // Install the map and lift the write pause in one step: writes
            // for these slots now go to the target. THE COMMIT POINT is the
            // adoption of this map here; if it is refused (another node
            // published this version first, or a newer map arrived), nothing
            // was handed over and the migration aborts with the data here.
            const std::unique_lock barrier(writeBarrier_);
            if (!adoptMap(updated, "migration " + status.id)) {
                throw ClusterError("another shard map change was published at version " + std::to_string(version) +
                                   " or later meanwhile; the slots stay here");
            }
            committed = true;
            const std::lock_guard lock(mutex_);
            for (const auto& range : ranges) {
                for (std::uint32_t slot = range.first; slot <= range.last; ++slot) {
                    migrating_[slot] = false;
                }
            }
        }
        haltForTest("committed");
        try {
            (void)client.call(MessageType::PushMap, {updated.encode()});
        } catch (const BusError&) {
            // It refuses forwarded commands for a newer map version until
            // it has pulled it; heartbeats carry the version.
        }
        pushMapToMembers();

        save(MigrationPhase::Cleaning, version);
        try {
            deleteSlots(ranges);
        } catch (const std::exception& error) {
            // The slots belong to the target now; the record stays, so the
            // next start finishes the clean-up.
            status.error = std::string("the slots were handed over, but deleting them here failed (") +
                           error.what() + "); the next start retries the clean-up";
            miniredis::log::error(kLog, "Migration " + status.id + ": " + status.error);
            const std::lock_guard lock(mutex_);
            migration_.reset();
            return true;
        }
        counters_.keysMigrated += copied;
        {
            const std::lock_guard lock(mutex_);
            status.keysTotal = migration_->keysTotal;
            status.keysCopied = copied;
            status.bytesCopied = bytes;
        }
        finishMigration(status, true);
        return true;
    } catch (const std::exception& error) {
        status.error = error.what();
        miniredis::log::error(kLog, "Migration " + status.id + " of slots " + status.ranges + " failed: " +
                                        status.error);
        if (!committed) {
            setMigrating(false); // writes go on here: this node still owns the slots
            try {
                save(MigrationPhase::Aborting);
            } catch (const std::exception& saveError) {
                miniredis::log::error(kLog, "Could not record the abort of migration " + status.id, saveError);
            }
            if (!deliverAbort(status) && stopping_) {
                return false; // migration.state stays: the next start retries
            }
        }
        finishMigration(status, committed);
        return committed;
    }
}

void ClusterNode::Impl::finishMigration(MigrationStatus status, bool ok)
{
    status.phase = ok ? MigrationPhase::Done : MigrationPhase::Failed;
    status.finishedUnixMs = wallNowMs();
    {
        const std::lock_guard lock(mutex_);
        if (migration_) {
            status.keysTotal = std::max(status.keysTotal, migration_->keysTotal);
            status.keysCopied = std::max(status.keysCopied, migration_->keysCopied);
            status.bytesCopied = std::max(status.bytesCopied, migration_->bytesCopied);
        }
        migration_.reset();
        pastMigrations_.push_back(status);
        if (pastMigrations_.size() > kMaxPastMigrations) {
            pastMigrations_.erase(pastMigrations_.begin());
        }
    }
    try {
        store_->removeMigration();
    } catch (const std::exception& error) {
        miniredis::log::error(kLog, "Could not remove the migration record", error);
    }
    if (ok) {
        ++counters_.migrationsDone;
        miniredis::log::info(kLog, "Migration " + status.id + " of slots " + status.ranges + " to " +
                                       shortId(status.target) + " done (" + std::to_string(status.keysCopied) +
                                       " keys)");
    } else {
        ++counters_.migrationsFailed;
    }
}

bool ClusterNode::Impl::deliverAbort(MigrationStatus& status)
{
    // Until the target hears of the abort it may hold a partial copy of
    // keys in slots it does not own (invisible to clients, but counted by
    // DBSIZE). A new migration is refused meanwhile, so no later transfer
    // of the same slots can overtake this message.
    {
        const std::lock_guard lock(mutex_);
        status.phase = MigrationPhase::Aborting;
        if (migration_) {
            migration_->phase = MigrationPhase::Aborting;
        }
    }
    auto backoff = std::chrono::milliseconds{500};
    bool waitingLogged = false;
    for (int attempt = 1;; ++attempt) {
        const auto member = membership_->find(status.target);
        if (!member && banned(status.target)) {
            status.error += "; the target was forgotten before it acknowledged the abort, so it may keep "
                            "unreachable copies of the moved keys";
            miniredis::log::warning(kLog, "Migration " + status.id + ": " + status.error);
            return false;
        }
        if (!member) {
            // Not heard from yet (this node just started) or gone for now.
            if (!waitingLogged) {
                waitingLogged = true;
                miniredis::log::info(kLog, "Migration " + status.id + ": waiting for the target " +
                                               shortId(status.target) + " to discard its copy");
            }
            if (!sleepFor(backoff)) {
                return false;
            }
            backoff = std::min(backoff * 2, std::chrono::milliseconds{10'000});
            continue;
        }
        try {
            BusClient abort(member->info.bus, credentials());
            abort.connect(status.target);
            const Reply reply = abort.call(MessageType::MigrateAbort, {status.id, status.ranges});
            if (reply.type == Reply::Type::Error) {
                miniredis::log::error(kLog, "Migration " + status.id + ": the target refused the abort: " +
                                                errorText(reply));
                return false;
            }
            if (attempt > 1) {
                miniredis::log::info(kLog, "Migration " + status.id + ": the target discarded its copy");
            }
            return true;
        } catch (const std::exception& error) {
            if (attempt == 1) {
                miniredis::log::warning(kLog, "Migration " + status.id + ": cannot tell the target to discard its "
                                                  "copy yet (" + error.what() + "); retrying");
            }
        }
        if (!sleepFor(backoff)) {
            return false;
        }
        backoff = std::min(backoff * 2, std::chrono::milliseconds{10'000});
    }
}

void ClusterNode::Impl::resumeMigration()
{
    std::optional<MigrationRecord> record;
    try {
        record = store_->loadMigration();
    } catch (const std::exception& error) {
        miniredis::log::error(kLog, "Unreadable migration record; inspect " + store_->directory().string(), error);
        return;
    }
    if (!record) {
        return;
    }
    const auto ranges = parseSlotRanges(record->ranges);
    if (!ranges) {
        miniredis::log::error(kLog, "Invalid migration record; inspect " + store_->directory().string());
        return;
    }
    MigrationStatus status;
    status.id = record->id;
    status.ranges = record->ranges;
    status.source = id_;
    status.target = record->target;
    status.startedUnixMs = wallNowMs();
    if (record->newMapVersion == 0) {
        // Interrupted before the ownership changed: this node still owns
        // the slots and their data. The copy on the target is discarded.
        status.error = "interrupted by a restart before the ownership change; aborted (the data stays here)";
        miniredis::log::warning(kLog, "Migration " + status.id + ": " + status.error);
        {
            const std::lock_guard lock(mutex_);
            migration_ = status;
        }
        status.phase = MigrationPhase::Aborting;
        migrationThread_ = std::thread([this, status]() mutable {
            if (!deliverAbort(status) && stopping_) {
                return; // migration.state stays: the next start retries
            }
            finishMigration(status, false);
        });
        return;
    }
    // Interrupted at or after the commit. The map on disk tells which: the
    // commit installs (and saves) the new map before anything else sees
    // it, so if this node's map still gives it any of the slots, the
    // commit never happened and the migration is aborted (the data stays
    // here); otherwise the slots were handed over and the clean-up resumes.
    bool handedOver = true;
    {
        const std::lock_guard lock(mutex_);
        for (const auto& range : *ranges) {
            for (std::uint32_t slot = range.first; slot <= range.last; ++slot) {
                if (map_.owner(static_cast<std::uint16_t>(slot)) == id_) {
                    handedOver = false;
                }
            }
        }
    }
    if (!handedOver) {
        status.error = "interrupted by a restart before the new shard map was installed; aborted (the data stays "
                       "here)";
        miniredis::log::warning(kLog, "Migration " + status.id + ": " + status.error);
        {
            const std::lock_guard lock(mutex_);
            migration_ = status;
        }
        status.phase = MigrationPhase::Aborting;
        migrationThread_ = std::thread([this, status]() mutable {
            if (!deliverAbort(status) && stopping_) {
                return; // migration.state stays: the next start retries
            }
            finishMigration(status, false);
        });
        return;
    }
    {
        const std::lock_guard lock(mutex_);
        status.phase = MigrationPhase::Cleaning;
        migration_ = status;
    }
    miniredis::log::info(kLog, "Migration " + status.id + ": resuming the clean-up after a restart");
    migrationThread_ = std::thread([this, status, ranges = *ranges]() mutable {
        try {
            deleteSlots(ranges);
        } catch (const std::exception& error) {
            miniredis::log::error(kLog, "Migration " + status.id + ": the clean-up failed again; the next start "
                                        "retries it", error);
            const std::lock_guard lock(mutex_);
            migration_.reset();
            return;
        }
        pushMapToMembers(); // the map this node had saved may not have reached everyone
        finishMigration(status, true);
    });
}

Reply ClusterNode::Impl::rebalance()
{
    std::vector<NodeId> primaries;
    std::map<NodeId, std::vector<std::uint16_t>> owned;
    {
        const std::lock_guard lock(mutex_);
        if (map_.empty()) {
            return errorReply("There is no shard map; run CLUSTER SETUP first.");
        }
        if (migration_) {
            return errorReply("Migration " + migration_->id + " is still running.");
        }
        if (role_ != Role::Primary || fenced_ || !ownsWrites()) {
            return errorReply("Run CLUSTER REBALANCE on an unfenced primary that holds its write lease.");
        }
        for (std::uint32_t slot = 0; slot < kSlotCount; ++slot) {
            if (const auto owner = map_.owner(static_cast<std::uint16_t>(slot))) {
                owned[*owner].push_back(static_cast<std::uint16_t>(slot));
            }
        }
        primaries.push_back(id_);
    }
    for (const auto& member : membership_->members()) {
        if (member.state == NodeState::Healthy && member.info.role == Role::Primary && !member.info.fenced) {
            primaries.push_back(member.info.id);
        }
    }
    // Only this node's slots can be moved from here: hand its surplus to
    // the primaries below their share. (Run it on each over-full primary.)
    const std::size_t share = kSlotCount / primaries.size();
    std::vector<std::uint16_t> mine = owned[id_];
    if (mine.size() <= share) {
        return Reply::simple("OK nothing to move from this node (" + std::to_string(mine.size()) +
                             " slots, fair share " + std::to_string(share) + ")");
    }
    std::vector<std::pair<NodeId, std::vector<SlotRange>>> moves;
    std::size_t surplus = mine.size() - share;
    for (const NodeId& node : primaries) {
        if (node == id_ || surplus == 0) {
            continue;
        }
        const std::size_t have = owned[node].size();
        if (have >= share) {
            continue;
        }
        const std::size_t give = std::min(surplus, share - have);
        std::vector<SlotRange> ranges;
        for (std::size_t i = 0; i < give; ++i) {
            const std::uint16_t slot = mine.back();
            mine.pop_back();
            if (!ranges.empty() && ranges.back().first == slot + 1) {
                ranges.back().first = slot;
            } else {
                ranges.push_back(SlotRange{slot, slot});
            }
        }
        std::reverse(ranges.begin(), ranges.end());
        moves.emplace_back(node, std::move(ranges));
        surplus -= give;
    }
    if (moves.empty()) {
        return Reply::simple("OK the other primaries already have their share");
    }
    MigrationStatus first;
    {
        const std::lock_guard lock(mutex_);
        if (migration_) {
            return errorReply("Migration " + migration_->id + " is still running.");
        }
        first.id = miniredis::security::randomToken(6);
        first.ranges = slotRangesText(moves.front().second);
        first.source = id_;
        first.target = moves.front().first;
        first.startedUnixMs = wallNowMs();
        migration_ = first;
    }
    if (migrationThread_.joinable()) {
        migrationThread_.join();
    }
    const std::size_t planned = moves.size();
    migrationThread_ = std::thread([this, moves = std::move(moves), first]() mutable {
        bool firstMove = true;
        for (auto& [target, ranges] : moves) {
            if (stopping_.load()) {
                break;
            }
            MigrationStatus status = first;
            if (!firstMove) {
                status.id = miniredis::security::randomToken(6);
                status.ranges = slotRangesText(ranges);
                status.target = target;
                status.startedUnixMs = wallNowMs();
                const std::lock_guard lock(mutex_);
                migration_ = status;
            }
            firstMove = false;
            if (!runMigration(status, ranges)) {
                miniredis::log::warning(kLog, "Rebalance stopped after a failed migration");
                break;
            }
        }
    });
    return Reply::simple("OK rebalancing: " + std::to_string(planned) +
                         " migrations planned; follow them with CLUSTER MIGRATIONS");
}

// --- Migration (target side) --------------------------------------------------------------------------

Reply ClusterNode::Impl::onMigratePrepare(const Message& message)
{
    const auto ranges = parseSlotRanges(message.fields[1]);
    const NodeId& source = message.fields[2];
    if (!ranges || !isValidNodeId(source)) {
        return errorReply("PROTOCOL malformed MIGRATEPREPARE");
    }
    {
        const std::lock_guard lock(mutex_);
        if (role_ != Role::Primary || fenced_ || !ownsWrites()) {
            return errorReply("The target must be an unfenced primary that holds its write lease.");
        }
        if (incoming_ && incoming_->first != message.fields[0]) {
            // A source runs one migration at a time: a new one from the same
            // source means it gave the old one up (its abort may not have
            // arrived). The leftovers are deleted below either way.
            if (incomingSource_ != source) {
                return errorReply("Another migration (" + incoming_->first + ") is being received.");
            }
            miniredis::log::info(kLog, "Migration " + incoming_->first + " was replaced by " + message.fields[0] +
                                           " from the same source");
        }
        for (const auto& range : *ranges) {
            for (std::uint32_t slot = range.first; slot <= range.last; ++slot) {
                if (map_.owner(static_cast<std::uint16_t>(slot)) != source) {
                    return errorReply("Slot " + std::to_string(slot) + " is not owned by the source in shard map "
                                      "version " + std::to_string(map_.version()) + " here.");
                }
            }
        }
        incoming_ = std::make_pair(message.fields[0], *ranges);
        incomingSource_ = source;
    }
    // Leftovers of an earlier, failed attempt (slots this node does not own).
    deleteSlots(*ranges);
    return Reply::simple("OK");
}

Reply ClusterNode::Impl::onMigrateData(const Message& message)
{
    std::vector<SlotRange> ranges;
    {
        const std::lock_guard lock(mutex_);
        if (!incoming_ || incoming_->first != message.fields[0]) {
            return errorReply("Unknown migration " + message.fields[0] + ".");
        }
        // Imported keys are writes: a target that stepped down or lost its
        // write lease since MIGRATEPREPARE no longer owns its data.
        if (role_ != Role::Primary || fenced_ || !ownsWrites()) {
            return errorReply("The target is no longer an unfenced primary that holds its write lease.");
        }
        ranges = incoming_->second;
    }
    const std::int64_t now = wallNowMs();
    for (std::size_t i = 1; i < message.fields.size(); ++i) {
        const auto record = miniredis::persistence::decodeAofRecord(message.fields[i]);
        if (!record) {
            return errorReply("PROTOCOL a migration record failed its checksum");
        }
        auto group = toMutations(*record, now);
        for (const auto& mutation : group) {
            if (mutation.kind != Mutation::Kind::Set || !inRanges(keySlot(mutation.key), ranges)) {
                return errorReply("PROTOCOL migration data outside the migrating slots");
            }
        }
        try {
            // Imported keys become this node's: the same commit-point check
            // as a client write.
            (void)service_.storage().applyGroup(group, miniredis::storage::StorageEngine::Ownership::Required);
        } catch (const miniredis::storage::WriteRefusedError& error) {
            return errorReply(error.what());
        }
    }
    return Reply::simple("OK");
}

Reply ClusterNode::Impl::onMigrateCheck(const Message& message)
{
    const auto ranges = parseSlotRanges(message.fields[1]);
    const auto cutoff = parseUnsigned(message.fields[2]);
    if (!ranges || !cutoff) {
        return errorReply("PROTOCOL malformed MIGRATECHECK");
    }
    {
        const std::lock_guard lock(mutex_);
        if (!incoming_ || incoming_->first != message.fields[0]) {
            return errorReply("Unknown migration " + message.fields[0] + ".");
        }
        // The source commits on this answer and then deletes its copy: only
        // the owner of this group may vouch for the keys.
        if (role_ != Role::Primary || fenced_ || !ownsWrites()) {
            return errorReply("The target is no longer an unfenced primary that holds its write lease.");
        }
    }
    // The source deletes its copy once this node confirms it, so confirm
    // only what survives a restart here: everything imported is synced to
    // this node's append-only file first (with persistence enabled), and,
    // with min_replicas, acknowledged by that many replicas.
    if (const auto problem = service_.syncPersistence()) {
        return errorReply("The target could not make the imported keys durable: " + *problem + ".");
    }
    if (config_.minReplicas > 0) {
        std::uint64_t offset = 0;
        {
            const std::lock_guard lock(mutex_);
            offset = log_.position().offset;
        }
        if (const unsigned got = awaitReplicaAcks(offset); got < config_.minReplicas) {
            return errorReply("NOREPLICAS only " + std::to_string(got) + " of the " +
                              std::to_string(config_.minReplicas) +
                              " required replicas of the target acknowledged the imported keys.");
        }
    }
    const auto [count, sum] = slotChecksum(*ranges, static_cast<std::int64_t>(*cutoff));
    return Reply::array({Reply::bulk(std::to_string(count)), Reply::bulk(std::to_string(sum))});
}

Reply ClusterNode::Impl::onMigrateAbort(const Message& message)
{
    const auto ranges = parseSlotRanges(message.fields[1]);
    if (!ranges) {
        return errorReply("PROTOCOL malformed MIGRATEABORT");
    }
    std::vector<SlotRange> discard;
    {
        const std::lock_guard lock(mutex_);
        if (incoming_ && incoming_->first == message.fields[0]) {
            incoming_.reset();
        }
        // Never delete data this node owns.
        for (const auto& range : *ranges) {
            for (std::uint32_t slot = range.first; slot <= range.last; ++slot) {
                if (map_.owner(static_cast<std::uint16_t>(slot)) == id_) {
                    continue;
                }
                const auto s = static_cast<std::uint16_t>(slot);
                if (!discard.empty() && std::uint32_t{discard.back().last} + 1 == slot) {
                    discard.back().last = s;
                } else {
                    discard.push_back(SlotRange{s, s});
                }
            }
        }
    }
    if (!discard.empty()) {
        deleteSlots(discard);
    }
    return Reply::simple("OK");
}

} // namespace miniredis::cluster
