#include "processor/operator/scan/scan_node_table.h"

#include "binder/expression/expression_util.h"
#include "catalog/catalog.h"
#include "catalog/namespace_catalog.h"
#include "common/file_system/virtual_file_system.h"
#include "common/roaring_mask.h"
#include "function/schema/namespace_functions.h"
#include "main/client_context.h"
#include "processor/execution_context.h"
#include "storage/buffer_manager/memory_manager.h"
#include "storage/local_storage/local_node_table.h"
#include "storage/local_storage/local_storage.h"
#include "storage/table/arrow_node_table.h"
#include "storage/table/ice_disk_node_table.h"

using namespace riag::common;
using namespace riag::storage;

namespace riag {
namespace processor {

static constexpr double MORSELS_PER_THREAD_TARGET = 8.0;

namespace {
// Namespace membership and SIP remain independent: the SIP build side may fill
// its mask after global initialization. Reads intersect the two numeric masks.
class NamespaceScanMask final : public SemiMask {
public:
    NamespaceScanMask(std::unique_ptr<SemiMask> membership, SemiMask* sip)
        : SemiMask{membership->getMaxOffset()}, membership{std::move(membership)}, sip{sip} {
        enable();
    }
    void mask(offset_t) override { UNREACHABLE_CODE; }
    void maskRange(offset_t, offset_t) override { UNREACHABLE_CODE; }
    bool isMasked(offset_t offset) override {
        return membership->isMasked(offset) && (!sip->isEnabled() || sip->isMasked(offset));
    }
    offset_vec_t range(offset_t start, offset_t end) override {
        auto result = membership->range(start, end);
        if (sip->isEnabled()) {
            std::erase_if(result, [&](auto offset) { return !sip->isMasked(offset); });
        }
        return result;
    }
    MaskRange getRange(offset_t start, offset_t end) override {
        if (const auto* mask = dynamic_cast<const Roaring32BitmapSemiMask*>(membership.get());
            mask && mask->roaring->containsRange(start, end)) {
            return sip->isEnabled() ? sip->getRange(start, end) : MaskRange{{}, true};
        }
        return {range(start, end), false};
    }
    uint64_t getNumMaskedNodes() const override {
        if (!sip->isEnabled()) {
            return membership->getNumMaskedNodes();
        }
        uint64_t count = 0;
        visit([&](offset_t) {
            ++count;
            return false;
        });
        return count;
    }
    offset_vec_t collectMaskedNodes(uint64_t size) const override {
        offset_vec_t result;
        if (size == 0) {
            return result;
        }
        result.reserve(std::min(size, membership->getNumMaskedNodes()));
        visit([&](offset_t offset) {
            result.push_back(offset);
            return result.size() == size;
        });
        return result;
    }

private:
    template<class Visitor>
    void visit(Visitor&& visitor) const {
        const auto visitBitmap = [&](const auto& bitmap) {
            for (const auto offset : bitmap) {
                if ((!sip->isEnabled() || sip->isMasked(offset)) && visitor(offset)) {
                    break;
                }
            }
        };
        if (const auto* mask32 = dynamic_cast<const Roaring32BitmapSemiMask*>(membership.get())) {
            visitBitmap(*mask32->roaring);
        } else {
            visitBitmap(*static_cast<const Roaring64BitmapSemiMask*>(membership.get())->roaring);
        }
    }
    std::unique_ptr<SemiMask> membership;
    SemiMask* sip;
};
} // namespace

void ScanNodeTableSharedState::initializeNamespace(const transaction::Transaction* transaction,
    const NamespaceSet& scope) {
    namespaceMask.reset();
    if (scope.isUnrestricted()) {
        return;
    }
    const auto* namespaces = table->getOwningCatalog()->getNamespaces();
    if (scope.contains(GLOBAL_NAMESPACE_ID)) {
        const auto* policy =
            namespaces ? namespaces->getPolicy(transaction, table->getTableID()) : nullptr;
        if (!policy || !policy->hasMembership) {
            return;
        }
    }
    auto membership = SemiMaskUtil::createMask(table->getNumTotalRows(transaction));
    if (namespaces) {
        namespaces->populateMask(transaction, table->getTableID(), scope,
            table->getNumTotalRows(transaction), *membership);
    }
    namespaceMask = std::make_unique<NamespaceScanMask>(std::move(membership), semiMask.get());
}

std::unique_ptr<TableScanState> createNodeTableScanState(NodeTable* table,
    ValueVector* nodeIDVector, const std::vector<ValueVector*>& outVectors,
    MemoryManager* memoryManager) {
    if (dynamic_cast<IceDiskNodeTable*>(table) != nullptr) {
        return std::make_unique<IceDiskNodeTableScanState>(*memoryManager, nodeIDVector, outVectors,
            nodeIDVector->state);
    }
    if (dynamic_cast<ArrowNodeTable*>(table) != nullptr) {
        return std::make_unique<ArrowNodeTableScanState>(*memoryManager, nodeIDVector, outVectors,
            nodeIDVector->state);
    }
    return std::make_unique<NodeTableScanState>(nodeIDVector, outVectors, nodeIDVector->state);
}

std::string ScanNodeTablePrintInfo::toString() const {
    std::string result = "Tables: ";
    for (auto& tableName : tableNames) {
        result += tableName;
        if (tableName != tableNames.back()) {
            result += ", ";
        }
    }
    if (!alias.empty()) {
        result += ",Alias: ";
        result += alias;
    }
    if (!properties.empty()) {
        result += ",Properties: ";
        result += binder::ExpressionUtil::toString(properties);
    }
    return result;
}

void ScanNodeTableSharedState::initialize(const transaction::Transaction* transaction,
    NodeTable* table, ScanNodeTableProgressSharedState& progressSharedState,
    main::ClientContext* context) {
    this->table = table;
    this->currentCommittedGroupIdx = 0;
    this->currentUnCommittedGroupIdx = 0;
    this->currentGroupNextRow = 0;
    this->committedMorselSize = common::INVALID_ROW_IDX;
    // This shared state is shared across cached physical plan clones (see
    // ScanNodeTable::copy), so every per-execution field must be reset here. In
    // particular numUnCommittedNodeGroups must not survive a write transaction: a later
    // read would otherwise be handed an UNCOMMITTED morsel whose local table is gone
    // riag-rename:skip-next upstream provenance
    // (see https://github.com/LadybugDB/ladybug/issues/1030).
    this->numCommittedNodeGroups = 0;
    this->numUnCommittedNodeGroups = 0;
    this->committedGroupNumRows.clear();

    // Initialize table-specific scan coordination (e.g., for IceDiskNodeTable)
    table->initializeScanCoordination(transaction);

    if (const auto iceDiskTable = dynamic_cast<IceDiskNodeTable*>(table)) {
        // For ice-disk tables, set numCommittedNodeGroups to number of row groups
        std::vector<bool> columnSkips;
        try {
            auto context = transaction->getClientContext();
            auto resolvedPath =
                common::VirtualFileSystem::resolvePath(context, iceDiskTable->getParquetFilePath());
            auto tempReader =
                std::make_unique<processor::ParquetReader>(resolvedPath, columnSkips, context);
            this->numCommittedNodeGroups = tempReader->getNumRowGroups();
        } catch (const std::exception& e) {
            this->numCommittedNodeGroups = 1;
        }
    } else if (const auto arrowTable = dynamic_cast<ArrowNodeTable*>(table)) {
        // For Arrow tables, set numCommittedNodeGroups to number of morsels
        this->numCommittedNodeGroups =
            static_cast<common::node_group_idx_t>(arrowTable->getNumScanMorsels(transaction));
    } else {
        this->numCommittedNodeGroups = table->getNumCommittedNodeGroups();
    }
    if (transaction->isWriteTransaction()) {
        if (const auto localTable = transaction->getLocalStorage()->getLocalTable(*this->table)) {
            auto& localNodeTable = localTable->cast<LocalNodeTable>();
            this->numUnCommittedNodeGroups = localNodeTable.getNumNodeGroups();
        }
    }
    // Native tables only: when the table has fewer node groups than worker threads, one
    // morsel per node group leaves downstream traversals (rel scans, extends, builds)
    // mostly serial, because those pipelines can only draw parallelism from this scan's
    // morsels. Split each node group into smaller row-range morsels instead.
    auto numMorsels = numCommittedNodeGroups;
    const auto subMorselEnabled =
        context == nullptr || context->isSubNodeGroupMorselEnabled(
                                  transaction != nullptr && transaction->isWriteTransaction());
    if (subMorselEnabled && numCommittedNodeGroups > 0 &&
        dynamic_cast<ArrowNodeTable*>(table) == nullptr &&
        dynamic_cast<IceDiskNodeTable*>(table) == nullptr) {
        const auto maxNumThreads = context != nullptr ? context->getMaxNumThreadForExec() : 1;
        if (numCommittedNodeGroups < maxNumThreads) {
            common::row_idx_t totalRows = 0;
            committedGroupNumRows.reserve(numCommittedNodeGroups);
            for (auto groupIdx = 0u; groupIdx < numCommittedNodeGroups; groupIdx++) {
                const auto numRows = table->getNumTuplesInNodeGroup(groupIdx);
                committedGroupNumRows.push_back(numRows);
                totalRows += numRows;
            }
            // Aim for enough morsels to keep all workers busy without making the per-morsel
            // setup cost dominate. Morsels are aligned to chunked group capacity boundaries.
            const auto targetNumMorsels =
                static_cast<common::row_idx_t>(maxNumThreads * MORSELS_PER_THREAD_TARGET);
            auto morselSize = (totalRows + targetNumMorsels - 1) / targetNumMorsels;
            const auto alignment = common::StorageConfig::CHUNKED_NODE_GROUP_CAPACITY;
            morselSize = (morselSize + alignment - 1) / alignment * alignment;
            this->committedMorselSize = std::max<common::row_idx_t>(morselSize, alignment);
            numMorsels = 0;
            for (auto numRows : committedGroupNumRows) {
                numMorsels +=
                    (numRows == 0) ? 0 : (numRows + committedMorselSize - 1) / committedMorselSize;
            }
            numMorsels = std::max<common::node_group_idx_t>(numMorsels, 1);
        }
    }
    progressSharedState.numMorsels += numMorsels;
}

void ScanNodeTableSharedState::nextMorsel(TableScanState& scanState,
    ScanNodeTableProgressSharedState& progressSharedState) {
    std::unique_lock lck{mtx};

    // ColumnarNodeTables handle morsel assignment internally
    // riag-rename:skip-next upstream provenance
    // TODO: icebug-disk tables https://github.com/LadybugDB/ladybug/issues/245
    if (const auto arrowTable = dynamic_cast<ArrowNodeTable*>(this->table)) {
        const auto tableSharedState = arrowTable->getTableScanSharedState();
        if (tableSharedState->getNextMorsel(static_cast<ColumnarNodeTableScanState*>(&scanState))) {
            scanState.source = TableScanSource::COMMITTED;
            progressSharedState.numMorselsScanned++;
        } else {
            scanState.source = TableScanSource::NONE;
        }

        return;
    }

    auto& nodeScanState = scanState.cast<NodeTableScanState>();
    if (currentCommittedGroupIdx < numCommittedNodeGroups) {
        nodeScanState.nodeGroupIdx = currentCommittedGroupIdx;
        progressSharedState.numMorselsScanned++;
        nodeScanState.source = TableScanSource::COMMITTED;
        if (committedMorselSize == common::INVALID_ROW_IDX) {
            // One node group per morsel.
            nodeScanState.scanStartRowInGroup = 0;
            nodeScanState.scanEndRowInGroup = common::INVALID_ROW_IDX;
            currentCommittedGroupIdx++;
        } else {
            // Sub-node-group morsel: a row range [start, start + morselSize) within the
            // current group. The last morsel of a group scans to the actual end of the
            // group, so it stays correct even if `committedGroupNumRows` is stale.
            const auto startRow = currentGroupNextRow;
            nodeScanState.scanStartRowInGroup = startRow;
            currentGroupNextRow += committedMorselSize;
            const auto numRowsInGroup = committedGroupNumRows[currentCommittedGroupIdx];
            if (currentGroupNextRow >= numRowsInGroup) {
                nodeScanState.scanEndRowInGroup = common::INVALID_ROW_IDX;
                currentCommittedGroupIdx++;
                currentGroupNextRow = 0;
            } else {
                nodeScanState.scanEndRowInGroup = startRow + committedMorselSize;
            }
        }
        return;
    }
    if (currentUnCommittedGroupIdx < numUnCommittedNodeGroups) {
        nodeScanState.nodeGroupIdx = currentUnCommittedGroupIdx++;
        nodeScanState.source = TableScanSource::UNCOMMITTED;
        nodeScanState.scanStartRowInGroup = 0;
        nodeScanState.scanEndRowInGroup = common::INVALID_ROW_IDX;
        return;
    }
    nodeScanState.source = TableScanSource::NONE;
}

table_id_map_t<SemiMask*> ScanNodeTable::getSemiMasks() const {
    table_id_map_t<SemiMask*> result;
    DASSERT(tableInfos.size() == sharedStates.size());
    for (auto i = 0u; i < sharedStates.size(); ++i) {
        result.insert({tableInfos[i].table->getTableID(), sharedStates[i]->getSemiMask()});
    }
    return result;
}

void ScanNodeTableInfo::initScanState(TableScanState& scanState,
    const std::vector<ValueVector*>& outVectors, main::ClientContext* context) {
    auto transaction = transaction::Transaction::Get(*context);
    scanState.setToTable(transaction, table, columnIDs, copyVector(columnPredicates));
    initScanStateVectors(scanState, outVectors, MemoryManager::Get(*context));
}

void ScanNodeTable::initLocalStateInternal(ResultSet* resultSet, ExecutionContext* context) {
    ScanTable::initLocalStateInternal(resultSet, context);
    nodeIDVector = resultSet->getValueVector(opInfo.nodeIDPos).get();

    currentTableIdx = 0;
    initCurrentTable(context);
}

void ScanNodeTable::initCurrentTable(ExecutionContext* context) {
    auto& currentInfo = tableInfos[currentTableIdx];
    scanState = createNodeTableScanState(currentInfo.table->ptrCast<NodeTable>(), nodeIDVector,
        outVectors, MemoryManager::Get(*context->clientContext));
    currentInfo.initScanState(*scanState, outVectors, context->clientContext);
    scanState->semiMask = sharedStates[currentTableIdx]->getEffectiveMask();
    // Call table->initScanState for IceDiskNodeTable or ArrowNodeTable
    if (dynamic_cast<IceDiskNodeTable*>(tableInfos[currentTableIdx].table) ||
        dynamic_cast<ArrowNodeTable*>(tableInfos[currentTableIdx].table)) {
        auto transaction = transaction::Transaction::Get(*context->clientContext);
        tableInfos[currentTableIdx].table->initScanState(transaction, *scanState);
    }
}

void ScanNodeTable::initGlobalStateInternal(ExecutionContext* context) {
    DASSERT(sharedStates.size() == tableInfos.size());
    // The progress state is shared across cached physical plan clones, so reset it per
    // execution (ScanNodeTableSharedState::initialize only accumulates into it).
    progressSharedState->numMorsels = 0;
    progressSharedState->numMorselsScanned = 0;
    const auto* transaction = transaction::Transaction::Get(*context->clientContext);
    for (auto i = 0u; i < tableInfos.size(); i++) {
        auto& info = tableInfos[i];
        sharedStates[i]->initialize(transaction, info.table->ptrCast<NodeTable>(),
            *progressSharedState, context->clientContext);
        if (info.namespaceScope || !info.namespaceScopeSources.empty()) {
            // A parameter's names are resolved here, for this execution's value and snapshot.
            auto scope = info.namespaceScope ? *info.namespaceScope : NamespaceSet{};
            for (const auto& source : info.namespaceScopeSources) {
                scope = scope.intersect(source->resolve(transaction));
            }
            sharedStates[i]->initializeNamespace(transaction, scope);
        }
    }
}

bool ScanNodeTable::getNextTuplesInternal(ExecutionContext* context) {
    const auto transaction = transaction::Transaction::Get(*context->clientContext);
    while (currentTableIdx < tableInfos.size()) {
        auto& info = tableInfos[currentTableIdx];
        while (info.table->scan(transaction, *scanState)) {
            const auto outputSize = scanState->outState->getSelVector().getSelSize();
            if (outputSize > 0) {
                info.castColumns();
                scanState->outState->setToUnflat();
                metrics->numOutputTuple.increase(outputSize);
                return true;
            }
        }
        sharedStates[currentTableIdx]->nextMorsel(*scanState, *progressSharedState);
        if (scanState->source == TableScanSource::NONE) {
            currentTableIdx++;
            if (currentTableIdx < tableInfos.size()) {
                initCurrentTable(context);
            }
        } else {
            info.table->initScanState(transaction, *scanState);
        }
    }
    return false;
}

double ScanNodeTable::getProgress(ExecutionContext* /*context*/) const {
    if (currentTableIdx >= tableInfos.size()) {
        return 1.0;
    }
    if (progressSharedState->numMorsels == 0) {
        return 0.0;
    }
    return static_cast<double>(progressSharedState->numMorselsScanned) /
           progressSharedState->numMorsels;
}

} // namespace processor
} // namespace riag
