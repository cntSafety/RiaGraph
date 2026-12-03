#include "storage/table/node_table.h"

#include <algorithm>
#include <unordered_set>

#include "catalog/catalog.h"
#include "catalog/catalog_entry/node_table_catalog_entry.h"
#include "common/cast.h"
#include "common/exception/message.h"
#include "common/exception/runtime.h"
#include "common/task_system/progress_bar.h"
#include "common/type_utils.h"
#include "common/types/types.h"
#include "main/client_context.h"
#include "main/database.h"
#include "main/database_manager.h"
#include "storage/index/art_index.h"
#include "storage/index/namespace_primary_key_index.h"
#include "storage/local_storage/local_node_table.h"
#include "storage/local_storage/local_storage.h"
#include "storage/local_storage/local_table.h"
#include "storage/predicate/constant_predicate.h"
#include "storage/storage_manager.h"
#include "storage/wal/local_wal.h"
#include "transaction/transaction.h"
#include "transaction/transaction_manager.h"
#include <format>

using namespace riag::catalog;
using namespace riag::common;
using namespace riag::transaction;
using namespace riag::evaluator;

namespace riag {
namespace storage {
namespace {
// Whether index maintenance for an update must run AFTER the new value has been written to
// the node table. The HNSW index re-scans the updated node's embedding from the node table
// during re-insertion (see OnDiskHNSWIndex), so it must observe the NEW value. All other
// index kinds (e.g. FTS, which re-tokenizes the OLD document from the node table while
// deleting its entries) must run before the write. We key on the serialized index type
// name to avoid extending the extension-facing Index API.
bool updatesAfterTableWrite(const Index& index) {
    return index.getIndexInfo().indexType == "HNSW";
}

// Whether an index is a built-in ART secondary index. COPY, and COMMIT for the rows of local
// storage, add entries as they append rows, so a rolled-back append must remove them: they would
// point at offsets the next insert reuses. DELETE keeps a row's entries and SET adds one for the
// new value, since the snapshots that predate the change still need the old ones; the entries no
// snapshot needs any more are removed later (trackSecondaryIndexChange). Keyed on the type name
// for the same reason as above.
bool isArtSecondaryIndex(const Index& index) {
    return !index.isPrimary() && index.getIndexInfo().indexType == "ART";
}
} // namespace

NodeTableVersionRecordHandler::NodeTableVersionRecordHandler(NodeTable* table,
    catalog::Catalog* ownerCatalog)
    : VersionRecordHandler(ownerCatalog), table(table) {}

void NodeTableVersionRecordHandler::applyFuncToChunkedGroups(version_record_handler_op_t func,
    node_group_idx_t nodeGroupIdx, row_idx_t startRow, row_idx_t numRows,
    transaction_t commitTS) const {
    table->getNodeGroupNoLock(nodeGroupIdx)
        ->applyFuncToChunkedGroups(func, startRow, numRows, commitTS);
}

void NodeTableVersionRecordHandler::rollbackInsert(main::ClientContext* context,
    node_group_idx_t nodeGroupIdx, row_idx_t startRow, row_idx_t numRows) const {
    table->rollbackIndexInsert(context, startRow, numRows, nodeGroupIdx);

    // the only case where a node group would be empty (and potentially removed before) is if an
    // exception occurred while adding its first chunk
    DASSERT(nodeGroupIdx < table->getNumNodeGroups() || startRow == 0);
    if (nodeGroupIdx < table->getNumNodeGroups()) {
        VersionRecordHandler::rollbackInsert(context, nodeGroupIdx, startRow, numRows);
        auto* nodeGroup = table->getNodeGroupNoLock(nodeGroupIdx);
        const auto numRowsToRollback = std::min(numRows, nodeGroup->getNumRows() - startRow);
        nodeGroup->rollbackInsert(startRow);
        table->rollbackGroupCollectionInsert(numRowsToRollback);
    }
}

NodeGroupScanResult NodeTableScanState::scanNext(Transaction* transaction, offset_t startOffset,
    offset_t numNodes) {
    DASSERT(columns.size() == outputVectors.size());
    if (source == TableScanSource::NONE) {
        return NODE_GROUP_SCAN_EMPTY_RESULT;
    }
    auto nodeGroupStartOffset = StorageUtils::getStartOffsetOfNodeGroup(nodeGroupIdx);
    const auto tableID = table->getTableID();
    if (source == TableScanSource::UNCOMMITTED) {
        nodeGroupStartOffset = transaction->getUncommittedOffset(*table, nodeGroupStartOffset);
    }
    auto startOffsetInGroup = startOffset - nodeGroupStartOffset;
    const NodeGroupScanResult scanResult =
        nodeGroup->scan(transaction, *this, startOffsetInGroup, numNodes);
    if (scanResult == NODE_GROUP_SCAN_EMPTY_RESULT) {
        return scanResult;
    }
    for (auto i = 0u; i < scanResult.numRows; i++) {
        nodeIDVector->setValue(i,
            nodeID_t{nodeGroupStartOffset + scanResult.startRow + i, tableID});
    }
    return scanResult;
}

std::unique_ptr<NodeTableScanState> IndexScanHelper::initScanState(const Transaction* transaction,
    DataChunk& dataChunk) {
    std::vector<ValueVector*> outVectors;
    for (auto& vector : dataChunk.valueVectors) {
        outVectors.push_back(vector.get());
    }
    auto scanState = std::make_unique<NodeTableScanState>(nullptr, outVectors, dataChunk.state);
    scanState->setToTable(transaction, table, index->getIndexInfo().columnIDs, {});
    return scanState;
}

namespace {

struct UncommittedIndexInserter final : IndexScanHelper {
    UncommittedIndexInserter(row_idx_t startNodeOffset, NodeTable* table, Index* index,
        visible_func isVisible)
        : IndexScanHelper(table, index), startNodeOffset(startNodeOffset),
          nodeIDVector(LogicalType::INTERNAL_ID()), isVisible(std::move(isVisible)) {}

    std::unique_ptr<NodeTableScanState> initScanState(const Transaction* transaction,
        DataChunk& dataChunk) override;

    bool processScanOutput(main::ClientContext* context, NodeGroupScanResult scanResult,
        const std::vector<ValueVector*>& scannedVectors) override;

    row_idx_t startNodeOffset;
    ValueVector nodeIDVector;
    visible_func isVisible;
    std::unique_ptr<Index::InsertState> insertState;
};

// Removes the index entries of rolled-back rows: those of the primary-key index, or those of an
// ART secondary index (`namespacePK` selects the LOCAL PRIMARY KEY directory's own path).
struct RollbackIndexDeleter final : IndexScanHelper {
    RollbackIndexDeleter(row_idx_t startNodeOffset, row_idx_t numRows, NodeTable* table,
        Index* index, bool namespacePK)
        : IndexScanHelper(table, index),
          semiMask(SemiMaskUtil::createMask(startNodeOffset + numRows)), namespacePK{namespacePK} {
        semiMask->maskRange(startNodeOffset, startNodeOffset + numRows);
        semiMask->enable();
    }

    std::unique_ptr<NodeTableScanState> initScanState(const Transaction* transaction,
        DataChunk& dataChunk) override;

    bool processScanOutput(main::ClientContext* context, NodeGroupScanResult scanResult,
        const std::vector<ValueVector*>& scannedVectors) override;

    std::unique_ptr<SemiMask> semiMask;
    bool namespacePK;
};

struct CommittedIndexInserter final : IndexScanHelper {
    CommittedIndexInserter(NodeTable* table, Index* index, visible_func isVisible)
        : IndexScanHelper(table, index), nodeIDVector(LogicalType::INTERNAL_ID()),
          isVisible(std::move(isVisible)) {}

    std::unique_ptr<NodeTableScanState> initScanState(const Transaction* transaction,
        DataChunk& dataChunk) override;

    bool processScanOutput(main::ClientContext* context, NodeGroupScanResult scanResult,
        const std::vector<ValueVector*>& scannedVectors) override;

    ValueVector nodeIDVector;
    visible_func isVisible;
    std::unique_ptr<Index::InsertState> insertState;
};

// Reads the ART key that each masked committed row holds for the scanning transaction into
// `liveKeys`, whose entries it only overwrites: a row the scan does not return, or that is not
// visible, keeps the empty key it was given.
struct LiveIndexKeyCollector final : IndexScanHelper {
    LiveIndexKeyCollector(NodeTable* table, Index* index, SemiMask* semiMask,
        std::unordered_map<offset_t, ArtKey>& liveKeys)
        : IndexScanHelper(table, index), semiMask{semiMask}, liveKeys{liveKeys} {}

    std::unique_ptr<NodeTableScanState> initScanState(const Transaction* transaction,
        DataChunk& dataChunk) override;

    bool processScanOutput(main::ClientContext* context, NodeGroupScanResult scanResult,
        const std::vector<ValueVector*>& scannedVectors) override;

    SemiMask* semiMask;
    std::unordered_map<offset_t, ArtKey>& liveKeys;
    const Transaction* transaction = nullptr;
};

// Collects the rows of local storage whose ART key equals `key`, as UncommittedIndexInserter
// numbers them.
struct LocalIndexKeyMatcher final : IndexScanHelper {
    LocalIndexKeyMatcher(NodeTable* table, Index* index, offset_t startNodeOffset,
        const ArtKey& key, std::vector<offset_t>& results)
        : IndexScanHelper(table, index), startNodeOffset{startNodeOffset}, key{key},
          results{results} {}

    std::unique_ptr<NodeTableScanState> initScanState(const Transaction* transaction,
        DataChunk& dataChunk) override;

    bool processScanOutput(main::ClientContext* context, NodeGroupScanResult scanResult,
        const std::vector<ValueVector*>& scannedVectors) override;

