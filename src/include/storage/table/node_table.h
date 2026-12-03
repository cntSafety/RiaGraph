#pragma once

#include <memory>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <unordered_map>
#include <vector>

#include "common/namespace_set.h"
#include "common/types/types.h"
#include "storage/index/art_index.h"
#include "storage/index/hash_index.h"
#include "storage/predicate/column_predicate.h"
#include "storage/table/node_group_collection.h"
#include "storage/table/table.h"

namespace riag {
namespace evaluator {
class ExpressionEvaluator;
} // namespace evaluator

namespace catalog {
class NodeTableCatalogEntry;
} // namespace catalog

namespace transaction {
class Transaction;
} // namespace transaction

namespace storage {

struct RIAG_API NodeTableScanState : TableScanState {
    NodeTableScanState(common::ValueVector* nodeIDVector,
        std::vector<common::ValueVector*> outputVectors,
        std::shared_ptr<common::DataChunkState> outChunkState)
        : TableScanState{nodeIDVector, std::move(outputVectors), std::move(outChunkState)} {
        nodeGroupScanState = std::make_unique<NodeGroupScanState>(this->columnIDs.size());
    }

    void setToTable(const transaction::Transaction* transaction, Table* table_,
        std::vector<common::column_id_t> columnIDs_,
        std::vector<ColumnPredicateSet> columnPredicateSets_ = {},
        common::RelDataDirection direction = common::RelDataDirection::INVALID) override;

    bool scanNext(transaction::Transaction* transaction) override;

    NodeGroupScanResult scanNext(transaction::Transaction* transaction,
        common::offset_t startOffset, common::offset_t numNodes);
};

// There is a vtable bug related to the Apple clang v15.0.0+. Adding the `FINAL` specifier to
// derived class causes casting failures in Apple platform.
struct RIAG_API NodeTableInsertState : TableInsertState {
    common::namespace_id_t namespaceID = common::GLOBAL_NAMESPACE_ID;
    common::ValueVector& nodeIDVector;
    const common::ValueVector& pkVector;
    std::vector<std::unique_ptr<Index::InsertState>> indexInsertStates;

    NodeTableInsertState(common::ValueVector& nodeIDVector, const common::ValueVector& pkVector,
        std::vector<common::ValueVector*> propertyVectors)
        : TableInsertState{std::move(propertyVectors)}, nodeIDVector{nodeIDVector},
          pkVector{pkVector} {}

    NodeTableInsertState(const NodeTableInsertState&) = delete;
};

struct RIAG_API NodeTableUpdateState : TableUpdateState {
    common::ValueVector& nodeIDVector;
    std::vector<std::unique_ptr<Index::UpdateState>> indexUpdateState;

    NodeTableUpdateState(common::column_id_t columnID, common::ValueVector& nodeIDVector,
        common::ValueVector& propertyVector)
        : TableUpdateState{columnID, propertyVector}, nodeIDVector{nodeIDVector} {}

    NodeTableUpdateState(const NodeTableUpdateState&) = delete;

    bool needToUpdateIndex(common::idx_t idx) const {
        return idx < indexUpdateState.size() && indexUpdateState[idx] != nullptr;
    }
};

struct RIAG_API NodeTableDeleteState : TableDeleteState {
    common::ValueVector& nodeIDVector;
    common::ValueVector& pkVector;

    explicit NodeTableDeleteState(common::ValueVector& nodeIDVector, common::ValueVector& pkVector)
        : nodeIDVector{nodeIDVector}, pkVector{pkVector} {}
};

class NodeTable;
struct IndexScanHelper {
    explicit IndexScanHelper(NodeTable* table, Index* index) : table{table}, index(index) {}
    virtual ~IndexScanHelper() = default;

    virtual std::unique_ptr<NodeTableScanState> initScanState(
        const transaction::Transaction* transaction, common::DataChunk& dataChunk);
    virtual bool processScanOutput(main::ClientContext* context, NodeGroupScanResult scanResult,
        const std::vector<common::ValueVector*>& scannedVectors) = 0;

    NodeTable* table;
    Index* index;
    common::node_group_idx_t currentNodeGroupIdx = common::INVALID_NODE_GROUP_IDX;
};

class NodeTableVersionRecordHandler final : public VersionRecordHandler {
public:
    NodeTableVersionRecordHandler(NodeTable* table, catalog::Catalog* ownerCatalog);

    void applyFuncToChunkedGroups(version_record_handler_op_t func,
        common::node_group_idx_t nodeGroupIdx, common::row_idx_t startRow,
        common::row_idx_t numRows, common::transaction_t commitTS) const override;
    void rollbackInsert(main::ClientContext* context, common::node_group_idx_t nodeGroupIdx,
        common::row_idx_t startRow, common::row_idx_t numRows) const override;

private:
    NodeTable* table;
};

class StorageManager;
class NamespacePrimaryKeyIndex;

class RIAG_API NodeTable : public Table {
public:
    NodeTable(const StorageManager* storageManager,
        const catalog::NodeTableCatalogEntry* nodeTableEntry, MemoryManager* mm);

