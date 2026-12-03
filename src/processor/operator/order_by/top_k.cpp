#include "processor/operator/order_by/top_k.h"

#include "binder/expression/expression_util.h"
#include "common/constants.h"
#include "common/system_config.h"
#include "common/type_utils.h"
#include "function/binary_function_executor.h"
#include "function/comparison/comparison_functions.h"
#include "processor/execution_context.h"
#include "storage/buffer_manager/memory_manager.h"

using namespace riag::common;

namespace riag {
namespace processor {

std::string TopKPrintInfo::toString() const {
    std::string result = "Order By: ";
    result += binder::ExpressionUtil::toString(keys);
    result += ", Expressions: ";
    result += binder::ExpressionUtil::toString(payloads);
    result += ", Skip: ";
    result += std::to_string(skipNum);
    result += ", Limit: ";
    result += std::to_string(limitNum);
    return result;
}

TopKSortState::TopKSortState() : numTuples{0}, memoryManager{nullptr} {
    orderByLocalState = std::make_unique<SortLocalState>();
    orderBySharedState = std::make_unique<SortSharedState>();
}

void TopKSortState::init(const OrderByDataInfo& orderByDataInfo,
    storage::MemoryManager* memoryManager_) {
    this->memoryManager = memoryManager_;
    orderBySharedState->init(orderByDataInfo);
    orderByLocalState->init(orderByDataInfo, *orderBySharedState, memoryManager_);
    numTuples = 0;
}

void TopKSortState::append(const std::vector<common::ValueVector*>& keyVectors,
    const std::vector<common::ValueVector*>& payloadVectors) {
    numTuples += keyVectors[0]->state->getSelVector().getSelSize();
    orderByLocalState->append(keyVectors, payloadVectors);
}

void TopKSortState::finalize() {
    orderByLocalState->finalize(*orderBySharedState);
    auto merger = std::make_unique<KeyBlockMerger>(orderBySharedState->getPayloadTables(),
        orderBySharedState->getStrKeyColInfo(), orderBySharedState->getNumBytesPerTuple());
    auto dispatcher = std::make_unique<KeyBlockMergeTaskDispatcher>();
    dispatcher->init(memoryManager, orderBySharedState->getSortedKeyBlocks(),
        orderBySharedState->getPayloadTables(), orderBySharedState->getStrKeyColInfo(),
        orderBySharedState->getNumBytesPerTuple());
    while (!dispatcher->isDoneMerge()) {
        auto keyBlockMergeMorsel = dispatcher->getMorsel();
        merger->mergeKeyBlocks(*keyBlockMergeMorsel);
        dispatcher->doneMorsel(std::move(keyBlockMergeMorsel));
    }
}

void TopKBuffer::init(storage::MemoryManager* memoryManager_, uint64_t skipNumber,
    uint64_t limitNumber) {
    this->memoryManager = memoryManager_;
    sortState->init(*orderByDataInfo, memoryManager_);
    this->skip = skipNumber;
    this->limit = limitNumber;
    initVectors();
    initCompareFuncs();
}

void TopKBuffer::append(const std::vector<common::ValueVector*>& keyVectors,
    const std::vector<common::ValueVector*>& payloadVectors,
    const std::vector<common::DataChunkState*>& unflatPayloadStates) {
    auto originalSelState = keyVectors[0]->state->getSelVectorShared();
    if (hasBoundaryValue && !compareBoundaryValue(keyVectors)) {
        keyVectors[0]->state->setSelVector(originalSelState);
        return;
    }
    if (unflatPayloadStates.empty()) {
        sortState->append(keyVectors, payloadVectors);
    } else {
        appendPayloadRows(keyVectors, payloadVectors, unflatPayloadStates);
    }
    keyVectors[0]->state->setSelVector(originalSelState);
}

// The keys are flat and some payload groups are not: the chunk is one key value and the cross
// product of those groups in output rows. SKIP and LIMIT count output rows, so the sort state
// gets one row per output row -- kept as one row, the chunk answered LIMIT 2 with 2 x 2 rows
// and SKIP 1 skipped all of them (#248). Doing it here rather than with a flatten below the
// operator leaves one boundary check per chunk, made by the caller, and bounds the rows taken
// from a chunk: they tie on every key, so no more than skip + limit of them can be output.
void TopKBuffer::appendPayloadRows(const std::vector<common::ValueVector*>& keyVectors,
    const std::vector<common::ValueVector*>& payloadVectors,
    const std::vector<common::DataChunkState*>& unflatPayloadStates) {
    const auto numGroups = unflatPayloadStates.size();
    while (payloadRowSelVectors.size() < numGroups) {
        auto selVector = std::make_shared<SelectionVector>(DEFAULT_VECTOR_CAPACITY);
        selVector->setToFiltered(1 /* size */);
        payloadRowSelVectors.push_back(std::move(selVector));
    }
    payloadSelVectors.clear();
    for (auto* state : unflatPayloadStates) {
        if (state->getSelVector().getSelSize() == 0) {
            return;
        }
        payloadSelVectors.push_back(state->getSelVectorShared());
    }
    payloadRowCursors.assign(numGroups, 0);
    // Each group shows one row at a time, as it would above a flatten.
    for (auto i = 0u; i < numGroups; ++i) {
        (*payloadRowSelVectors[i])[0] = (*payloadSelVectors[i])[0];
        unflatPayloadStates[i]->setSelVector(payloadRowSelVectors[i]);
        unflatPayloadStates[i]->setToFlat();
    }
    const auto maxNumRows = limit > UINT64_MAX - skip ? UINT64_MAX : skip + limit;
    for (uint64_t numRows = 0; numRows < maxNumRows; ++numRows) {
        sortState->append(keyVectors, payloadVectors);
        // The next row of the cross product: advance the first group that has a row left.
        auto groupIdx = 0u;
        for (; groupIdx < numGroups; ++groupIdx) {
            auto& cursor = payloadRowCursors[groupIdx];
            cursor = cursor + 1 < payloadSelVectors[groupIdx]->getSelSize() ? cursor + 1 : 0;
            (*payloadRowSelVectors[groupIdx])[0] = (*payloadSelVectors[groupIdx])[cursor];
            if (cursor != 0) {
                break;
            }
        }
        if (groupIdx == numGroups) {
            break;
        }
    }
    for (auto i = 0u; i < numGroups; ++i) {
        unflatPayloadStates[i]->setSelVector(payloadSelVectors[i]);
        unflatPayloadStates[i]->setToUnflat();
    }
    payloadSelVectors.clear();
}

void TopKBuffer::reduce() {
    auto reduceThreshold = std::max(OrderByConfig::MIN_SIZE_TO_REDUCE,
        OrderByConstants::MIN_LIMIT_RATIO_TO_REDUCE * (limit + skip));
    if (sortState->getNumTuples() < reduceThreshold) {
        return;
    }
    sortState->finalize();
    auto newSortState = std::make_unique<TopKSortState>();
    newSortState->init(*orderByDataInfo, memoryManager);
    auto scanner = sortState->getScanner(0, skip + limit);
    while (true) {
        auto numTuplesScanned = scanner->scan(payloadVecsToScan);
        if (numTuplesScanned == 0) {
            setBoundaryValue();
            break;
        }
        newSortState->append(keyVecsToScan, payloadVecsToScan);
        std::swap(payloadVecsToScan, lastPayloadVecsToScan);
        std::swap(keyVecsToScan, lastKeyVecsToScan);
    }
    sortState = std::move(newSortState);
}

void TopKBuffer::merge(TopKBuffer* other) {
    other->finalize();
    if (other->sortState->getSharedState()->getSortedKeyBlocks()->empty()) {
        return;
    }
    auto scanner = other->sortState->getScanner(0, skip + limit);
    while (scanner->scan(payloadVecsToScan) > 0) {
        sortState->append(keyVecsToScan, payloadVecsToScan);
    }
    reduce();
}

void TopKBuffer::initVectors() {
    // Every column of a TOP_K's table is flat (PlanMapper::mapOrderBy), so reduce() and merge()
    // can move a vector of rows per scan. Flat vectors here made them move one row per scan.
    auto payloadUnflatState = std::make_shared<common::DataChunkState>();
    auto lastPayloadUnflatState = std::make_shared<common::DataChunkState>();
    payloadUnflatState->getSelVectorUnsafe().setSelSize(0);
    lastPayloadUnflatState->getSelVectorUnsafe().setSelSize(0);
    for (auto i = 0u; i < orderByDataInfo->payloadTypes.size(); i++) {
        auto type = &orderByDataInfo->payloadTypes[i];
        auto payloadVec = std::make_unique<common::ValueVector>(type->copy(), memoryManager);
        auto lastPayloadVec = std::make_unique<common::ValueVector>(type->copy(), memoryManager);
        DASSERT(orderByDataInfo->payloadTableSchema.getColumn(i)->isFlat());
        payloadVec->setState(payloadUnflatState);
        lastPayloadVec->setState(lastPayloadUnflatState);
        payloadVecsToScan.push_back(payloadVec.get());
        lastPayloadVecsToScan.push_back(lastPayloadVec.get());
        tmpVectors.push_back(std::move(payloadVec));
        tmpVectors.push_back(std::move(lastPayloadVec));
    }
    auto boundaryState = common::DataChunkState::getSingleValueDataChunkState();
    for (auto i = 0u; i < orderByDataInfo->keyTypes.size(); ++i) {
        auto type = &orderByDataInfo->keyTypes[i];
        auto boundaryVec = std::make_unique<common::ValueVector>(type->copy(), memoryManager);
        boundaryVec->setState(boundaryState);
        boundaryVecs.push_back(std::move(boundaryVec));
        auto posInPayload = orderByDataInfo->keyInPayloadPos[i];
        keyVecsToScan.push_back(payloadVecsToScan[posInPayload]);
        lastKeyVecsToScan.push_back(lastPayloadVecsToScan[posInPayload]);
    }
}

template<typename FUNC>
void TopKBuffer::getSelectComparisonFunction(common::PhysicalTypeID typeID,
    vector_select_comparison_func& selectFunc) {
    common::TypeUtils::visit(
        typeID,
        [&selectFunc]<ComparableTypes T>(
            T) { selectFunc = function::BinaryFunctionExecutor::selectComparison<T, T, FUNC>; },
        [](auto) { UNREACHABLE_CODE; });
}

void TopKBuffer::initCompareFuncs() {
    compareFuncs.reserve(orderByDataInfo->isAscOrder.size());
    equalsFuncs.reserve(orderByDataInfo->isAscOrder.size());
    vector_select_comparison_func compareFunc;
    vector_select_comparison_func equalsFunc;
    for (auto i = 0u; i < orderByDataInfo->isAscOrder.size(); i++) {
        auto physicalType = orderByDataInfo->keyTypes[i].getPhysicalType();
        // The boundary has to be compared in the order the buffer is sorted in, where NaN is the
        // largest value and equal to itself; the IEEE operators would drop rows around a NaN key.
        if (orderByDataInfo->isAscOrder[i]) {
            getSelectComparisonFunction<function::TotalOrderLessThan>(physicalType, compareFunc);
        } else {
            getSelectComparisonFunction<function::TotalOrderGreaterThan>(physicalType, compareFunc);
        }
        getSelectComparisonFunction<function::TotalOrderEquals>(physicalType, equalsFunc);
        compareFuncs.push_back(compareFunc);
        equalsFuncs.push_back(equalsFunc);
    }
}

void TopKBuffer::setBoundaryValue() {
    // Nothing was scanned (LIMIT 0): there is no last row to take a boundary from.
    if (lastKeyVecsToScan[0]->state->getSelVector().getSelSize() == 0) {
        return;
    }
    for (auto i = 0u; i < boundaryVecs.size(); i++) {
        auto boundaryVec = boundaryVecs[i].get();
        auto dstData = boundaryVec->getData() +
                       boundaryVec->getNumBytesPerValue() * boundaryVec->state->getSelVector()[0];
        auto srcVector = lastKeyVecsToScan[i];
        auto srcData =
            srcVector->getData() +
            srcVector->getNumBytesPerValue() *
                srcVector->state->getSelVector()[srcVector->state->getSelVector().getSelSize() - 1];
        boundaryVec->copyFromVectorData(dstData, srcVector, srcData);
        hasBoundaryValue = true;
    }
}

bool TopKBuffer::compareBoundaryValue(const std::vector<common::ValueVector*>& keyVectors) {
    if (keyVectors[0]->state->isFlat()) {
        return compareFlatKeys(0 /* startKeyVectorIdxToCompare */, keyVectors);
    } else {
        compareUnflatKeys(0 /* startKeyVectorIdxToCompare */, keyVectors);
        return keyVectors[0]->state->getSelVector().getSelSize() > 0;
    }
}

bool TopKBuffer::compareFlatKeys(idx_t vectorIdxToCompare, std::vector<ValueVector*> keyVectors) {
    DASSERT(!keyVectors.empty());
    // Called once per input row when the keys are flat: one vector for all of them.
    if (flatCompareSelVector == nullptr) {
        flatCompareSelVector =
            std::make_shared<common::SelectionVector>(common::DEFAULT_VECTOR_CAPACITY);
        flatCompareSelVector->setToFiltered();
    }
    auto& selVector = flatCompareSelVector;

    if (vectorIdxToCompare < keyVectors.size() - 1 &&
        equalsFuncs[vectorIdxToCompare](*keyVectors[vectorIdxToCompare],
            *boundaryVecs[vectorIdxToCompare], *selVector, nullptr /* dataPtr */)) {
        return compareFlatKeys(vectorIdxToCompare + 1, std::move(keyVectors));
    } else {
        return compareFuncs[vectorIdxToCompare](*keyVectors[vectorIdxToCompare],
            *boundaryVecs[vectorIdxToCompare], *selVector, nullptr /* dataPtr */);
    }
}

void TopKBuffer::compareUnflatKeys(idx_t vectorIdxToCompare, std::vector<ValueVector*> keyVectors) {
    auto compareSelVector =
        std::make_shared<common::SelectionVector>(common::DEFAULT_VECTOR_CAPACITY);
    compareSelVector->setToFiltered();
    compareFuncs[vectorIdxToCompare](*keyVectors[vectorIdxToCompare],
        *boundaryVecs[vectorIdxToCompare], *compareSelVector, nullptr /* dataPtr */);
    if (vectorIdxToCompare != keyVectors.size() - 1) {
        auto equalsSelVector =
            std::make_shared<common::SelectionVector>(common::DEFAULT_VECTOR_CAPACITY);
        equalsSelVector->setToFiltered();
        if (equalsFuncs[vectorIdxToCompare](*keyVectors[vectorIdxToCompare],
                *boundaryVecs[vectorIdxToCompare], *equalsSelVector, nullptr /* dataPtr */)) {
            keyVectors[vectorIdxToCompare]->state->setSelVector(equalsSelVector);
            compareUnflatKeys(vectorIdxToCompare + 1, keyVectors);
            appendSelState(compareSelVector.get(), equalsSelVector.get());
        }
    }
    keyVectors[vectorIdxToCompare]->state->setSelVector(std::move(compareSelVector));
}

void TopKBuffer::appendSelState(common::SelectionVector* selVector,
    common::SelectionVector* selVectorToAppend) {
    for (auto i = 0u; i < selVectorToAppend->getSelSize(); i++) {
        selVector->operator[](selVector->getSelSize() + i) = selVectorToAppend->operator[](i);
    }
    selVector->incrementSelSize(selVectorToAppend->getSelSize());
}

void TopKLocalState::init(const OrderByDataInfo& orderByDataInfo,
    storage::MemoryManager* memoryManager, ResultSet& /*resultSet*/, uint64_t skipNumber,
    uint64_t limitNumber) {
    buffer = std::make_unique<TopKBuffer>(orderByDataInfo);
    buffer->init(memoryManager, skipNumber, limitNumber);
}

// NOLINTNEXTLINE(readability-make-member-function-const): Semantically non-const.
void TopKLocalState::append(const std::vector<common::ValueVector*>& keyVectors,
    const std::vector<common::ValueVector*>& payloadVectors,
    const std::vector<common::DataChunkState*>& unflatPayloadStates) {
    buffer->append(keyVectors, payloadVectors, unflatPayloadStates);
    buffer->reduce();
}

void TopK::initLocalStateInternal(ResultSet* resultSet, ExecutionContext* context) {
    payloadVectors.clear();
    orderByVectors.clear();
    localState = TopKLocalState();
    localState.init(info, storage::MemoryManager::Get(*context->clientContext), *resultSet,
        skipNumber, limitNumber);
    for (auto& dataPos : info.payloadsPos) {
        payloadVectors.push_back(resultSet->getValueVector(dataPos).get());
    }
    for (auto& dataPos : info.keysPos) {
        orderByVectors.push_back(resultSet->getValueVector(dataPos).get());
    }
    unflatPayloadStates.clear();
    for (auto chunkPos : unflatPayloadChunksPos) {
        unflatPayloadStates.push_back(resultSet->dataChunks[chunkPos]->state.get());
    }
}

void TopK::initGlobalStateInternal(ExecutionContext* context) {
    sharedState->init(info, storage::MemoryManager::Get(*context->clientContext), skipNumber,
        limitNumber);
}

void TopK::executeInternal(ExecutionContext* context) {
    while (children[0]->getNextTuple(context)) {
        for (auto i = 0u; i < resultSet->multiplicity; i++) {
            localState.append(orderByVectors, payloadVectors, unflatPayloadStates);
        }
    }
    localState.finalize();
    sharedState->mergeLocalState(&localState);
}

} // namespace processor
} // namespace riag