    offset_t startNodeOffset;
    const ArtKey& key;
    std::vector<offset_t>& results;
    const Transaction* transaction = nullptr;
};

std::unique_ptr<NodeTableScanState> UncommittedIndexInserter::initScanState(
    const Transaction* transaction, DataChunk& dataChunk) {
    auto scanState = IndexScanHelper::initScanState(transaction, dataChunk);
    nodeIDVector.setState(dataChunk.state);
    scanState->source = TableScanSource::UNCOMMITTED;
    return scanState;
}

bool UncommittedIndexInserter::processScanOutput(main::ClientContext* context,
    NodeGroupScanResult scanResult, const std::vector<ValueVector*>& scannedVectors) {
    if (scanResult == NODE_GROUP_SCAN_EMPTY_RESULT) {
        return false;
    }
    for (auto i = 0u; i < scanResult.numRows; i++) {
        nodeIDVector.setValue(i, nodeID_t{startNodeOffset + i, table->getTableID()});
    }
    if (!insertState) {
        insertState = index->initInsertState(context, isVisible);
    }
    index->commitInsert(transaction::Transaction::Get(*context), nodeIDVector, {scannedVectors},
        *insertState);
    startNodeOffset += scanResult.numRows;
    return true;
}

std::unique_ptr<NodeTableScanState> CommittedIndexInserter::initScanState(
    const Transaction* transaction, DataChunk& dataChunk) {
    auto scanState = IndexScanHelper::initScanState(transaction, dataChunk);
    nodeIDVector.setState(dataChunk.state);
    scanState->source = TableScanSource::COMMITTED;
    return scanState;
}

bool CommittedIndexInserter::processScanOutput(main::ClientContext* context,
    NodeGroupScanResult scanResult, const std::vector<ValueVector*>& scannedVectors) {
    if (scanResult == NODE_GROUP_SCAN_EMPTY_RESULT) {
        return false;
    }
    const auto startOffset =
        StorageUtils::getStartOffsetOfNodeGroup(currentNodeGroupIdx) + scanResult.startRow;
    for (auto i = 0u; i < scanResult.numRows; i++) {
        nodeIDVector.setValue(i, nodeID_t{startOffset + i, table->getTableID()});
    }
    if (!insertState) {
        insertState = index->initInsertState(context, isVisible);
    }
    index->commitInsert(transaction::Transaction::Get(*context), nodeIDVector, {scannedVectors},
        *insertState);
    return true;
}

std::unique_ptr<NodeTableScanState> RollbackIndexDeleter::initScanState(
    const Transaction* transaction, DataChunk& dataChunk) {
    auto scanState = IndexScanHelper::initScanState(transaction, dataChunk);
    scanState->source = TableScanSource::COMMITTED;
    scanState->semiMask = semiMask.get();
    return scanState;
}

bool RollbackIndexDeleter::processScanOutput(main::ClientContext* context,
    NodeGroupScanResult scanResult, const std::vector<ValueVector*>& scannedVectors) {
    (void)context;
    if (scanResult == NODE_GROUP_SCAN_EMPTY_RESULT) {
        return false;
    }
    DASSERT(scannedVectors.size() == 1);
    auto& scannedVector = *scannedVectors[0];
    if (namespacePK) {
        auto* localIndex = static_cast<NamespacePrimaryKeyIndex*>(index);
        ValueVector key(scannedVector.dataType.copy(), MemoryManager::Get(*context),
            std::make_shared<DataChunkState>());
        key.state->setToFlat();
        key.state->getSelVectorUnsafe().setToUnfiltered(1);
        for (sel_t i = 0; i < scannedVector.state->getSelSize(); ++i) {
            const auto pos = scannedVector.state->getSelVector()[i];
            key.copyFromVectorData(0, &scannedVector, pos);
            const auto offset = StorageUtils::getStartOffsetOfNodeGroup(currentNodeGroupIdx) +
                                scanResult.startRow + pos;
            localIndex->discardAtOffset(Transaction::Get(*context), &key, offset);
        }
        return true;
    }
    // Discard by (key, offset): a row that failed on a key the table already holds inserted no
    // entry, and discarding by key alone would remove the existing row's entry instead. For a
    // secondary index, other rows with an equal key keep their entries for the same reason.
    index->discardPrimaryKey(&scannedVector,
        StorageUtils::getStartOffsetOfNodeGroup(currentNodeGroupIdx) + scanResult.startRow);
    return true;
}

std::unique_ptr<NodeTableScanState> LiveIndexKeyCollector::initScanState(
    const Transaction* transaction_, DataChunk& dataChunk) {
    transaction = transaction_;
    auto scanState = IndexScanHelper::initScanState(transaction, dataChunk);
    scanState->source = TableScanSource::COMMITTED;
    scanState->semiMask = semiMask;
    return scanState;
}

bool LiveIndexKeyCollector::processScanOutput(main::ClientContext*, NodeGroupScanResult scanResult,
    const std::vector<ValueVector*>& scannedVectors) {
    if (scanResult == NODE_GROUP_SCAN_EMPTY_RESULT) {
        return false;
    }
    DASSERT(scannedVectors.size() == 1);
    auto& keyVector = *scannedVectors[0];
    const auto startOffset =
        StorageUtils::getStartOffsetOfNodeGroup(currentNodeGroupIdx) + scanResult.startRow;
    for (sel_t i = 0; i < keyVector.state->getSelSize(); ++i) {
        const auto pos = keyVector.state->getSelVector()[i];
        const auto offset = startOffset + pos;
        const auto liveKey = liveKeys.find(offset);
        if (liveKey != liveKeys.end() && table->isVisible(transaction, offset)) {
            liveKey->second = ArtKey::encode(&keyVector, pos);
        }
    }
    return true;
}

std::unique_ptr<NodeTableScanState> LocalIndexKeyMatcher::initScanState(
    const Transaction* transaction_, DataChunk& dataChunk) {
    transaction = transaction_;
    auto scanState = IndexScanHelper::initScanState(transaction, dataChunk);
    scanState->source = TableScanSource::UNCOMMITTED;
    return scanState;
}

bool LocalIndexKeyMatcher::processScanOutput(main::ClientContext*, NodeGroupScanResult scanResult,
    const std::vector<ValueVector*>& scannedVectors) {
    if (scanResult == NODE_GROUP_SCAN_EMPTY_RESULT) {
        return false;
    }
    DASSERT(scannedVectors.size() == 1);
    auto& keyVector = *scannedVectors[0];
    for (sel_t i = 0; i < keyVector.state->getSelSize(); ++i) {
        const auto pos = keyVector.state->getSelVector()[i];
        const auto offset = startNodeOffset + pos;
        if (table->isVisible(transaction, offset) &&
            ArtKey::encode(&keyVector, pos).getBytes() == key.getBytes()) {
            results.push_back(offset);
        }
    }
    startNodeOffset += scanResult.numRows;
    return true;
}
} // namespace

void NodeTableScanState::setToTable(const Transaction* transaction, Table* table_,
    std::vector<column_id_t> columnIDs_, std::vector<ColumnPredicateSet> columnPredicateSets_,
    RelDataDirection) {
    TableScanState::setToTable(transaction, table_, columnIDs_, std::move(columnPredicateSets_));
    columns.resize(columnIDs.size());
    for (auto i = 0u; i < columnIDs.size(); i++) {
        if (const auto columnID = columnIDs[i];
            columnID == INVALID_COLUMN_ID || columnID == ROW_IDX_COLUMN_ID) {
            columns[i] = nullptr;
        } else {
            columns[i] = &table->cast<NodeTable>().getColumn(columnID);
        }
    }
}

bool NodeTableScanState::scanNext(Transaction* transaction) {
    if (source == TableScanSource::NONE) {
        return false;
    }
    DASSERT(columns.size() == outputVectors.size());
    const NodeGroupScanResult scanResult = nodeGroup->scan(transaction, *this);
    if (scanResult == NODE_GROUP_SCAN_EMPTY_RESULT) {
        return false;
    }
    auto nodeGroupStartOffset = StorageUtils::getStartOffsetOfNodeGroup(nodeGroupIdx);
    const auto tableID = table->getTableID();
    if (source == TableScanSource::UNCOMMITTED) {
        nodeGroupStartOffset = transaction->getUncommittedOffset(*table, nodeGroupStartOffset);
    }
    for (auto i = 0u; i < scanResult.numRows; i++) {
        auto& nodeID = nodeIDVector->getValue<nodeID_t>(i);
        nodeID.tableID = tableID;
        nodeID.offset = nodeGroupStartOffset + scanResult.startRow + i;
    }
    return true;
}

NodeTable::NodeTable(const StorageManager* storageManager,
    const NodeTableCatalogEntry* nodeTableEntry, MemoryManager* mm)
    : Table{nodeTableEntry, storageManager, mm},
      pkColumnID{nodeTableEntry->getColumnID(nodeTableEntry->getPrimaryKeyName())},
      versionRecordHandler(this, nodeTableEntry->getOwningCatalogName().empty() ?
                                     nullptr :
                                     nodeTableEntry->getOwningCatalog()),
      namespaceOwner{nodeTableEntry->getOwningCatalog()} {
    auto* dataFH = storageManager->getDataFH();
    auto& pageAllocator = *dataFH->getPageManager();
    const auto maxColumnID = nodeTableEntry->getMaxColumnID();
    columns.resize(maxColumnID + 1);
    for (auto& property : nodeTableEntry->getProperties()) {
        const auto columnID = nodeTableEntry->getColumnID(property.getName());
        const auto columnName =
            StorageUtils::getColumnName(property.getName(), StorageUtils::ColumnType::DEFAULT, "");
        columns[columnID] = ColumnFactory::createColumn(columnName, property.getType().copy(),
            dataFH, mm, shadowFile, enableCompression);
    }
    auto& pkDefinition = nodeTableEntry->getPrimaryKeyDefinition();
    DASSERT(pkColumnID != INVALID_COLUMN_ID);
    auto hashIndexType = PrimaryKeyIndex::getIndexType();
    IndexInfo indexInfo{PrimaryKeyIndex::DEFAULT_NAME, hashIndexType.typeName, tableID,
        {pkColumnID}, {pkDefinition.getType().getPhysicalType()},
        hashIndexType.constraintType == IndexConstraintType::PRIMARY,
        hashIndexType.definitionType == IndexDefinitionType::BUILTIN};
    if (storageManager->defaultHashIndexEnabled()) {
        indexes.push_back(IndexHolder{PrimaryKeyIndex::createNewIndex(indexInfo,
            storageManager->isInMemory(), *mm, pageAllocator, shadowFile)});
    }
    nodeGroups = std::make_unique<NodeGroupCollection>(*mm,
        LocalNodeTable::getNodeTableColumnTypes(*nodeTableEntry), enableCompression,
        storageManager->getDataFH() ? ResidencyState::ON_DISK : ResidencyState::IN_MEMORY,
        &versionRecordHandler);
}

row_idx_t NodeTable::getNumTotalRows(const Transaction* transaction) {
    auto numLocalRows = 0u;
    if (transaction && transaction->getLocalStorage()) {
        if (const auto localTable = transaction->getLocalStorage()->getLocalTable(*this)) {
            numLocalRows = localTable->getNumTotalRows();
        }
    }
    return numLocalRows + nodeGroups->getNumTotalRows();
}

void NodeTable::initScanState(Transaction* transaction, TableScanState& scanState, bool) const {
    auto& nodeScanState = scanState.cast<NodeTableScanState>();
    NodeGroup* nodeGroup = nullptr;
    switch (nodeScanState.source) {
    case TableScanSource::COMMITTED: {
        nodeGroup = nodeGroups->getNodeGroup(nodeScanState.nodeGroupIdx);
    } break;
    case TableScanSource::UNCOMMITTED: {
        const auto localTable = transaction->getLocalStorage()->getLocalTable(*this);
        // An UNCOMMITTED morsel without a local table means a stale scan shared state
        // survived from an earlier (committed) write transaction (see
        // riag-rename:skip-next upstream provenance
        // https://github.com/LadybugDB/ladybug/issues/1030). Throw instead of
        // dereferencing null.
        if (localTable == nullptr) {
            throw common::RuntimeException(
                "Node table scan reached uncommitted data that is no longer available. "
                "The scan state is stale; please retry the query.");
        }
        const auto& localNodeTable = localTable->cast<LocalNodeTable>();
        nodeGroup = localNodeTable.getNodeGroup(nodeScanState.nodeGroupIdx);
        DASSERT(nodeGroup);
    } break;
    case TableScanSource::NONE: {
        // DO NOTHING.
    } break;
    default: {
        UNREACHABLE_CODE;
    }
    }
    nodeScanState.initState(transaction, nodeGroup);
}

void NodeTable::initScanState(Transaction* transaction, TableScanState& scanState,
    [[maybe_unused]] table_id_t tableID, offset_t startOffset) const {
    if (const auto localRowIdx = transaction->tryGetLocalRowIdx(*this, startOffset)) {
        scanState.source = TableScanSource::UNCOMMITTED;
        scanState.nodeGroupIdx = StorageUtils::getNodeGroupIdx(*localRowIdx);
    } else {
        scanState.source = TableScanSource::COMMITTED;
        scanState.nodeGroupIdx = StorageUtils::getNodeGroupIdx(startOffset);
    }
    initScanState(transaction, scanState);
}

bool NodeTable::scanInternal(Transaction* transaction, TableScanState& scanState) {
    scanState.resetOutVectors();
    return scanState.scanNext(transaction);
}

template<bool lock>
bool NodeTable::lookup(const Transaction* transaction, const TableScanState& scanState) const {
    DASSERT(scanState.nodeIDVector->state->getSelVector().getSelSize() == 1);
    const auto nodeIDPos = scanState.nodeIDVector->state->getSelVector()[0];
    if (scanState.nodeIDVector->isNull(nodeIDPos)) {
        return false;
    }
    const auto nodeOffset = scanState.nodeIDVector->readNodeOffset(nodeIDPos);
    const offset_t rowIdxInGroup =
        transaction->tryGetLocalRowIdx(*this, nodeOffset).value_or(nodeOffset) -
        StorageUtils::getStartOffsetOfNodeGroup(scanState.nodeGroupIdx);
    scanState.rowIdxVector->setValue<row_idx_t>(nodeIDPos, rowIdxInGroup);
    if constexpr (lock) {
        return scanState.nodeGroup->lookup(transaction, scanState);
    } else {
        return scanState.nodeGroup->lookupNoLock(transaction, scanState);
    }
}

template bool NodeTable::lookup<true>(const Transaction* transaction,
    const TableScanState& scanState) const;
template bool NodeTable::lookup<false>(const Transaction* transaction,
    const TableScanState& scanState) const;

template<bool lock>
bool NodeTable::lookupMultiple(Transaction* transaction, TableScanState& scanState) const {
    const auto numRowsToRead = scanState.nodeIDVector->state->getSelSize();
    sel_t numRowsRead = 0;
    for (auto i = 0u; i < numRowsToRead; i++) {
        const auto nodeIDPos = scanState.nodeIDVector->state->getSelVector()[i];
        if (scanState.nodeIDVector->isNull(nodeIDPos)) {
            continue;
        }
        const auto nodeOffset = scanState.nodeIDVector->readNodeOffset(nodeIDPos);
        const auto localRowIdx = transaction->tryGetLocalRowIdx(*this, nodeOffset);
        const auto source = localRowIdx ? TableScanSource::UNCOMMITTED : TableScanSource::COMMITTED;
        const auto rowIdx = localRowIdx.value_or(nodeOffset);
        const auto nodeGroupIdx = StorageUtils::getNodeGroupIdx(rowIdx);
        const offset_t rowIdxInGroup =
            rowIdx - StorageUtils::getStartOffsetOfNodeGroup(nodeGroupIdx);
        if (scanState.source == source && scanState.nodeGroupIdx == nodeGroupIdx) {
            // If the scan state is already initialized for the same source and node group, we can
            // skip re-initialization.
        } else {
            scanState.source = source;
            scanState.nodeGroupIdx = nodeGroupIdx;
            initScanState(transaction, scanState);
        }
        scanState.rowIdxVector->setValue<row_idx_t>(nodeIDPos, rowIdxInGroup);
        if constexpr (lock) {
            numRowsRead += scanState.nodeGroup->lookup(transaction, scanState, i);
        } else {
            numRowsRead += scanState.nodeGroup->lookupNoLock(transaction, scanState, i);
        }
    }
    return numRowsRead == numRowsToRead;
}

template bool NodeTable::lookupMultiple<true>(Transaction* transaction,
    TableScanState& scanState) const;
template bool NodeTable::lookupMultiple<false>(Transaction* transaction,
    TableScanState& scanState) const;

offset_t NodeTable::validateUniquenessConstraint(const Transaction* transaction,
    const std::vector<ValueVector*>& propertyVectors, namespace_id_t namespaceID) const {
    const auto pkVector = propertyVectors[pkColumnID];
    DASSERT(pkVector->state->getSelVector().getSelSize() == 1);
    const auto pkVectorPos = pkVector->state->getSelVector()[0];
    if (hasLocalPrimaryKey()) {
        offset_t offset;
        return lookupPKInNamespace(transaction, pkVector, pkVectorPos, namespaceID, offset) ?
                   offset :
                   INVALID_OFFSET;
    }
    if (offset_t offset = INVALID_OFFSET;
        lookupPK(transaction, propertyVectors[pkColumnID], pkVectorPos, offset)) {
        return offset;
    }
    if (const auto localTable = transaction->getLocalStorage()->getLocalTable(*this)) {
        return localTable->cast<LocalNodeTable>().validateUniquenessConstraint(transaction,
            *pkVector);
    }
    return INVALID_OFFSET;
}

void NodeTable::validatePkNotExists(const Transaction* transaction, ValueVector* pkVector) const {
    offset_t dummyOffset = INVALID_OFFSET;
    auto& selVector = pkVector->state->getSelVector();
    DASSERT(selVector.getSelSize() == 1);
    if (pkVector->isNull(selVector[0])) {
        throw RuntimeException(ExceptionMessage::nullPKException());
    }
    if (lookupPK(transaction, pkVector, selVector[0], dummyOffset)) {
        throw RuntimeException(
            ExceptionMessage::duplicatePKException(pkVector->getAsValue(selVector[0])->toString()));
    }
}

void NodeTable::initInsertState(main::ClientContext* context, TableInsertState& insertState) {
    auto& nodeInsertState = insertState.cast<NodeTableInsertState>();
    nodeInsertState.indexInsertStates.resize(indexes.size());
    for (auto i = 0u; i < indexes.size(); i++) {
        auto& indexHolder = indexes[i];
        // Skip unloaded (orphaned) index holders — e.g. after a WAL-replayed DROP INDEX that
        // could not reach the storage layer, the holder survives without its index object.
        // Dereferencing it here would segfault on the next insert; see insert().
        if (!indexHolder.isLoaded()) {
            nodeInsertState.indexInsertStates[i] = nullptr;
            continue;
        }
        const auto index = indexHolder.getIndex();
        nodeInsertState.indexInsertStates[i] =
            index->initInsertState(context, [&](offset_t offset) {
                return isVisible(transaction::Transaction::Get(*context), offset);
            });
    }
}

void NodeTable::insert(Transaction* transaction, TableInsertState& insertState) {
    const auto& nodeInsertState = insertState.cast<NodeTableInsertState>();
    auto& nodeIDSelVector = nodeInsertState.nodeIDVector.state->getSelVector();
    DASSERT(nodeInsertState.propertyVectors[0]->state->getSelVector().getSelSize() == 1);
    DASSERT(nodeIDSelVector.getSelSize() == 1);
    if (nodeInsertState.nodeIDVector.isNull(nodeIDSelVector[0])) {
        return;
    }
    const auto localTable = transaction->getLocalStorage()->getOrCreateLocalTable(*this);
    if (hasLocalPrimaryKey()) {
        auto* key = const_cast<ValueVector*>(&nodeInsertState.pkVector);
        const auto pos = key->state->getSelVector()[0];
        offset_t existing;
        if (key->isNull(pos)) {
            throw RuntimeException(ExceptionMessage::nullPKException());
        }
        if (!transaction->isRecovery() &&
            lookupPKInNamespace(transaction, key, pos, nodeInsertState.namespaceID, existing)) {
            throw RuntimeException("Duplicate LOCAL primary key in the destination namespace.");
        }
    } else {
        validatePkNotExists(transaction, const_cast<ValueVector*>(&nodeInsertState.pkVector));
    }
    localTable->insert(transaction, insertState);
    for (auto i = 0u; i < indexes.size(); i++) {
        // Skip unloaded (orphaned) index holders; getIndex() would return a null pointer
        // and index->insert() would segfault. Such a holder has no catalog entry, so no
        // index maintenance is expected.
        if (!indexes[i].isLoaded()) {
            continue;
        }
        auto index = indexes[i].getIndex();
        std::vector<ValueVector*> indexedPropertyVectors;
        for (const auto columnID : index->getIndexInfo().columnIDs) {
            indexedPropertyVectors.push_back(insertState.propertyVectors[columnID]);
        }
        index->insert(transaction, nodeInsertState.nodeIDVector, indexedPropertyVectors,
            *nodeInsertState.indexInsertStates[i]);
    }
    if (insertState.logToWAL && transaction->shouldLogToWAL()) {
        DASSERT(transaction->isWriteTransaction());
        auto& wal = transaction->getLocalWAL();
        wal.logTableInsertion(getOwnerCatalogName(), tableID, TableType::NODE,
            nodeInsertState.nodeIDVector.state->getSelVector().getSelSize(),
            insertState.propertyVectors);
    }
    setHasChanges();
}

void NodeTable::initUpdateState(main::ClientContext* context, TableUpdateState& updateState) const {
    auto& nodeUpdateState = updateState.cast<NodeTableUpdateState>();
    nodeUpdateState.indexUpdateState.resize(indexes.size());
    for (auto i = 0u; i < indexes.size(); i++) {
        auto& indexHolder = indexes[i];
        // Skip unloaded (orphaned) index holders; getIndex() would return a null pointer
        // and index->isPrimary() would segfault.
        if (!indexHolder.isLoaded()) {
            nodeUpdateState.indexUpdateState[i] = nullptr;
            continue;
        }
        auto index = indexHolder.getIndex();
        if (index->isPrimary() || !index->isBuiltOnColumn(nodeUpdateState.columnID)) {
            nodeUpdateState.indexUpdateState[i] = nullptr;
            continue;
        }
        nodeUpdateState.indexUpdateState[i] =
            index->initUpdateState(context, nodeUpdateState.columnID, [&](offset_t offset) {
                return isVisible(transaction::Transaction::Get(*context), offset);
            });
    }
}

void NodeTable::update(Transaction* transaction, TableUpdateState& updateState) {
    // NOTE: We assume all inputs are flattened now. This is to simplify the implementation.
    // We should optimize this to take unflattened input later.
    auto& nodeUpdateState = updateState.constCast<NodeTableUpdateState>();
    DASSERT(nodeUpdateState.nodeIDVector.state->getSelVector().getSelSize() == 1 &&
            nodeUpdateState.propertyVector.state->getSelVector().getSelSize() == 1);
    const auto pos = nodeUpdateState.nodeIDVector.state->getSelVector()[0];
    if (nodeUpdateState.nodeIDVector.isNull(pos)) {
        return;
    }
    if (nodeUpdateState.columnID == pkColumnID) {
        throw RuntimeException("Cannot update pk.");
    }
    const auto nodeOffset = nodeUpdateState.nodeIDVector.readNodeOffset(pos);
    // Indexes that need to read the OLD value from the node table (e.g. FTS re-tokenizing the
    // document being deleted) must be updated before the row is written.
    for (auto i = 0u; i < indexes.size(); i++) {
        // Skip unloaded (orphaned) index holders; see initUpdateState().
        if (!indexes[i].isLoaded()) {
            continue;
        }
        auto index = indexes[i].getIndex();
        if (!nodeUpdateState.needToUpdateIndex(i) || updatesAfterTableWrite(*index)) {
            continue;
        }
        if (isArtSecondaryIndex(*index)) {
            // A row of local storage gets its entry when its transaction commits, for the value
            // it holds then (commit()); until then only that transaction sees the row, and finds
            // it without the index (lookupIndexInLocalStorage).
            if (transaction->isUnCommitted(*this, nodeOffset)) {
                continue;
            }
            const auto propertyPos = nodeUpdateState.propertyVector.state->getSelVector()[0];
            trackSecondaryIndexChange(transaction, nodeOffset, nodeUpdateState.columnID,
                ArtKey::encode(&nodeUpdateState.propertyVector, propertyPos));
        }
        index->update(transaction, nodeUpdateState.nodeIDVector, nodeUpdateState.propertyVector,
            *nodeUpdateState.indexUpdateState[i]);
    }
    // Indexes that re-scan the node table to observe the NEW value during update (e.g. HNSW)
    // must be updated after the row is written.
    if (transaction->isUnCommitted(*this, nodeOffset)) {
        const auto localTable = transaction->getLocalStorage()->getLocalTable(*this);
        DASSERT(localTable);
        localTable->update(&DUMMY_TRANSACTION, updateState);
    } else {
        const auto nodeGroupIdx = StorageUtils::getNodeGroupIdx(nodeOffset);
        const auto rowIdxInGroup =
            nodeOffset - StorageUtils::getStartOffsetOfNodeGroup(nodeGroupIdx);
        nodeGroups->getNodeGroup(nodeGroupIdx)
            ->update(transaction, rowIdxInGroup, nodeUpdateState.columnID,
                nodeUpdateState.propertyVector);
    }
    for (auto i = 0u; i < indexes.size(); i++) {
        // Skip unloaded (orphaned) index holders; see initUpdateState().
        if (!indexes[i].isLoaded()) {
            continue;
        }
        auto index = indexes[i].getIndex();
        if (!nodeUpdateState.needToUpdateIndex(i) || !updatesAfterTableWrite(*index)) {
            continue;
        }
        index->update(transaction, nodeUpdateState.nodeIDVector, nodeUpdateState.propertyVector,
            *nodeUpdateState.indexUpdateState[i]);
    }
    if (updateState.logToWAL && transaction->shouldLogToWAL()) {
        DASSERT(transaction->isWriteTransaction());
        auto& wal = transaction->getLocalWAL();
        wal.logNodeUpdate(getOwnerCatalogName(), tableID, nodeUpdateState.columnID, nodeOffset,
            &nodeUpdateState.propertyVector);
    }
    setHasChanges();
}

bool NodeTable::delete_(Transaction* transaction, TableDeleteState& deleteState) {
    const auto& nodeDeleteState = dynamic_cast_checked<NodeTableDeleteState&>(deleteState);
    DASSERT(nodeDeleteState.nodeIDVector.state->getSelVector().getSelSize() == 1);
    const auto pos = nodeDeleteState.nodeIDVector.state->getSelVector()[0];
    if (nodeDeleteState.nodeIDVector.isNull(pos)) {
        return false;
    }
    bool isDeleted = false;
    const auto nodeOffset = nodeDeleteState.nodeIDVector.readNodeOffset(pos);
    for (auto& index : indexes) {
        // Skip unloaded (orphaned) index holders; getIndex() would return a null pointer
        // and delete_() would segfault. See insert().
        if (!index.isLoaded()) {
            continue;
        }
        if (isArtSecondaryIndex(*index.getIndex())) {
            // The row keeps its entries for the snapshots that still see it; visibility hides it
            // from the others. A row of local storage has none yet (see update()).
            if (!transaction->isUnCommitted(*this, nodeOffset)) {
                trackSecondaryIndexChange(transaction, nodeOffset,
                    index.getIndex()->getIndexInfo().columnIDs[0], ArtKey{});
            }
            continue;
        }
        auto indexDeleteState = index.getIndex()->initDeleteState(transaction, memoryManager,
            getVisibleFunc(transaction));
        index.getIndex()->delete_(transaction, nodeDeleteState.nodeIDVector, *indexDeleteState);
    }

    if (transaction->isUnCommitted(*this, nodeOffset)) {
        const auto localTable = transaction->getLocalStorage()->getLocalTable(*this);
        isDeleted = localTable->delete_(&DUMMY_TRANSACTION, deleteState);
    } else {
        const auto nodeGroupIdx = StorageUtils::getNodeGroupIdx(nodeOffset);
        const auto rowIdxInGroup =
            nodeOffset - StorageUtils::getStartOffsetOfNodeGroup(nodeGroupIdx);
        isDeleted = nodeGroups->getNodeGroup(nodeGroupIdx)->delete_(transaction, rowIdxInGroup);
        if (transaction->shouldAppendToUndoBuffer()) {
            transaction->pushDeleteInfo(nodeGroupIdx, rowIdxInGroup, 1, &versionRecordHandler);
        }
    }
    if (isDeleted) {
        if (namespaceOwner && namespaceOwner->getNamespaces()) {
            clearNamespaceMembership(transaction, nodeOffset, deleteState);
        }
        setHasChanges();
        if (deleteState.logToWAL && transaction->shouldLogToWAL()) {
            DASSERT(transaction->isWriteTransaction());
            auto& wal = transaction->getLocalWAL();
            wal.logNodeDeletion(getOwnerCatalogName(), tableID, nodeOffset,
                &nodeDeleteState.pkVector);
        }
    }
    return isDeleted;
}

void NodeTable::addColumn(Transaction* transaction, TableAddColumnState& addColumnState,
    PageAllocator& pageAllocator) {
    auto& definition = addColumnState.propertyDefinition;
    auto column = ColumnFactory::createColumn(definition.getName(), definition.getType().copy(),
        pageAllocator.getDataFH(), memoryManager, shadowFile, enableCompression);
    {
        std::unique_lock schemaLck{schemaMtx};
        columns.push_back(std::move(column));
    }
    LocalTable* localTable = nullptr;
    if (transaction->getLocalStorage()) {
        localTable = transaction->getLocalStorage()->getLocalTable(*this);
    }
    if (localTable) {
        localTable->addColumn(addColumnState);
    }
    nodeGroups->addColumn(addColumnState, &pageAllocator);
    setHasChanges();
}

std::pair<offset_t, offset_t> NodeTable::appendToLastNodeGroup(Transaction* transaction,
    const std::vector<column_id_t>& columnIDs, InMemChunkedNodeGroup& chunkedGroup,
    PageAllocator& pageAllocator) {
    setHasChanges();
    return nodeGroups->appendToLastNodeGroupAndFlushWhenFull(transaction, columnIDs, chunkedGroup,
        pageAllocator);
}

DataChunk NodeTable::constructDataChunkForColumns(const std::vector<column_id_t>& columnIDs) const {
    std::vector<LogicalType> types;
    std::shared_lock lck{schemaMtx};
    for (const auto& columnID : columnIDs) {
        DASSERT(columnID < columns.size());
        types.push_back(columns[columnID]->getDataType().copy());
    }
    return constructDataChunk(memoryManager, std::move(types));
}

void NodeTable::commit(main::ClientContext* context, TableCatalogEntry* tableEntry,
    LocalTable* localTable) {
    const auto startNodeOffset = nodeGroups->getNumTotalRows();
    auto& localNodeTable = localTable->cast<LocalNodeTable>();

    std::vector<column_id_t> columnIDsToCommit;
    for (auto& property : tableEntry->getProperties()) {
        auto columnID = tableEntry->getColumnID(property.getName());
        columnIDsToCommit.push_back(columnID);
    }

    auto transaction = transaction::Transaction::Get(*context);
    // 1. Append all tuples from local storage to nodeGroups regardless of deleted or not.
    // Note: We cannot simply remove all deleted tuples in local node table, as they may have
    // connected local rels. Directly removing them will cause shift of committed node offset,
    // leading to an inconsistent result with connected rels.
    nodeGroups->append(transaction, columnIDsToCommit, localNodeTable.getNodeGroups());
    // 2. Set deleted flag for tuples that are deleted in local storage.
    row_idx_t numLocalRows = 0u;
    for (auto localNodeGroupIdx = 0u; localNodeGroupIdx < localNodeTable.getNumNodeGroups();
         localNodeGroupIdx++) {
        const auto localNodeGroup = localNodeTable.getNodeGroup(localNodeGroupIdx);
        if (localNodeGroup->hasDeletions(transaction)) {
            // TODO(Guodong): Assume local storage is small here. Should optimize the loop away by
            // grabbing a set of deleted rows.
            for (auto row = 0u; row < localNodeGroup->getNumRows(); row++) {
                if (localNodeGroup->isDeleted(transaction, row)) {
                    const auto nodeOffset = startNodeOffset + numLocalRows + row;
                    const auto nodeGroupIdx = StorageUtils::getNodeGroupIdx(nodeOffset);
                    const auto rowIdxInGroup =
                        nodeOffset - StorageUtils::getStartOffsetOfNodeGroup(nodeGroupIdx);
                    [[maybe_unused]] const bool isDeleted =
                        nodeGroups->getNodeGroup(nodeGroupIdx)->delete_(transaction, rowIdxInGroup);
                    DASSERT(isDeleted);
                    if (transaction->shouldAppendToUndoBuffer()) {
                        transaction->pushDeleteInfo(nodeGroupIdx, rowIdxInGroup, 1,
                            &versionRecordHandler);
                    }
                }
            }
        }
        numLocalRows += localNodeGroup->getNumRows();
    }

    // 3. Scan index columns for newly inserted tuples. Every offset an index holds is a committed
    // one by now, so a primary key is checked against the committed node groups, in their latest
    // state (holdsCommittedKey()).
    const Transaction latest{transaction->getType(), transaction->getID(),
        Transaction::START_TRANSACTION_ID - 1};
    for (auto& index : indexes) {
        // Check isLoaded BEFORE needCommitInsert(): the latter dereferences the index object,
        // which is null for an unloaded (orphan) holder — e.g. after a WAL-replayed DROP INDEX
        // that removed only the catalog entry — and would segfault during commit/recovery.
        if (!index.isLoaded()) {
            // An unloaded holder is either an orphan (its catalog entry is already gone, so
            // there is nothing to maintain), or a cataloged index whose extension is not
            // loaded. For the latter, the binder refuses INSERT/DELETE/COPY and SET of indexed
            // columns on tables with cataloged-but-unloaded indexes, so user transactions can
            // only reach commit() with the orphan case, which we skip silently. WAL replay
            // bypasses the binder, but throwing during recovery would prevent the database
            // from opening at all, so the index is left stale (rebuildable) there. The check
            // below is a tripwire for future paths that bypass the binder: rows were appended
            // in step 1 and would never be indexed — fail loudly instead of silently
            // committing them.
            if (!transaction->isRecovery() && numLocalRows > 0 &&
                Catalog::Get(*context)->containsIndex(transaction, tableEntry->getTableID(),
                    index.getName())) {
                throw RuntimeException(
                    "Cannot commit index insertions for index " + index.getName() +
                    ", because it is not loaded. Please load the extension for the index first.");
            }
            continue;
        }
        if (!index.needCommitInsert()) {
            continue;
        }
        auto isVisible = index.getIndex()->isPrimary() ?
                             visible_func{[this, &latest](offset_t offset) {
                                 return holdsCommittedKey(latest, offset);
                             }} :
                             getVisibleFunc(transaction);
        UncommittedIndexInserter indexInserter{startNodeOffset, this, index.getIndex(),
            std::move(isVisible)};
        // We need to scan from local storage here because some tuples in local node groups might
        // have been deleted.
        scanIndexColumns(context, indexInserter, localNodeTable.getNodeGroups());
    }

    // 4. Clear local table.
    localTable->clear(*MemoryManager::Get(*context));
}

visible_func NodeTable::getVisibleFunc(const Transaction* transaction) const {
    return
        [this, transaction](offset_t offset_) -> bool { return isVisible(transaction, offset_); };
}

bool NodeTable::checkpoint(main::ClientContext* context, TableCatalogEntry* tableEntry,
    PageAllocator& pageAllocator, const Transaction* snapshotTxn, uint64_t epochWatermark,
    transaction_t retentionHorizon, const std::vector<transaction_t>&) {
    const auto effectiveEpoch =
        epochWatermark > 0 ? epochWatermark : changeEpoch.load(std::memory_order_acquire);
    // A group that still carries a retention horizon from an earlier pinned checkpoint is
    // re-checkpointed even when its epoch is unchanged, provided no reader is open: the
    // retained versions and update chains are then unobservable garbage and this is the
    // only reclamation pass. While readers are open the old retention still covers them
    // (the horizon never moves backward across overlapping checkpoints), so the skip stands.
    if (effectiveEpoch <= lastCheckpointedEpoch &&
        (retentionHorizon != INVALID_TRANSACTION || !nodeGroups->hasRetainedHorizon())) {
        return false;
    }
    // Build column IDs and raw pointers for checkpoint WITHOUT moving columns yet.
    // The destructive column move is deferred until after nodeGroups->checkpoint() succeeds.
    // This ensures exception safety: if checkpoint fails, columns remain in their original
    // state and a subsequent checkpoint (e.g., from Database::~Database) won't crash due to
    // an inconsistency between the columns vector and the catalog's column IDs.
    std::vector<column_id_t> columnIDs;
    std::vector<Column*> checkpointColumnPtrs;
    {
        std::unique_lock schemaLck{schemaMtx};
        for (auto& property : tableEntry->getProperties()) {
            auto columnID = tableEntry->getColumnID(property.getName());
            columnIDs.push_back(columnID);
            checkpointColumnPtrs.push_back(columns[columnID].get());
        }
    }

    NodeGroupCheckpointState state{columnIDs, std::move(checkpointColumnPtrs), pageAllocator,
        memoryManager, snapshotTxn};
    state.retentionHorizon = retentionHorizon;
    {
        // No write transaction is open during a checkpoint, and the readers that began after its
        // snapshot see everything committed, so the old secondary-index entries that no retained
        // reader needs are not written.
        std::lock_guard lck{secondaryIndexChangesMtx};
        removeStaleSecondaryIndexEntriesNoLock(context, retentionHorizon);
    }
    nodeGroups->checkpoint(*memoryManager, state);
    for (auto& index : indexes) {
        // TODO: The hash index checkpoint currently operates on live index state rather than
        // a snapshotTxn view. This is a pre-existing limitation; threading snapshotTxn through
        // the full hash-index infrastructure is deferred to a follow-up.
        index.checkpoint(context, pageAllocator, *shadowFile);
    }
    // Checkpoint succeeded. Now vacuum dropped columns and update catalog IDs.
    // Guard under schemaMtx so concurrent readers see a consistent view.
    {
        std::unique_lock schemaLck{schemaMtx};
        std::vector<std::unique_ptr<Column>> checkpointColumns;
        checkpointColumns.reserve(columnIDs.size());
        for (auto columnID : columnIDs) {
            checkpointColumns.push_back(std::move(columns[columnID]));
        }
        columns = std::move(checkpointColumns);
        if (tableEntry->vacuumColumnIDs(0 /*nextColumnID*/)) {
            context->getDatabase()->getCatalog()->incrementColumnIDsVersion();
        }
    }
    lastCheckpointedEpoch = effectiveEpoch;
    return true;
}

void NodeTable::rollbackIndexInsert(main::ClientContext* context, row_idx_t startRow,
    row_idx_t numRows_, node_group_idx_t nodeGroupIdx_) {
    const row_idx_t startNodeOffset =
        startRow + StorageUtils::getStartOffsetOfNodeGroup(nodeGroupIdx_);
    if (auto* pkIndex = tryGetPrimaryKeyIndex()) {
        RollbackIndexDeleter pkDeleter{startNodeOffset, numRows_, this, pkIndex,
            hasLocalPrimaryKey()};
        scanIndexColumns(context, pkDeleter, *nodeGroups);
    }
    for (auto& indexHolder : indexes) {
        if (!indexHolder.isLoaded() || !isArtSecondaryIndex(*indexHolder.getIndex())) {
            continue;
        }
        RollbackIndexDeleter deleter{startNodeOffset, numRows_, this, indexHolder.getIndex(),
            false /*namespacePK*/};
        scanIndexColumns(context, deleter, *nodeGroups);
    }
}

bool NodeTable::SecondaryIndexRowKeys::hasKeyOf(column_id_t columnID) const {
    return std::any_of(keys.begin(), keys.end(),
        [columnID](const auto& key) { return key.first == columnID; });
}

// Erasing a row's entries by key costs two point reads and a descent of the tree per row, a pass
// over the index a visit of every node whatever the number of rows. Measured on an INT64 index of
// 320,000 rows, the pass adds about 8 ms to a transaction; by key, 300 rows add 0.6 ms and 1,200
// rows 14 ms (a point read gets slower the more rows of its vector the transaction has updated).
// So the pass takes over from 1/1024 of the table on. Below MIN_ROWS_CLEANED_BY_PASS rows a pass
// is never worth it.
bool NodeTable::cleansByKey(uint64_t numRows) const {
    static constexpr uint64_t MIN_ROWS_CLEANED_BY_PASS = 64;
    static constexpr uint64_t TABLE_ROWS_PER_ROW_CLEANED_BY_PASS = 1024;
    return numRows < MIN_ROWS_CLEANED_BY_PASS ||
           numRows <= nodeGroups->getNumTotalRows() / TABLE_ROWS_PER_ROW_CLEANED_BY_PASS;
}

ArtKey NodeTable::readIndexKey(Transaction* transaction, column_id_t columnID,
    offset_t offset) const {
    // A row that a rolled-back COPY appended is gone.
    if (offset >= nodeGroups->getNumTotalRows() || !isVisible(transaction, offset)) {
        return ArtKey{};
    }
    ValueVector nodeIDVector(LogicalType::INTERNAL_ID());
    auto dataChunk = constructDataChunkForColumns({columnID});
    nodeIDVector.setState(dataChunk.state);
    dataChunk.state->setToFlat();
    dataChunk.state->getSelVectorUnsafe().setToUnfiltered(1);
    nodeIDVector.setValue<nodeID_t>(0, {offset, tableID});
    auto& keyVector = dataChunk.getValueVectorMutable(0);
    NodeTableScanState scanState(&nodeIDVector, {&keyVector}, dataChunk.state);
    scanState.setToTable(transaction, const_cast<NodeTable*>(this), {columnID}, {});
    initScanState(transaction, scanState, tableID, offset);
    if (!lookup(transaction, scanState)) {
        return ArtKey{};
    }
    return ArtKey::encode(&keyVector, 0);
}

// SET and DELETE of a committed row leave its ART secondary-index entries in place and SET adds
// one for the new value, so a snapshot that predates the change still finds the row by its old
// value; a lookup re-checks the value it finds against its own snapshot. The first change of a
// write transaction registers a commit and a rollback callback, and later changes add their rows
// to the same list. Both callbacks hand the rows on to staleSecondaryIndexRows.
//
// Runs before the row is written: the key the transaction reads here for a row and column it has
// not changed before is the one of the entry the row holds from before the transaction.
void NodeTable::trackSecondaryIndexChange(Transaction* transaction, offset_t nodeOffset,
    column_id_t columnID, ArtKey newKey) {
    if (!transaction->shouldAppendToUndoBuffer()) {
        return;
    }
    const auto transactionID = transaction->getID();
    auto isFirstChange = false;
    // Returns false if the row's present key must be read first.
    const auto record = [&](ArtKey* presentKey) {
        auto& changes = secondaryIndexChanges[transactionID];
        if (changes == nullptr) {
            changes = std::make_shared<SecondaryIndexChanges>();
            isFirstChange = true;
        }
        if (!changes->keysKnown) {
            changes->rowsWithoutKeys.push_back(nodeOffset);
            return true;
        }
        auto& row = changes->rows[nodeOffset];
        if (!cleansByKey(changes->rows.size())) {
            changes->keysKnown = false;
            for (const auto& [offset, rowKeys] : changes->rows) {
                changes->rowsWithoutKeys.push_back(offset);
            }
            changes->rows.clear();
            return true;
        }
        if (!row.hasKeyOf(columnID)) {
            if (presentKey == nullptr) {
                return false;
            }
            row.keys.emplace_back(columnID, std::move(*presentKey));
        }
        if (!newKey.empty()) {
            row.keys.emplace_back(columnID, std::move(newKey));
        }
        return true;
    };
    {
        std::unique_lock lck{secondaryIndexChangesMtx};
        if (!record(nullptr)) {
            lck.unlock();
            auto presentKey = readIndexKey(transaction, columnID, nodeOffset);
            lck.lock();
            record(&presentKey);
        }
    }
    if (!isFirstChange) {
        return;
    }
    // A table of a graph catalog is only touched while that graph is alive, as the undo buffer
    // does for its records (applyIfOwnerGraphAlive).
    auto* ownerCatalog = versionRecordHandler.getOwnerCatalog();
    const auto settleIfAlive = [this, ownerCatalog](Transaction& ended, bool committed) {
        const auto settle = [&]() { settleSecondaryIndexChanges(ended, committed); };
        if (ownerCatalog == nullptr) {
            settle();
        } else if (auto* dbManager = main::DatabaseManager::Get(*ended.getClientContext())) {
            dbManager->withGraphCatalogIfAlive(ownerCatalog, settle);
        }
    };
    transaction->pushRollbackCallback(
        [settleIfAlive](Transaction& rolledBack) { settleIfAlive(rolledBack, false); });
    transaction->pushCommitCallback(
        [settleIfAlive](Transaction& committed) { settleIfAlive(committed, true); });
}

// Runs when a transaction that changed rows of an ART secondary index ends, while it is still
// open. After a commit, the snapshots that begin from its commit timestamp on see the rows' new
// values, and the older ones need the old entries. After a rollback (the undo buffer has run by
// now), the entries it added were needed by no snapshot but its own; a row of it that already
// waits for an earlier commit keeps that timestamp.
void NodeTable::settleSecondaryIndexChanges(Transaction& transaction, bool committed) {
    std::lock_guard lck{secondaryIndexChangesMtx};
    const auto changes = secondaryIndexChanges.find(transaction.getID());
    if (changes == secondaryIndexChanges.end()) {
        return;
    }
    const transaction_t staleFrom = committed ? transaction.getCommitTS() : 0;
    for (auto& [offset, rowKeys] : changes->second->rows) {
        auto& row = staleSecondaryIndexRows[offset];
        row.staleFrom = std::max(row.staleFrom, staleFrom);
        if (row.keysKnown) {
            std::move(rowKeys.keys.begin(), rowKeys.keys.end(), std::back_inserter(row.keys.keys));
        }
    }
    for (const auto offset : changes->second->rowsWithoutKeys) {
        auto& row = staleSecondaryIndexRows[offset];
        row.staleFrom = std::max(row.staleFrom, staleFrom);
        row.keysKnown = false;
        row.keys = SecondaryIndexRowKeys{};
    }
    secondaryIndexChanges.erase(changes);
    // The ending transaction is still open. If it is the only one, no snapshot needs any of the
    // old entries; otherwise those of the rows that waited for a timestamp at or below the
    // horizon (the oldest open snapshot) can go.
    const auto* transactionManager = TransactionManager::Get(*transaction.getClientContext());
    const auto horizon = transactionManager->openTransactionCount() <= 1 ?
                             INVALID_TRANSACTION :
                             transactionManager->namespaceReclaimHorizon();
    if (removeStaleSecondaryIndexEntriesNoLock(transaction.getClientContext(), horizon)) {
        setHasChanges();
    }
}

// Removes, under secondaryIndexChangesMtx, the old entries of the rows in staleSecondaryIndexRows
// that waited for a timestamp at or below `horizon`: every entry of such a row but the one for the
// value it holds in the latest committed state, all of them if it no longer exists, is deleted or
// is NULL. A row that an open write transaction changed again waits for that one to end: its
// uncommitted entry must stay. The entries are erased by the keys recorded for the rows; if the
// keys of one of them are not known, or the rows are too many (cleansByKey), a single pass over
// each index serves all rows.
bool NodeTable::removeStaleSecondaryIndexEntriesNoLock(main::ClientContext* context,
    transaction_t horizon) {
    if (staleSecondaryIndexRows.empty()) {
        return false;
    }
    std::unordered_set<offset_t> changedByOpenWriters;
    for (const auto& [transactionID, changes] : secondaryIndexChanges) {
        for (const auto& [offset, rowKeys] : changes->rows) {
            changedByOpenWriters.insert(offset);
        }
        changedByOpenWriters.insert(changes->rowsWithoutKeys.begin(),
            changes->rowsWithoutKeys.end());
    }
    std::vector<std::pair<offset_t, SecondaryIndexRowKeys>> dueRows;
    auto keysKnown = true;
    for (auto row = staleSecondaryIndexRows.begin(); row != staleSecondaryIndexRows.end();) {
        if (row->second.staleFrom > horizon || changedByOpenWriters.contains(row->first)) {
            ++row;
            continue;
        }
        keysKnown = keysKnown && row->second.keysKnown;
        dueRows.emplace_back(row->first, std::move(row->second.keys));
        row = staleSecondaryIndexRows.erase(row);
    }
    if (dueRows.empty()) {
        return false;
    }
    if (keysKnown && cleansByKey(dueRows.size())) {
        std::vector<std::pair<ArtKey, offset_t>> staleEntries;
        for (auto& indexHolder : indexes) {
            if (!indexHolder.isLoaded() || !isArtSecondaryIndex(*indexHolder.getIndex())) {
                continue;
            }
            auto* index = indexHolder.getIndex();
            staleEntries.clear();
            for (const auto& [offset, rowKeys] : dueRows) {
                // DUMMY_CHECKPOINT_TRANSACTION sees every committed version and no uncommitted
                // one.
                const auto liveKey = readIndexKey(&DUMMY_CHECKPOINT_TRANSACTION,
                    index->getIndexInfo().columnIDs[0], offset);
                // The keys of every column are tried: an entry of the row for a key it does not
                // hold is stale whichever change left it.
                for (const auto& [columnID, key] : rowKeys.keys) {
                    if (!key.empty() && key.getBytes() != liveKey.getBytes()) {
                        staleEntries.emplace_back(key, offset);
                    }
                }
            }
            index->cast<ArtPrimaryKeyIndex>().eraseEntries(staleEntries);
        }
        return true;
    }
    std::unordered_map<offset_t, ArtKey> liveKeys;
    offset_t maxOffset = 0;
    for (const auto& [offset, rowKeys] : dueRows) {
        liveKeys.emplace(offset, ArtKey{});
        maxOffset = std::max(maxOffset, offset);
    }
    const auto rows = SemiMaskUtil::createMask(maxOffset + 1);
    for (const auto& [offset, key] : liveKeys) {
        rows->mask(offset);
    }
    rows->enable();
    for (auto& indexHolder : indexes) {
        if (!indexHolder.isLoaded() || !isArtSecondaryIndex(*indexHolder.getIndex())) {
            continue;
        }
        auto* index = indexHolder.getIndex();
        for (auto& [offset, key] : liveKeys) {
            key = ArtKey{};
        }
        LiveIndexKeyCollector collector{this, index, rows.get(), liveKeys};
        // DUMMY_CHECKPOINT_TRANSACTION sees every committed version and no uncommitted one.
        scanIndexColumns(context, collector, *nodeGroups, std::nullopt,
            &DUMMY_CHECKPOINT_TRANSACTION);
        index->cast<ArtPrimaryKeyIndex>().removeStaleEntries(liveKeys);
    }
    return true;
}

// Rows of local storage get their ART secondary-index entries when the transaction commits, so
// until then the writer finds them by comparing each row's key.
void NodeTable::lookupIndexInLocalStorage(const Transaction* transaction, Index& index,
    ValueVector* keyVector, uint64_t keyPos, std::vector<offset_t>& results) const {
    if (transaction->getLocalStorage() == nullptr) {
        return;
    }
    auto* localTable = transaction->getLocalStorage()->getLocalTable(*this);
    if (localTable == nullptr) {
        return;
    }
    const auto key = ArtKey::encode(keyVector, keyPos);
    if (key.empty()) {
        return;
    }
    auto& localNodeTable = localTable->cast<LocalNodeTable>();
    LocalIndexKeyMatcher matcher{const_cast<NodeTable*>(this), &index,
        localNodeTable.getStartOffset(), key, results};
    scanIndexColumns(transaction->getClientContext(), matcher, localNodeTable.getNodeGroups(),
        std::nullopt, const_cast<Transaction*>(transaction));
}

// NOLINTNEXTLINE(readability-make-member-function-const): Semantically non-const.
void NodeTable::rollbackGroupCollectionInsert(row_idx_t numRows_) {
    nodeGroups->rollbackInsert(numRows_);
}

void NodeTable::rollbackCheckpoint() {
    for (auto& index : indexes) {
        index.rollbackCheckpoint();
    }
}

void NodeTable::finalizeCheckpoint(main::ClientContext& context) {
    // Publish ONLY the primary-key index's staged checkpoint. Other indexes (e.g. extension
    // HNSW/FTS indexes) define Index::finalize for their own explicit flows with a live
    // transaction; invoking it here post-commit crashes (no active transaction), and main
    // never calls it from the checkpoint path.
    if (auto* pkIndex = tryGetPKIndex()) {
        pkIndex->finalize(&context);
    }
    if (namespacePKIndex) {
        namespacePKIndex->finalize(&context);
    }
}

void NodeTable::reclaimDroppedIndexes(PageAllocator& pageAllocator) {
    for (const auto& index : droppedIndexes) {
        index.reclaimStorage(pageAllocator);
    }
    droppedIndexes.clear();
}

void NodeTable::reclaimStorage(PageAllocator& pageAllocator) const {
    nodeGroups->reclaimStorage(pageAllocator);
    for (const auto& index : indexes) {
        index.reclaimStorage(pageAllocator);
    }
    // Also reclaim any indexes that were dropped (but not yet checkpointed) before the table
    // itself was dropped.
    for (const auto& index : droppedIndexes) {
        index.reclaimStorage(pageAllocator);
    }
}

TableStats NodeTable::getStats(const Transaction* transaction) const {
    auto stats = nodeGroups->getStats();
    if (const auto localTable = transaction->getLocalStorage()->getLocalTable(*this)) {
        const auto localStats = localTable->cast<LocalNodeTable>().getStats();
        stats.merge(localStats);
    }
    return stats;
}

bool NodeTable::isVisible(const Transaction* transaction, offset_t offset) const {
    if (transaction && transaction->isUnCommitted(*this, offset)) {
        const auto localTable = transaction->getLocalStorage()->getLocalTable(*this);
        DASSERT(localTable);
        return localTable->cast<LocalNodeTable>().isVisible(transaction, offset);
    }
    auto [nodeGroupIdx, offsetInGroup] = StorageUtils::getNodeGroupIdxAndOffsetInChunk(offset);
    if (nodeGroupIdx >= nodeGroups->getNumNodeGroups()) {
        return false;
    }
    const auto* nodeGroup = getNodeGroup(nodeGroupIdx);
    return nodeGroup->isVisible(transaction, offsetInGroup);
}

bool NodeTable::isVisibleNoLock(const Transaction* transaction, offset_t offset) const {
    if (offset == INVALID_OFFSET) {
        throw RuntimeException(
            "Index contains an invalid node offset. Please drop and rebuild the index.");
    }
    if (transaction && transaction->isUnCommitted(*this, offset)) {
        const auto localTable = transaction->getLocalStorage()->getLocalTable(*this);
        DASSERT(localTable);
        return localTable->cast<LocalNodeTable>().isVisible(transaction, offset);
    }
    return isCommittedVisibleNoLock(transaction, offset);
}

// An offset that a committed index or a scan of the committed node groups yields names a committed
// row, so it is checked there and never in local storage. Local rows take the offsets from the
// committed row count at the time the local table was created (LocalNodeTable::getStartOffset);
// with multi-writes another transaction may commit rows at those same offsets afterwards, and
// isVisibleNoLock() would then answer for this transaction's own local row instead.
bool NodeTable::isCommittedVisibleNoLock(const Transaction* transaction, offset_t offset) const {
    if (offset == INVALID_OFFSET) {
        throw RuntimeException(
            "Index contains an invalid node offset. Please drop and rebuild the index.");
    }
    auto [nodeGroupIdx, offsetInGroup] = StorageUtils::getNodeGroupIdxAndOffsetInChunk(offset);
    if (nodeGroupIdx >= nodeGroups->getNumNodeGroupsNoLock()) {
        throw RuntimeException(
            "Index contains an invalid node offset. Please drop and rebuild the index.");
    }
    const auto* nodeGroup = getNodeGroupNoLock(nodeGroupIdx);
    if (nodeGroup == nullptr || offsetInGroup >= nodeGroup->getNumRows()) {
        throw RuntimeException(
            "Index contains an invalid node offset. Please drop and rebuild the index.");
    }
    return nodeGroup->isVisibleNoLock(transaction, offsetInGroup);
}

// A committing transaction's primary-key entries are checked against the latest committed state,
// not against its snapshot: a row that another transaction committed after this one began is
// invisible to it but owns its key, so the second committer of a key must fail (first committer
// wins). `latest` sees every committed insert and delete, plus this transaction's own.
bool NodeTable::holdsCommittedKey(const Transaction& latest, offset_t offset) const {
    auto [nodeGroupIdx, offsetInGroup] = StorageUtils::getNodeGroupIdxAndOffsetInChunk(offset);
    if (nodeGroupIdx >= nodeGroups->getNumNodeGroups()) {
        return false;
    }
    return getNodeGroup(nodeGroupIdx)->isVisible(&latest, offsetInGroup);
}

PrimaryKeyIndex* NodeTable::tryGetPKIndex() const {
    const auto index = getIndex(PrimaryKeyIndex::DEFAULT_NAME);
    if (!index.has_value()) {
        for (auto& indexHolder : indexes) {
            if (!indexHolder.isLoaded()) {
                continue;
            }
            auto* loadedIndex = indexHolder.getIndex();
            if (loadedIndex->isPrimary() &&
                loadedIndex->getIndexInfo().indexType == PrimaryKeyIndex::getIndexType().typeName) {
                return &loadedIndex->cast<PrimaryKeyIndex>();
            }
        }
        return nullptr;
    }
    if (index.value()->getIndexInfo().indexType != PrimaryKeyIndex::getIndexType().typeName) {
        return nullptr;
    }
    return &index.value()->cast<PrimaryKeyIndex>();
}

Index* NodeTable::tryGetPrimaryKeyIndex() const {
    if (auto* pkIndex = tryGetPKIndex()) {
        return pkIndex;
    }
    for (auto& indexHolder : indexes) {
        if (!indexHolder.isLoaded()) {
            continue;
        }
        auto* loadedIndex = indexHolder.getIndex();
        if (loadedIndex->isPrimary()) {
            return loadedIndex;
        }
    }
    return nullptr;
}

bool NodeTable::lookupPK(const Transaction* transaction, ValueVector* keyVector, uint64_t vectorPos,
    offset_t& result) const {
    // Lookup joins on node internal IDs (e.g. fetching Person payloads for already-bound
    // `p._ID`s) resolve directly to offsets: the offset is embedded in the ID, so no
    // primary-key index probe (HASH or ART) is needed -- only table-ID, bounds and
    // visibility checks. Uncommitted rows live in local storage past the committed bound
    // (`LocalNodeTable::getStartOffset`), with visibility tracked locally.
    if (keyVector->dataType.getLogicalTypeID() == LogicalTypeID::INTERNAL_ID) {
        if (keyVector->isNull(vectorPos)) {
            return false;
        }
        const auto nodeID = keyVector->getValue<nodeID_t>(vectorPos);
        if (nodeID.tableID != tableID || nodeID.offset == INVALID_OFFSET) {
            return false;
        }
        if (transaction->getLocalStorage()) {
            if (const auto localTable = transaction->getLocalStorage()->getLocalTable(*this)) {
                auto& localNodeTable = localTable->cast<LocalNodeTable>();
                if (nodeID.offset >= localNodeTable.getStartOffset()) {
                    if (nodeID.offset >=
                        localNodeTable.getStartOffset() + localNodeTable.getNumTotalRows()) {
                        return false;
                    }
                    if (!localNodeTable.isVisible(transaction, nodeID.offset)) {
                        return false;
                    }
                    result = nodeID.offset;
                    return true;
                }
            }
        }
        if (nodeID.offset >= nodeGroups->getNumTotalRows()) {
            return false;
        }
        // Handles locally-deleted committed rows via the local-visibility branch.
        if (!isVisibleNoLock(transaction, nodeID.offset)) {
            return false;
        }
        result = nodeID.offset;
        return true;
    }
    if (transaction->getLocalStorage()) {
        if (const auto localTable = transaction->getLocalStorage()->getLocalTable(*this);
            localTable && localTable->cast<LocalNodeTable>().lookupPK(transaction, keyVector,
                              vectorPos, result)) {
            return true;
        }
    }
    if (auto* pkIndex = tryGetPrimaryKeyIndex()) {
        return pkIndex->lookupPrimaryKey(transaction, keyVector, vectorPos, result,
            [&](offset_t offset) { return isCommittedVisibleNoLock(transaction, offset); });
    }
    auto keyToLookup = keyVector->getAsValue(vectorPos);
    ColumnPredicateSet predicateSet;
    predicateSet.addPredicate(std::make_unique<ColumnConstantPredicate>(
        std::string{getColumn(pkColumnID).getName()}, ExpressionType::EQUALS, *keyToLookup));
    std::vector<ColumnPredicateSet> predicateSets;
    predicateSets.push_back(std::move(predicateSet));
    return scanPKColumn(transaction, *keyToLookup, std::move(predicateSets), result);
}

void NodeTable::enableLocalPrimaryKey() {
    if (namespacePKIndex) {
        return;
    }
    if (nodeGroups->getNumTotalRows() != 0) {
        throw RuntimeException("LOCAL primary-key mode cannot be changed on an existing table.");
    }
    for (auto it = indexes.begin(); it != indexes.end();) {
        if (it->getIndexInfo().isPrimary) {
            droppedIndexes.push_back(std::move(*it));
            it = indexes.erase(it);
        } else {
            ++it;
        }
    }
    IndexInfo info{PrimaryKeyIndex::DEFAULT_NAME, NamespacePrimaryKeyIndex::getIndexType().typeName,
        tableID, {pkColumnID}, {getColumn(pkColumnID).getDataType().getPhysicalType()}, true, true};
    auto index =
        std::make_unique<NamespacePrimaryKeyIndex>(std::move(info), storageManager, memoryManager);
    namespacePKIndex = index.get();
    indexes.emplace_back(std::move(index));
}

bool NodeTable::lookupPKInNamespace(const Transaction* transaction, ValueVector* key,
    uint64_t position, namespace_id_t namespaceID, offset_t& result) const {
    if (!hasLocalPrimaryKey()) {
        return lookupPK(transaction, key, position, result);
    }
    if (transaction->getLocalStorage()) {
        if (auto* local = transaction->getLocalStorage()->getLocalTable(*this);
            local && local->cast<LocalNodeTable>().lookupPKInNamespace(transaction, key, position,
                         namespaceID, result)) {
            return true;
        }
    }
    return namespacePKIndex->lookupNamespace(transaction, key, position, namespaceID, result,
        [&](offset_t offset) { return isCommittedVisibleNoLock(transaction, offset); });
}

bool NodeTable::lookupPKInNamespaces(const Transaction* transaction, ValueVector* key,
    uint64_t position, const NamespaceSet& scope, std::vector<offset_t>& results) const {
    if (!hasLocalPrimaryKey()) {
        offset_t offset;
        if (lookupPK(transaction, key, position, offset)) {
            results.push_back(offset);
        }
        return !results.empty();
    }
    if (transaction->getLocalStorage()) {
        if (auto* local = transaction->getLocalStorage()->getLocalTable(*this)) {
            local->cast<LocalNodeTable>().lookupPKInNamespaces(transaction, key, position, scope,
                results);
        }
    }
    return namespacePKIndex->lookupNamespaces(transaction, key, position, scope, results,
        [&](offset_t offset) { return isCommittedVisibleNoLock(transaction, offset); });
}

void NodeTable::moveNamespace(Transaction* transaction, offset_t offset,
    namespace_id_t destination) {
    if (!hasLocalPrimaryKey()) {
        return;
    }
    catalog::NamespaceReadState memberships(namespaceOwner->getNamespaces(), transaction, tableID);
    if (memberships.get(offset) == destination) {
        return;
    }
    ValueVector id(LogicalType::INTERNAL_ID());
    auto data = constructDataChunkForColumns({pkColumnID});
    id.setState(data.state);
    data.state->setToFlat();
    data.state->getSelVectorUnsafe().setToUnfiltered(1);
    id.setValue<nodeID_t>(0, {offset, tableID});
    NodeTableScanState scan(&id, {&data.getValueVectorMutable(0)}, data.state);
    scan.setToTable(transaction, this, {pkColumnID}, {});
    initScanState(transaction, scan, tableID, offset);
    if (!lookup(transaction, scan)) {
        return;
    }
    auto& key = data.getValueVectorMutable(0);
    offset_t existing;
    if (lookupPKInNamespace(transaction, &key, 0, destination, existing) && existing != offset) {
        throw RuntimeException("Duplicate LOCAL primary key in the destination namespace.");
    }
    if (transaction->isUnCommitted(*this, offset)) {
        transaction->getLocalStorage()
            ->getLocalTable(*this)
            ->cast<LocalNodeTable>()
            .insertNamespaceKey(transaction, key, offset, destination);
    } else {
        namespacePKIndex->insertNamespace(transaction, &key, 0, offset, destination,
            [&](offset_t existingOffset) {
                return isCommittedVisibleNoLock(transaction, existingOffset);
            });
    }
    setHasChanges();
}

bool NodeTable::lookupPKRange(const Transaction* transaction, ValueVector* lowerBoundVector,
    uint64_t lowerBoundPos, bool lowerInclusive, ValueVector* upperBoundVector,
    uint64_t upperBoundPos, bool upperInclusive, idx_t maxResults,
    std::vector<offset_t>& results) const {
    auto* pkIndex = tryGetPrimaryKeyIndex();
    if (pkIndex == nullptr) {
        return false;
    }
    return pkIndex->scanPrimaryKeyRange(lowerBoundVector, lowerBoundPos, lowerInclusive,
        upperBoundVector, upperBoundPos, upperInclusive, maxResults, results,
        [&](offset_t offset) { return isCommittedVisibleNoLock(transaction, offset); });
}

bool NodeTable::lookupIndexRange(const Transaction* transaction, const std::string& indexName,
    ValueVector* lowerBoundVector, uint64_t lowerBoundPos, bool lowerInclusive,
    ValueVector* upperBoundVector, uint64_t upperBoundPos, bool upperInclusive, idx_t maxResults,
    std::vector<offset_t>& results) const {
    auto index = getIndex(indexName);
    if (!index.has_value()) {
        return false;
    }
    return index.value()->scanPrimaryKeyRange(lowerBoundVector, lowerBoundPos, lowerInclusive,
        upperBoundVector, upperBoundPos, upperInclusive, maxResults, results,
        [&](offset_t offset) { return isCommittedVisibleNoLock(transaction, offset); });
}

bool NodeTable::lookupIndex(const Transaction* transaction, const std::string& indexName,
    ValueVector* keyVector, uint64_t keyPos, std::vector<offset_t>& results) const {
    auto index = getIndex(indexName);
    if (!index.has_value()) {
        return false;
    }
    index.value()->lookupAll(transaction, keyVector, keyPos, results,
        [&](offset_t offset) { return isCommittedVisibleNoLock(transaction, offset); });
    if (isArtSecondaryIndex(*index.value())) {
        lookupIndexInLocalStorage(transaction, *index.value(), keyVector, keyPos, results);
    }
    return !results.empty();
}

bool NodeTable::scanPKColumn(const Transaction* transaction, const Value& keyToLookup,
    std::vector<ColumnPredicateSet> columnPredicateSets, offset_t& result) const {
    auto dataChunk = constructDataChunkForColumns({pkColumnID});
    std::vector<ValueVector*> outVectors = {&dataChunk.getValueVectorMutable(0)};
    auto scanState =
        std::make_unique<NodeTableScanState>(nullptr, std::move(outVectors), dataChunk.state);
    scanState->source = TableScanSource::COMMITTED;
    scanState->setToTable(transaction, const_cast<NodeTable*>(this), {pkColumnID},
        std::move(columnPredicateSets));
    const auto numNodeGroups = nodeGroups->getNumNodeGroupsNoLock();
    for (node_group_idx_t nodeGroupIdx = 0; nodeGroupIdx < numNodeGroups; ++nodeGroupIdx) {
        auto* nodeGroup = nodeGroups->getNodeGroupNoLock(nodeGroupIdx);
        if (nodeGroup->getNumChunkedGroups() == 0) {
            continue;
        }
        scanState->nodeGroup = nodeGroup;
        scanState->nodeGroupIdx = nodeGroupIdx;
        nodeGroup->initializeScanState(transaction, *scanState);
        while (true) {
            const auto scanResult = nodeGroup->scan(transaction, *scanState);
            if (scanResult == NODE_GROUP_SCAN_EMPTY_RESULT) {
                break;
            }
            auto* scannedVector = scanState->outputVectors[0];
            for (idx_t i = 0; i < scannedVector->state->getSelSize(); ++i) {
                const auto pos = scannedVector->state->getSelVector()[i];
                if (scannedVector->isNull(pos)) {
                    continue;
                }
                if (!(*scannedVector->getAsValue(pos) == keyToLookup)) {
                    continue;
                }
                const auto offset = StorageUtils::getStartOffsetOfNodeGroup(nodeGroupIdx) +
                                    scanResult.startRow + pos;
                if (isCommittedVisibleNoLock(transaction, offset)) {
                    result = offset;
                    return true;
                }
            }
        }
    }
    return false;
}

void NodeTable::scanIndexColumns(main::ClientContext* context, IndexScanHelper& scanHelper,
    const NodeGroupCollection& nodeGroups_, std::optional<uint64_t> queryID,
    Transaction* transaction) const {
    if (transaction == nullptr) {
        transaction = Transaction::Get(*context);
    }
    auto dataChunk = constructDataChunkForColumns(scanHelper.index->getIndexInfo().columnIDs);
    const auto scanState = scanHelper.initScanState(transaction, dataChunk);

    const auto numNodeGroups = nodeGroups_.getNumNodeGroups();
    auto* progressBar = queryID.has_value() ? common::ProgressBar::Get(*context) : nullptr;
    if (progressBar != nullptr) {
        progressBar->addPipeline();
        progressBar->updateProgress(queryID.value(), numNodeGroups == 0 ? 1.0 : 0.01);
    }
    for (node_group_idx_t nodeGroupToScan = 0u; nodeGroupToScan < numNodeGroups;
         ++nodeGroupToScan) {
        scanState->nodeGroup = nodeGroups_.getNodeGroupNoLock(nodeGroupToScan);

        // It is possible for the node group to have no chunked groups if we are rolling back due to
        // an exception that is thrown before any chunked groups could be appended to the node group
        if (scanState->nodeGroup->getNumChunkedGroups() > 0) {
            scanState->nodeGroupIdx = nodeGroupToScan;
            scanHelper.currentNodeGroupIdx = nodeGroupToScan;
            DASSERT(scanState->nodeGroup);
            scanState->nodeGroup->initializeScanState(transaction, *scanState);
            while (true) {
                if (const auto scanResult = scanState->nodeGroup->scan(transaction, *scanState);
                    !scanHelper.processScanOutput(context, scanResult, scanState->outputVectors)) {
                    break;
                }
            }
        }
        if (progressBar != nullptr) {
            progressBar->updateProgress(queryID.value(),
                static_cast<double>(nodeGroupToScan + 1) / numNodeGroups);
        }
    }
}

void NodeTable::addIndex(std::unique_ptr<Index> index) {
    // If a holder with the same name already exists (including an unloaded orphan left by a
    // torn DROP INDEX whose catalog entry is gone), remove it before adding the new one so a
    // rebuild in place succeeds. Previously this called getIndex(), which throws
    // "Index ... not loaded yet" for an unloaded holder and made CREATE_FTS_INDEX fail on
    // the cross-set residue state.
    for (auto it = indexes.begin(); it != indexes.end(); ++it) {
        if (StringUtils::caseInsensitiveEquals(it->getName(), index->getName())) {
            if (it->isLoaded()) {
                throw RuntimeException("Index with name " + index->getName() + " already exists.");
            }
            droppedIndexes.push_back(std::move(*it));
            indexes.erase(it);
            break;
        }
    }
    indexes.push_back(IndexHolder{std::move(index)});
    setHasChanges();
}

void NodeTable::buildIndexAndAdd(main::ClientContext* context, std::unique_ptr<Index> index,
    std::optional<uint64_t> queryID) {
    if (getIndex(index->getName()).has_value()) {
        throw RuntimeException("Index with name " + index->getName() + " already exists.");
    }
    CommittedIndexInserter indexInserter{this, index.get(),
        getVisibleFunc(transaction::Transaction::Get(*context))};
    scanIndexColumns(context, indexInserter, *nodeGroups, queryID);
    indexes.push_back(IndexHolder{std::move(index)});
    setHasChanges();
}

void NodeTable::dropIndex(const std::string& name) {
    for (auto it = indexes.begin(); it != indexes.end(); ++it) {
        if (StringUtils::caseInsensitiveEquals(it->getName(), name)) {
            // Also allow dropping an unloaded (orphan) holder — e.g. after a WAL-replayed
            // DROP INDEX that removed only the catalog entry. Previously the DASSERTs here
            // (and getIndex() above) failed on such a holder, blocking DROP INDEX with
            // "Index ... not loaded yet" and trapping the cross-set residue state.
            // Retain the holder so its page range is known; the pages are reclaimed at the
            // next checkpoint (reclaimDroppedIndexes), not here, since freeing them within the
            // dropping transaction would be unsafe on rollback. (An unloaded holder owns no
            // holder-level pages — see IndexHolder::reclaimStorage.)
            droppedIndexes.push_back(std::move(*it));
            indexes.erase(it);
            setHasChanges();
            return;
        }
    }
}

std::optional<std::reference_wrapper<IndexHolder>> NodeTable::getIndexHolder(
    const std::string& name) {
    for (auto& index : indexes) {
        if (StringUtils::caseInsensitiveEquals(index.getName(), name)) {
            return index;
        }
    }
    return std::nullopt;
}

std::optional<Index*> NodeTable::getIndex(const std::string& name) const {
    for (auto& index : indexes) {
        if (StringUtils::caseInsensitiveEquals(index.getName(), name)) {
            if (index.isLoaded()) {
                return index.getIndex();
            }
            throw RuntimeException(std::format(
                "Index {} is not loaded yet. Please load the index before accessing it.", name));
        }
    }
    return std::nullopt;
}

void NodeTable::serialize(Serializer& serializer) const {
    nodeGroups->serialize(serializer);
    serializer.write<uint64_t>(indexes.size());
    for (auto i = 0u; i < indexes.size(); ++i) {
        indexes[i].serialize(serializer);
    }
}

void NodeTable::deserialize(main::ClientContext* context, StorageManager* storageManager,
    Deserializer& deSer) {
    nodeGroups->deserialize(deSer, *memoryManager);
    std::vector<IndexInfo> indexInfos;
    std::vector<length_t> storageInfoBufferSizes;
    std::vector<std::unique_ptr<uint8_t[]>> storageInfoBuffers;
    uint64_t numIndexes = 0u;
    deSer.deserializeValue<uint64_t>(numIndexes);
    indexInfos.reserve(numIndexes);
    storageInfoBufferSizes.reserve(numIndexes);
    storageInfoBuffers.reserve(numIndexes);
    for (uint64_t i = 0; i < numIndexes; ++i) {
        IndexInfo indexInfo = IndexInfo::deserialize(deSer);
        indexInfos.push_back(indexInfo);
        uint64_t storageInfoSize = 0u;
        deSer.deserializeValue<uint64_t>(storageInfoSize);
        storageInfoBufferSizes.push_back(storageInfoSize);
        auto storageInfoBuffer = std::make_unique<uint8_t[]>(storageInfoSize);
        deSer.read(storageInfoBuffer.get(), storageInfoSize);
        storageInfoBuffers.push_back(std::move(storageInfoBuffer));
    }
    indexes.clear();
    indexes.reserve(indexInfos.size());
    for (auto i = 0u; i < indexInfos.size(); ++i) {
        indexes.push_back(IndexHolder(indexInfos[i], std::move(storageInfoBuffers[i]),
            storageInfoBufferSizes[i]));
        if (indexInfos[i].isBuiltin) {
            indexes[i].load(context, storageManager);
            if (indexInfos[i].indexType == NamespacePrimaryKeyIndex::getIndexType().typeName) {
                namespacePKIndex = static_cast<NamespacePrimaryKeyIndex*>(indexes[i].getIndex());
            }
        }
    }
}

void NodeTable::applySemiMaskFilter(const TableScanState& state, row_idx_t startOffset,
    row_idx_t numRowsToScan, SelectionVector& selVector) {
    if (!state.semiMask || !state.semiMask->isEnabled()) {
        return;
    }
    auto range = state.semiMask->getRange(startOffset, startOffset + numRowsToScan);
    if (!range.allSelected) {
        applySemiMaskFilter(range.offsets, startOffset, selVector);
    }
}

void NodeTable::applySemiMaskFilter(const offset_vec_t& arr, row_idx_t startOffset,
    SelectionVector& selVector) {
    if (arr.empty()) {
        selVector.setSelSize(0);
    } else {
        auto stat = selVector.getMutableBuffer();
        sel_t numSelectedValues = 0;

        if (selVector.isUnfiltered()) {
            for (size_t j = 0; j < arr.size(); ++j) {
                auto temp = arr[j] - startOffset;
                stat[numSelectedValues++] = temp;
            }
        } else {
            auto selectedPos = selVector.getSelectedPositions();
            auto itr = selectedPos.begin();
            auto end = selectedPos.end();
            size_t i = 0;

            while (itr != end && i < arr.size()) {
                auto temp = arr[i] - startOffset;
                itr = std::lower_bound(itr, end, temp);

                if (itr == end) {
                    break;
                }

                if (*itr == temp) {
                    stat[numSelectedValues++] = temp;
                    ++itr;
                }
                ++i;
            }
        }

        selVector.setToFiltered(numSelectedValues);
    }
}

} // namespace storage
} // namespace riag