    common::row_idx_t getNumTotalRows(const transaction::Transaction* transaction) override;

    void initScanState(transaction::Transaction* transaction, TableScanState& scanState,
        bool resetCachedBoundNodeIDs = true) const override;
    void initScanState(transaction::Transaction* transaction, TableScanState& scanState,
        [[maybe_unused]] common::table_id_t tableID, common::offset_t startOffset) const;

    // Virtual method for operator-level scan coordination initialization
    // Called once per scan operation (not per scan state)
    virtual void initializeScanCoordination(
        [[maybe_unused]] const transaction::Transaction* transaction) {}

    bool scanInternal(transaction::Transaction* transaction, TableScanState& scanState) override;
    template<bool lock = true>
    bool lookup(const transaction::Transaction* transaction, const TableScanState& scanState) const;
    // TODO(Guodong): This should be merged together with `lookup`.
    template<bool lock = true>
    bool lookupMultiple(transaction::Transaction* transaction, TableScanState& scanState) const;

    // Return the max node offset during insertions.
    common::offset_t validateUniquenessConstraint(const transaction::Transaction* transaction,
        const std::vector<common::ValueVector*>& propertyVectors,
        common::namespace_id_t namespaceID = common::GLOBAL_NAMESPACE_ID) const;

    void initInsertState(main::ClientContext* context, TableInsertState& insertState) override;
    void insert(transaction::Transaction* transaction, TableInsertState& insertState) override;
    void initUpdateState(main::ClientContext* context, TableUpdateState& updateState) const;
    void update(transaction::Transaction* transaction, TableUpdateState& updateState) override;
    bool delete_(transaction::Transaction* transaction, TableDeleteState& deleteState) override;

    void addColumn(transaction::Transaction* transaction, TableAddColumnState& addColumnState,
        PageAllocator& pageAllocator) override;
    virtual bool isVisible(const transaction::Transaction* transaction,
        common::offset_t offset) const;
    virtual bool isVisibleNoLock(const transaction::Transaction* transaction,
        common::offset_t offset) const;
    // Visibility of a committed row, never resolved in local storage: for offsets that a committed
    // index or a scan of the committed node groups yields (see the definition).
    bool isCommittedVisibleNoLock(const transaction::Transaction* transaction,
        common::offset_t offset) const;

    virtual bool lookupPK(const transaction::Transaction* transaction,
        common::ValueVector* keyVector, uint64_t vectorPos, common::offset_t& result) const;
    bool lookupPKRange(const transaction::Transaction* transaction,
        common::ValueVector* lowerBoundVector, uint64_t lowerBoundPos, bool lowerInclusive,
        common::ValueVector* upperBoundVector, uint64_t upperBoundPos, bool upperInclusive,
        common::idx_t maxResults, std::vector<common::offset_t>& results) const;
    bool lookupIndexRange(const transaction::Transaction* transaction, const std::string& indexName,
        common::ValueVector* lowerBoundVector, uint64_t lowerBoundPos, bool lowerInclusive,
        common::ValueVector* upperBoundVector, uint64_t upperBoundPos, bool upperInclusive,
        common::idx_t maxResults, std::vector<common::offset_t>& results) const;
    bool lookupIndex(const transaction::Transaction* transaction, const std::string& indexName,
        common::ValueVector* keyVector, uint64_t keyPos,
        std::vector<common::offset_t>& results) const;

    void addIndex(std::unique_ptr<Index> index);
    void buildIndexAndAdd(main::ClientContext* context, std::unique_ptr<Index> index,
        std::optional<uint64_t> queryID = std::nullopt);
    void dropIndex(const std::string& name);
    // Reclaim the on-disk pages of indexes dropped since the last checkpoint. Called by the
    // storage manager at checkpoint time, mirroring reclaimDroppedTables for dropped tables.
    void reclaimDroppedIndexes(PageAllocator& pageAllocator);

