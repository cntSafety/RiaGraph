#pragma once

#include <mutex>
#include <shared_mutex>
#include <vector>

#include "shadow_file.h"
#include "storage/index/index.h"
#include "storage/stats/planner_stats.h"
#include "storage/wal/wal.h"

namespace riag {
namespace main {
class Database;
} // namespace main

namespace common {
class VirtualFileSystem;
} // namespace common

namespace catalog {
class CatalogEntry;
class Catalog;
class TableCatalogEntry;
class NodeTableCatalogEntry;
class RelGroupCatalogEntry;
struct RelTableCatalogInfo;
} // namespace catalog

namespace storage {
class Table;
class NodeTable;
class RelTable;
class DiskArrayCollection;
struct DatabaseHeader;

class RIAG_API StorageManager {
public:
    StorageManager(const std::string& databasePath, bool readOnly, bool enableChecksums,
        MemoryManager& memoryManager, bool enableCompression, bool enableDefaultHashIndex,
        common::VirtualFileSystem* vfs);
    ~StorageManager();

    Table* getTable(common::table_id_t tableID);
    bool containsTable(common::table_id_t tableID) const;

    static void recover(main::ClientContext& clientContext, bool throwOnWalReplayFailure,
        bool enableChecksums);

    void createTable(catalog::TableCatalogEntry* entry, main::ClientContext* context = nullptr);
    void addRelTable(catalog::RelGroupCatalogEntry* entry, const catalog::RelTableCatalogInfo& info,
        main::ClientContext* context = nullptr);

    bool checkpoint(main::ClientContext* context, const catalog::Catalog& catalog,
        PageAllocator& pageAllocator);
    bool checkpoint(main::ClientContext* context, const catalog::Catalog& catalog,
        const transaction::Transaction& snapshotTxn, PageAllocator& pageAllocator,
        const std::unordered_map<common::table_id_t, uint64_t>& epochWatermarks,
        common::transaction_t retentionHorizon = common::INVALID_TRANSACTION,
        const std::vector<common::transaction_t>& openStartTSs = {});
    // Release the storage of tables the catalog no longer contains. The caller guarantees that
    // no open transaction can still see them: a checkpoint without overlapping readers, or an
    // in-memory database with no open transaction (which never checkpoints).
    void reclaimDroppedTables(const catalog::Catalog& catalog);

    // Capture the current changeEpoch for every table. Must be called under the
    // write gate so that no active writers can bump epochs concurrently.
    std::unordered_map<common::table_id_t, uint64_t> captureChangeEpochs() const;
    void finalizeCheckpoint(main::ClientContext& context);
    void rollbackCheckpoint(const catalog::Catalog& catalog, main::ClientContext* context);
    // The tables a failed checkpoint got to count as checkpointed (their epochs), so the next
    // checkpoint skips them and reports no storage change for them, while the metadata in this
    // manager's image still describes their storage before the failed one. The rollback sets
    // this, so that the next checkpoint rewrites the metadata; a checkpoint that commits clears it.
    void setUncommittedCheckpointStorage(bool value) { uncommittedCheckpointStorage = value; }
    bool hasUncommittedCheckpointStorage() const { return uncommittedCheckpointStorage; }

    WAL& getWAL() const;
    ShadowFile& getShadowFile() const;
    FileHandle* getDataFH() const { return dataFH; }
    std::string getDatabasePath() const { return databasePath; }
    // Phase-B per-partition files: retarget this manager (and its shadow file) after the
    // owning partition child is renamed. Caller must have closed the file handle.
    void setDatabasePath(const std::string& newPath);
    bool isReadOnly() const { return readOnly; }
    bool compressionEnabled() const { return enableCompression; }
    bool isInMemory() const { return inMemory; }
    bool defaultHashIndexEnabled() const { return enableDefaultHashIndex; }
    void setDefaultHashIndexEnabled(bool enabled) { enableDefaultHashIndex = enabled; }

    std::optional<PlannerTableStats> getCachedPlannerTableStats(common::table_id_t tableID) const;
    void setCachedPlannerTableStats(PlannerTableStats stats);
    void clearCachedPlannerTableStats(std::optional<common::table_id_t> tableID = {});

    common::VirtualFileSystem* getVFS() const { return vfs_; }

    void registerIndexType(IndexType indexType) {
        registeredIndexTypes.push_back(std::move(indexType));
    }
    std::optional<std::reference_wrapper<const IndexType>> getIndexType(
        const std::string& typeName) const;

    void serialize(const catalog::Catalog& catalog, main::ClientContext* context,
        common::Serializer& ser);
    void serialize(const catalog::Catalog& catalog, const transaction::Transaction& snapshotTxn,
        main::ClientContext* context, common::Serializer& ser);
    // We need to pass in the catalog and storageManager explicitly as they can be from
    // attachedDatabase.
    void deserialize(main::ClientContext* context, const catalog::Catalog* catalog,
        common::Deserializer& deSer);

    void initDataFileHandle(common::VirtualFileSystem* vfs, main::ClientContext* context);

    void closeFileHandle();

    // If the database header hasn't been created yet, calling these methods will create + return
    // the header
    common::uuid getOrInitDatabaseID(const main::ClientContext& clientContext);
    const storage::DatabaseHeader* getOrInitDatabaseHeader(
        const main::ClientContext& clientContext);

    void setDatabaseHeader(std::unique_ptr<storage::DatabaseHeader> header);
    void ensureNamespaceStorageVersion(main::ClientContext& context);

    static StorageManager* Get(const main::ClientContext& context);

private:
    void createNodeTable(catalog::NodeTableCatalogEntry* entry,
        main::ClientContext* context = nullptr);

    void createRelTableGroup(catalog::RelGroupCatalogEntry* entry,
        main::ClientContext* context = nullptr);

    // Reclaim on-disk pages of indexes dropped via DROP INDEX since the last checkpoint.
    void reclaimDroppedIndexes();
    // For a checkpoint that must keep dropped tables for an open reader: hand their pages to
    // the page manager as free in the checkpoint image only (see
    // FreeSpaceManager::setDeferredFreePages).
    void deferDroppedTablePages(const catalog::Catalog& catalog);

private:
    mutable std::shared_mutex mtx;
    std::string databasePath;
    std::unique_ptr<storage::DatabaseHeader> databaseHeader;
    std::mutex namespaceFormatMutex;
    bool readOnly;
    FileHandle* dataFH;
    std::unordered_map<common::table_id_t, std::unique_ptr<Table>> tables;
    MemoryManager& memoryManager;
    std::unique_ptr<WAL> wal;
    std::unique_ptr<ShadowFile> shadowFile;
    bool enableCompression;
    bool enableDefaultHashIndex;
    bool inMemory;
    // Only the checkpointing thread reads or writes it, under the checkpoint's write gate.
    bool uncommittedCheckpointStorage = false;
    std::vector<IndexType> registeredIndexTypes;
    mutable std::shared_mutex plannerStatsMtx;
    std::unordered_map<common::table_id_t, PlannerTableStats> plannerStatsCache;
    std::unordered_map<common::table_id_t, std::string> tableNameCache;
    common::VirtualFileSystem* vfs_; // non-owning, owned by Database
};

} // namespace storage
} // namespace riag
