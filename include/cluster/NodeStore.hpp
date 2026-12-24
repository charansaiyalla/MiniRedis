#pragma once

// What a cluster node keeps on disk, in its cluster directory
// (cluster.data_dir, by default <data_dir>/cluster):
//
//   LOCK          held while the node runs (a second process is refused)
//   node.state    identity, cluster name, configuration epoch, role, the
//                 primary it follows, and - after a clean shutdown only -
//                 its replication position
//   shards.map    the latest shard map it adopted (ShardMap::encode)
//   migration.state  an unfinished slot migration (MigrationRecord)
//   sync/         snapshots being sent to replicas (temporary)
//
// Every file is replaced atomically (written to a temporary file, synced,
// renamed over the old one), so a crash leaves either the old or the new
// version, never a mix.

#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

#include "cluster/ClusterTypes.hpp"
#include "cluster/ShardMap.hpp"
#include "persistence/FileIo.hpp"

namespace miniredis::cluster {

class ClusterError : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

// A member this node has heard from: its identity and last bus address.
struct KnownPeer {
    NodeId id;
    Endpoint bus;
};

struct PersistedNodeState {
    NodeId id;
    std::string clusterName;
    std::uint64_t epoch = 0;
    Role role = Role::Primary;
    std::optional<Endpoint> replicaOf; // a replica's primary (bus address)
    NodeId primaryId;                  // its id, once known
    // The replication history and position the node's data corresponds to.
    // Written at a clean shutdown (after the final persistence snapshot)
    // and cleared at start-up, so after a crash they are absent and the
    // node does not pretend to know a position it may not have reached.
    std::string replId;
    std::uint64_t replOffset = 0;
    bool cleanShutdown = false;
    NodeId group;                 // replication group: id of its first primary
    // Fingerprint (voterSetHash) of the voter list this node last ran with
    // as a voter, or empty. With the same list, a missing votes.state means
    // the node forgot promises it gave, and it refuses to start.
    std::string votedWith;
    // Members seen (one entry per node, its latest address): the seeds for
    // reconnecting, and the size of the cluster for fencing after a restart.
    std::vector<KnownPeer> knownPeers;
};

// A slot migration that has not finished, kept by the source node.
struct MigrationRecord {
    std::string id;
    std::string ranges;       // slotRangesText
    NodeId target;
    std::string phase;        // MigrationPhase name
    std::uint64_t newMapVersion = 0; // set once ownership was transferred
};

class NodeStore {
public:
    // Creates the directory if needed and locks it. Throws IoError.
    explicit NodeStore(std::filesystem::path directory);

    [[nodiscard]] const std::filesystem::path& directory() const noexcept { return directory_; }

    // Throws ClusterError for a damaged file (with the line), IoError if it
    // cannot be read.
    [[nodiscard]] std::optional<PersistedNodeState> loadState() const;
    void saveState(const PersistedNodeState& state) const;

    [[nodiscard]] std::optional<ShardMap> loadMap() const;
    void saveMap(const ShardMap& map) const;

    [[nodiscard]] std::optional<MigrationRecord> loadMigration() const;
    void saveMigration(const MigrationRecord& record) const;
    void removeMigration() const;

    // A file in the directory, replaced atomically.
    void writeFile(const std::string& name, const std::string& content) const;
    [[nodiscard]] std::optional<std::string> readFile(const std::string& name) const;

private:
    std::filesystem::path directory_;
    std::unique_ptr<miniredis::persistence::DirectoryLock> lock_;
};

} // namespace miniredis::cluster