    common::column_id_t getPKColumnID() const { return pkColumnID; }
    Index* tryGetPrimaryKeyIndex() const;
    bool hasLocalPrimaryKey() const { return namespacePKIndex != nullptr; }
    void enableLocalPrimaryKey();
    bool lookupPKInNamespace(const transaction::Transaction* transaction, common::ValueVector* key,
        uint64_t position, common::namespace_id_t namespaceID, common::offset_t& result) const;
    bool lookupPKInNamespaces(const transaction::Transaction* transaction, common::ValueVector* key,
        uint64_t position, const common::NamespaceSet& scope,
        std::vector<common::offset_t>& results) const;
    void moveNamespace(transaction::Transaction* transaction, common::offset_t offset,
        common::namespace_id_t destination);
    PrimaryKeyIndex* tryGetPKIndex() const;
    PrimaryKeyIndex* getPKIndex() const {
        auto* index = tryGetPKIndex();
        DASSERT(index);
        return index;
    }
    std::optional<std::reference_wrapper<IndexHolder>> getIndexHolder(const std::string& name);
    std::optional<Index*> getIndex(const std::string& name) const;
    std::vector<IndexHolder>& getIndexes() { return indexes; }

    common::column_id_t getNumColumns() const {
        std::shared_lock lck{schemaMtx};
        return columns.size();
    }
    Column& getColumn(common::column_id_t columnID) {
        std::shared_lock lck{schemaMtx};
        DASSERT(columnID < columns.size());
        return *columns[columnID];
    }
    const Column& getColumn(common::column_id_t columnID) const {
        std::shared_lock lck{schemaMtx};
        DASSERT(columnID < columns.size());
        return *columns[columnID];
    }

    std::pair<common::offset_t, common::offset_t> appendToLastNodeGroup(
        transaction::Transaction* transaction, const std::vector<common::column_id_t>& columnIDs,
        InMemChunkedNodeGroup& chunkedGroup, PageAllocator& pageAllocator);

    void commit(main::ClientContext* context, catalog::TableCatalogEntry* tableEntry,
        LocalTable* localTable) override;
    bool checkpoint(main::ClientContext* context, catalog::TableCatalogEntry* tableEntry,
        PageAllocator& pageAllocator, const transaction::Transaction* snapshotTxn = nullptr,
        uint64_t epochWatermark = 0,
        common::transaction_t retentionHorizon = common::INVALID_TRANSACTION,
        const std::vector<common::transaction_t>& openStartTSs = {}) override;
    void rollbackCheckpoint() override;
    void finalizeCheckpoint(main::ClientContext& context) override;
    void reclaimStorage(PageAllocator& pageAllocator) const override;

    void rollbackIndexInsert(main::ClientContext* context, common::row_idx_t startRow,
        common::row_idx_t numRows_, common::node_group_idx_t nodeGroupIdx_);
    void rollbackGroupCollectionInsert(common::row_idx_t numRows_);

    common::node_group_idx_t getNumCommittedNodeGroups() const {
        return nodeGroups->getNumNodeGroups();
    }

    common::node_group_idx_t getNumNodeGroups() const { return nodeGroups->getNumNodeGroups(); }
    // True while any group carries a retention horizon from a pinned checkpoint; a later
    // unpinned checkpoint reclaims it (see NodeTable::checkpoint).
    bool hasRetainedHorizon() const { return nodeGroups->hasRetainedHorizon(); }
    common::offset_t getNumTuplesInNodeGroup(common::node_group_idx_t nodeGroupIdx) const {
        return nodeGroups->getNodeGroup(nodeGroupIdx)->getNumRows();
    }
    NodeGroup* getNodeGroup(common::node_group_idx_t nodeGroupIdx) const {
        return nodeGroups->getNodeGroup(nodeGroupIdx);
    }
    NodeGroup* getNodeGroupNoLock(common::node_group_idx_t nodeGroupIdx) const {
        return nodeGroups->getNodeGroupNoLock(nodeGroupIdx);
    }

    TableStats getStats(const transaction::Transaction* transaction) const;
    // NOLINTNEXTLINE(readability-make-member-function-const): Semantically non-const.
    void mergeStats(const std::vector<common::column_id_t>& columnIDs, const TableStats& stats) {
        nodeGroups->mergeStats(columnIDs, stats);
    }

    void serialize(common::Serializer& serializer) const override;
    void deserialize(main::ClientContext* context, StorageManager* storageManager,
        common::Deserializer& deSer) override;

    // Apply semi-mask filter to selection vector
    // startOffset: startOffset of the morsel in the table
    // numRowsToScan: number of rows being scanned
    static void applySemiMaskFilter(const TableScanState& state, common::row_idx_t startOffset,
        common::row_idx_t numRowsToScan, common::SelectionVector& selVector);
    // Intersects the selection with masked node offsets, as returned by SemiMask::range for the
    // rows starting at startOffset.
    static void applySemiMaskFilter(const common::offset_vec_t& maskedOffsets,
        common::row_idx_t startOffset, common::SelectionVector& selVector);

private:
    void validatePkNotExists(const transaction::Transaction* transaction,
        common::ValueVector* pkVector) const;

