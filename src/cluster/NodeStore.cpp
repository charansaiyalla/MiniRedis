#include "cluster/NodeStore.hpp"

#include <map>
#include <system_error>
#include <utility>

namespace miniredis::cluster {

namespace fs = std::filesystem;
using miniredis::persistence::File;

namespace {

// "key value" lines after a header line; returns the pairs or throws.
std::map<std::string, std::string> parseKeyValues(const std::string& text, std::string_view header,
                                                  const std::string& name)
{
    std::map<std::string, std::string> values;
    std::size_t lineNumber = 0;
    std::size_t pos = 0;
    while (pos < text.size()) {
        const std::size_t newline = text.find('\n', pos);
        std::string line = text.substr(pos, newline == std::string::npos ? std::string::npos : newline - pos);
        pos = newline == std::string::npos ? text.size() : newline + 1;
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        ++lineNumber;
        if (lineNumber == 1) {
            if (line != header) {
                throw ClusterError(name + ": not a MiniRedis cluster file (expected '" + std::string(header) + "')");
            }
            continue;
        }
        if (line.empty()) {
            continue;
        }
        const std::size_t space = line.find(' ');
        if (space == std::string::npos || space == 0) {
            throw ClusterError(name + ":" + std::to_string(lineNumber) + ": expected 'key value'");
        }
        values[line.substr(0, space)] = line.substr(space + 1);
    }
    if (lineNumber == 0) {
        throw ClusterError(name + ": empty file");
    }
    return values;
}

const std::string& required(const std::map<std::string, std::string>& values, const std::string& key,
                            const std::string& name)
{
    const auto it = values.find(key);
    if (it == values.end()) {
        throw ClusterError(name + ": missing '" + key + "'");
    }
    return it->second;
}

std::uint64_t number(const std::map<std::string, std::string>& values, const std::string& key, const std::string& name)
{
    const auto value = parseUnsigned(required(values, key, name));
    if (!value) {
        throw ClusterError(name + ": '" + key + "' is not a number");
    }
    return *value;
}

} // namespace

NodeStore::NodeStore(fs::path directory) : directory_(std::move(directory))
{
    std::error_code error;
    fs::create_directories(directory_, error);
    if (error) {
        throw miniredis::persistence::IoError("cannot create cluster directory " + directory_.string() + ": " +
                                              error.message());
    }
    lock_ = std::make_unique<miniredis::persistence::DirectoryLock>(directory_);
}

void NodeStore::writeFile(const std::string& name, const std::string& content) const
{
    const fs::path target = directory_ / name;
    const fs::path temporary = directory_ / (name + ".tmp");
    {
        File file(temporary, File::Mode::Truncate);
        file.write(content);
        file.sync();
    }
    miniredis::persistence::replaceFile(temporary, target);
    miniredis::persistence::syncDirectory(directory_);
}

std::optional<std::string> NodeStore::readFile(const std::string& name) const
{
    const fs::path path = directory_ / name;
    std::error_code error;
    if (!fs::exists(path, error)) {
        return std::nullopt;
    }
    File file(path, File::Mode::Read);
    return file.readAll();
}

std::optional<PersistedNodeState> NodeStore::loadState() const
{
    const auto text = readFile("node.state");
    if (!text) {
        return std::nullopt;
    }
    const std::string name = (directory_ / "node.state").string();
    const auto values = parseKeyValues(*text, "MRNODE 1", name);
    PersistedNodeState state;
    state.id = required(values, "node_id", name);
    if (!isValidNodeId(state.id)) {
        throw ClusterError(name + ": invalid node_id");
    }
    state.clusterName = required(values, "cluster", name);
    state.epoch = number(values, "epoch", name);
    const auto role = parseRole(required(values, "role", name));
    if (!role) {
        throw ClusterError(name + ": invalid role");
    }
    state.role = *role;
    if (const std::string replicaOf = required(values, "replica_of", name); replicaOf != "-") {
        state.replicaOf = parseEndpoint(replicaOf);
        if (!state.replicaOf) {
            throw ClusterError(name + ": invalid replica_of");
        }
    }
    if (const std::string primary = required(values, "primary_id", name); primary != "-") {
        if (!isValidNodeId(primary)) {
            throw ClusterError(name + ": invalid primary_id");
        }
        state.primaryId = primary;
    }
    if (const std::string replId = required(values, "repl_id", name); replId != "-") {
        if (!isValidNodeId(replId)) {
            throw ClusterError(name + ": invalid repl_id");
        }
        state.replId = replId;
    }
    state.replOffset = number(values, "repl_offset", name);
    state.cleanShutdown = number(values, "clean_shutdown", name) == 1;
    if (const auto it = values.find("group"); it != values.end() && it->second != "-") {
        if (!isValidNodeId(it->second)) {
            throw ClusterError(name + ": invalid group");
        }
        state.group = it->second;
    }
    if (const auto it = values.find("voted_with"); it != values.end() && it->second != "-") {
        if (it->second.size() != 16 ||
            it->second.find_first_not_of("0123456789abcdef") != std::string::npos) {
            throw ClusterError(name + ": invalid voted_with");
        }
        state.votedWith = it->second;
    }
    if (const auto it = values.find("peers"); it != values.end() && it->second != "-") {
        std::string_view rest = it->second;
        while (!rest.empty()) {
            const std::size_t comma = rest.find(',');
            const std::string_view item = rest.substr(0, comma);
            const std::size_t at = item.find('@');
            std::optional<Endpoint> endpoint;
            if (at != std::string_view::npos) {
                endpoint = parseEndpoint(item.substr(at + 1));
            }
            NodeId peerId(item.substr(0, at == std::string_view::npos ? 0 : at));
            if (!endpoint || !isValidNodeId(peerId)) {
                throw ClusterError(name + ": invalid peers");
            }
            state.knownPeers.push_back(KnownPeer{std::move(peerId), std::move(*endpoint)});
            rest = comma == std::string_view::npos ? std::string_view{} : rest.substr(comma + 1);
        }
    }
    return state;
}

void NodeStore::saveState(const PersistedNodeState& state) const
{
    std::string text = "MRNODE 1\n";
    text += "node_id " + state.id + '\n';
    text += "cluster " + state.clusterName + '\n';
    text += "epoch " + std::to_string(state.epoch) + '\n';
    text += "role " + std::string(roleName(state.role)) + '\n';
    text += "replica_of " + (state.replicaOf ? state.replicaOf->text() : std::string("-")) + '\n';
    text += "primary_id " + (state.primaryId.empty() ? std::string("-") : state.primaryId) + '\n';
    text += "repl_id " + (state.replId.empty() ? std::string("-") : state.replId) + '\n';
    text += "repl_offset " + std::to_string(state.replOffset) + '\n';
    text += std::string("clean_shutdown ") + (state.cleanShutdown ? "1" : "0") + '\n';
    text += "group " + (state.group.empty() ? std::string("-") : state.group) + '\n';
    text += "voted_with " + (state.votedWith.empty() ? std::string("-") : state.votedWith) + '\n';
    std::string peers;
    for (const KnownPeer& peer : state.knownPeers) {
        peers += (peers.empty() ? "" : ",") + peer.id + "@" + peer.bus.text();
    }
    text += "peers " + (peers.empty() ? std::string("-") : peers) + '\n';
    writeFile("node.state", text);
}

std::optional<ShardMap> NodeStore::loadMap() const
{
    const auto text = readFile("shards.map");
    if (!text) {
        return std::nullopt;
    }
    std::string error;
    auto map = ShardMap::decode(*text, error);
    if (!map) {
        throw ClusterError((directory_ / "shards.map").string() + ": " + error);
    }
    return map;
}

void NodeStore::saveMap(const ShardMap& map) const
{
    writeFile("shards.map", map.encode());
}

std::optional<MigrationRecord> NodeStore::loadMigration() const
{
    const auto text = readFile("migration.state");
    if (!text) {
        return std::nullopt;
    }
    const std::string name = (directory_ / "migration.state").string();
    const auto values = parseKeyValues(*text, "MRMIGRATION 1", name);
    MigrationRecord record;
    record.id = required(values, "id", name);
    record.ranges = required(values, "ranges", name);
    record.target = required(values, "target", name);
    record.phase = required(values, "phase", name);
    record.newMapVersion = number(values, "new_map_version", name);
    if (!parseSlotRanges(record.ranges) || !isValidNodeId(record.target)) {
        throw ClusterError(name + ": invalid ranges or target");
    }
    return record;
}

void NodeStore::saveMigration(const MigrationRecord& record) const
{
    std::string text = "MRMIGRATION 1\n";
    text += "id " + record.id + '\n';
    text += "ranges " + record.ranges + '\n';
    text += "target " + record.target + '\n';
    text += "phase " + record.phase + '\n';
    text += "new_map_version " + std::to_string(record.newMapVersion) + '\n';
    writeFile("migration.state", text);
}

void NodeStore::removeMigration() const
{
    std::error_code error;
    fs::remove(directory_ / "migration.state", error);
    miniredis::persistence::syncDirectory(directory_);
}

} // namespace miniredis::cluster