    visible_func getVisibleFunc(const transaction::Transaction* transaction) const;
    bool holdsCommittedKey(const transaction::Transaction& latest, common::offset_t offset) const;
    common::DataChunk constructDataChunkForColumns(
        const std::vector<common::column_id_t>& columnIDs) const;
    bool scanPKColumn(const transaction::Transaction* transaction, const common::Value& keyToLookup,
        std::vector<ColumnPredicateSet> columnPredicateSets, common::offset_t& result) const;
    // Scans as the context's transaction unless `transaction` is given.
    void scanIndexColumns(main::ClientContext* context, IndexScanHelper& scanHelper,
        const NodeGroupCollection& nodeGroups_, std::optional<uint64_t> queryID = std::nullopt,
        transaction::Transaction* transaction = nullptr) const;

private:
    // Guards the `columns` vector: checkpoint's column vacuum swaps it and ALTER TABLE ADD grows
    // it under a unique lock; readers take a shared lock.
    mutable std::shared_mutex schemaMtx;
    std::vector<std::unique_ptr<Column>> columns;
    std::unique_ptr<NodeGroupCollection> nodeGroups;
    common::column_id_t pkColumnID;
    std::vector<IndexHolder> indexes;
    // Indexes dropped via DROP INDEX but not yet reclaimed at checkpoint. Their pages are
    // freed by reclaimDroppedIndexes() during checkpoint (after the dropping tx is durable).
    std::vector<IndexHolder> droppedIndexes;
    NodeTableVersionRecordHandler versionRecordHandler;
    catalog::Catalog* namespaceOwner;
    NamespacePrimaryKeyIndex* namespacePKIndex = nullptr;
    // An ART secondary index keeps a row's entries when a SET or DELETE changes it, so that the
    // snapshots that predate the change still find the row by its old value; a lookup re-checks
    // the value against its own snapshot (see ArtPrimaryKeyIndex::update). Per open write
    // transaction, the rows it changed this way. When it ends they move to
    // `staleSecondaryIndexRows`, with the timestamp from which on every snapshot sees what the
    // rows hold now, and their other entries are removed once every open transaction began at or
    // after it (see trackSecondaryIndexChange).
    //
    // Each row carries the keys its entries can have (per indexed column: the one it held before
    // the transaction's first change, and the one of every SET), so the cleanup erases exactly
    // those entries and costs what the transaction changed, not a pass over the index. A
    // transaction that changes more rows than `cleansByKey` allows stops recording keys; its rows
    // are cleaned by one pass over each index, which is cheaper per row from there on.
    struct SecondaryIndexRowKeys {
        // An empty key stands for NULL: the row has no entry for it, but its column has been read.
        std::vector<std::pair<common::column_id_t, ArtKey>> keys;

        bool hasKeyOf(common::column_id_t columnID) const;
    };
    struct SecondaryIndexChanges {
        // The rows are in `rows` while their keys are recorded, in `rowsWithoutKeys` (where a row
        // can repeat) from then on.
        std::unordered_map<common::offset_t, SecondaryIndexRowKeys> rows;
        std::vector<common::offset_t> rowsWithoutKeys;
        bool keysKnown = true;
    };
    struct StaleSecondaryIndexRow {
        common::transaction_t staleFrom = 0;
        bool keysKnown = true;
        SecondaryIndexRowKeys keys;
    };
    std::mutex secondaryIndexChangesMtx;
    std::unordered_map<common::transaction_t, std::shared_ptr<SecondaryIndexChanges>>
        secondaryIndexChanges;
    std::unordered_map<common::offset_t, StaleSecondaryIndexRow> staleSecondaryIndexRows;

    // Whether `numRows` changed rows are cleaned by their recorded keys or by a pass over the
    // index.
    bool cleansByKey(uint64_t numRows) const;
    // The ART key of the value that committed row `offset` holds in `columnID` for `transaction`;
    // empty if it is NULL or the transaction does not see the row.
    ArtKey readIndexKey(transaction::Transaction* transaction, common::column_id_t columnID,
        common::offset_t offset) const;
    // `newKey` is the key of the entry a SET is about to add for `columnID`, empty for a DELETE
    // or a SET to NULL.
    void trackSecondaryIndexChange(transaction::Transaction* transaction,
        common::offset_t nodeOffset, common::column_id_t columnID, ArtKey newKey);
    void settleSecondaryIndexChanges(transaction::Transaction& transaction, bool committed);
    bool removeStaleSecondaryIndexEntriesNoLock(main::ClientContext* context,
        common::transaction_t horizon);
    void lookupIndexInLocalStorage(const transaction::Transaction* transaction, Index& index,
        common::ValueVector* keyVector, uint64_t keyPos,
        std::vector<common::offset_t>& results) const;

public:
    catalog::Catalog* getOwningCatalog() const { return namespaceOwner; }
};

} // namespace storage
} // namespace riag
