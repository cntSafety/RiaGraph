#include <cstring>

#include "common/constants.h"
#include "function/aggregate/base_count.h"
#include "function/aggregate/min_max.h"
#include "function/aggregate/sum.h"
#include "gtest/gtest.h"
#include "main/connection.h"
#include "main/database.h"
#include "processor/result/factorized_table.h"
#include "storage/buffer_manager/memory_manager.h"

using namespace riag;
using namespace riag::processor;

namespace {

bool isFilled(const uint8_t* data, uint64_t size, uint8_t value) {
    for (auto i = 0u; i < size; i++) {
        if (data[i] != value) {
            return false;
        }
    }
    return true;
}

bool isZero(const uint8_t* data, uint64_t size) {
    return isFilled(data, size, 0);
}

FactorizedTableSchema makeSchema() {
    FactorizedTableSchema schema;
    schema.appendColumn(ColumnSchema(false /* isUnFlat */, 0 /* groupID */, 24));
    return schema;
}

void appendFilled(FactorizedTable& table, uint64_t numTuples, uint8_t value) {
    const auto numBytesPerTuple = table.getTableSchema()->getNumBytesPerTuple();
    for (auto i = 0u; i < numTuples; i++) {
        memset(table.appendEmptyTuple(), value, numBytesPerTuple);
    }
}

} // namespace

// Flat tuple blocks are zeroed as tuples are claimed rather than when the page is taken, so a
// recycled page must still hand out zeroed tuples, before and after clear().
TEST(FactorizedTableTest, ClaimedTuplesAreZeroOnRecycledPages) {
    main::Database db(":memory:");
    main::Connection conn(&db);
    auto* mm = storage::MemoryManager::Get(*conn.getClientContext());
    {
        auto dirty = mm->allocateBuffer(false, common::TEMP_PAGE_SIZE);
        memset(dirty->getBuffer().data(), 0xAB, dirty->getBuffer().size());
    }
    FactorizedTable table(mm, makeSchema());
    const auto numBytesPerTuple = table.getTableSchema()->getNumBytesPerTuple();
    // Spans several zeroing granules within the first block.
    const auto numTuples = 3 * 4096 / numBytesPerTuple + 7;
    for (auto round = 0; round < 2; round++) {
        for (auto i = 0u; i < numTuples; i++) {
            auto* tuple = table.appendEmptyTuple();
            ASSERT_TRUE(isZero(tuple, numBytesPerTuple)) << "round " << round << " tuple " << i;
            memset(tuple, 0xCD, numBytesPerTuple);
        }
        // Grows past the next 4 KB step, so resize itself has to zero.
        const auto numResized = numTuples + 4096 / numBytesPerTuple + 5;
        table.resize(numResized);
        for (auto i = numTuples; i < numResized; i++) {
            ASSERT_TRUE(isZero(table.getTuple(i), numBytesPerTuple))
                << "round " << round << " tuple " << i;
        }
        table.clear();
    }
}

// Shrinking gives tuples back to the block. Growing again, by resize or by appending, must hand
// them out zeroed rather than with their old bytes, and keep the tuples that were not given back.
TEST(FactorizedTableTest, TuplesAreZeroAfterShrinkAndRegrow) {
    main::Database db(":memory:");
    main::Connection conn(&db);
    auto* mm = storage::MemoryManager::Get(*conn.getClientContext());
    FactorizedTable table(mm, makeSchema());
    const auto numBytesPerTuple = table.getTableSchema()->getNumBytesPerTuple();
    // Spans several zeroing granules within the first block.
    const auto numTuples = 3 * 4096 / numBytesPerTuple + 7;
    const auto numKept = 5u;
    appendFilled(table, numTuples, 0xCD);
    table.resize(numKept);
    table.resize(numTuples);
    for (auto i = numKept; i < numTuples; i++) {
        ASSERT_TRUE(isZero(table.getTuple(i), numBytesPerTuple)) << "resize, tuple " << i;
        memset(table.getTuple(i), 0xCD, numBytesPerTuple);
    }
    table.resize(numKept);
    for (auto i = numKept; i < numTuples; i++) {
        ASSERT_TRUE(isZero(table.appendEmptyTuple(), numBytesPerTuple)) << "append, tuple " << i;
    }
    for (auto i = 0u; i < numKept; i++) {
        ASSERT_TRUE(isFilled(table.getTuple(i), numBytesPerTuple, 0xCD)) << i;
    }
}

// Columns that ask for no alignment keep the packed layout: their values are read and written with
// memcpy, and padding them would only cost memory.
TEST(FactorizedTableTest, ColumnsWithoutAlignmentStayPacked) {
    FactorizedTableSchema schema;
    // BOOL, STRUCT{INT64} (one null byte, then the field), INT16, INT64.
    for (auto width : {1u, 9u, 2u, 8u}) {
        schema.appendColumn(ColumnSchema(false /* isUnFlat */, 0 /* groupID */, width));
    }
    EXPECT_EQ(schema.getColOffset(0), 0u);
    EXPECT_EQ(schema.getColOffset(1), 1u);
    EXPECT_EQ(schema.getColOffset(2), 10u);
    EXPECT_EQ(schema.getColOffset(3), 12u);
    EXPECT_EQ(schema.getNullMapOffset(), 20u);
    EXPECT_EQ(schema.getNumBytesPerTuple(), 21u);
}

// Hash aggregation keeps the aggregate states in the tuples and the aggregate functions use them in
// place, through typed pointers. A packed layout put the state of
// `MATCH (a:A) RETURN a.b, sum(a.id)` after a BOOL or STRUCT key at an odd address (#58), so the
// state columns ask for AggregateState::ALIGNMENT, and must have it in every tuple of every block.
TEST(FactorizedTableTest, AggregateStateColumnsAreAligned) {
    main::Database db(":memory:");
    main::Connection conn(&db);
    auto* mm = storage::MemoryManager::Get(*conn.getClientContext());
    constexpr auto stateAlignment = function::AggregateState::ALIGNMENT;
    static_assert(alignof(function::SumState<common::int128_t>) <= stateAlignment);
    static_assert(
        alignof(function::MinMaxFunction<common::string_t>::MinMaxState) <= stateAlignment);
    static_assert(alignof(function::BaseCountFunction::CountState) <= stateAlignment);
    // Shaped like a hash aggregate's table: a BOOL key, a STRUCT{INT64} key, an INT16 key, the
    // states, then the hash.
    FactorizedTableSchema schema;
    for (auto width : {1u, 9u, 2u}) {
        schema.appendColumn(ColumnSchema(false /* isUnFlat */, 0 /* groupID */, width));
    }
    const std::vector<uint32_t> stateSizes{
        static_cast<uint32_t>(sizeof(function::SumState<common::int128_t>)),
        static_cast<uint32_t>(sizeof(function::BaseCountFunction::CountState)),
        static_cast<uint32_t>(sizeof(function::MinMaxFunction<common::string_t>::MinMaxState))};
    for (auto size : stateSizes) {
        schema.appendColumn(
            ColumnSchema(false /* isUnFlat */, 0 /* groupID */, size, stateAlignment));
    }
    schema.appendColumn(
        ColumnSchema(false /* isUnFlat */, 0 /* groupID */, sizeof(common::hash_t)));
    // The keys stay packed; the first state is padded no more than needed and the states that
    // follow it are not padded at all (their sizes are multiples of their alignment).
    EXPECT_EQ(schema.getColOffset(2), 10u);
    EXPECT_EQ(schema.getColOffset(3), 16u);
    auto end = schema.getColOffset(3);
    for (auto i = 0u; i < stateSizes.size(); i++) {
        EXPECT_EQ(schema.getColOffset(3 + i), end) << "state " << i;
        end += stateSizes[i];
    }
    EXPECT_EQ(schema.getColOffset(6), end);
    EXPECT_EQ(schema.getNumBytesPerTuple() % stateAlignment, 0u);
    EXPECT_GE(schema.getNumBytesPerTuple(), schema.getNullMapOffset() + 1);
    // A copy keeps the layout, so tuples can be copied between the tables of one aggregation.
    EXPECT_TRUE(schema.copy() == schema);

    FactorizedTable table(mm, schema.copy());
    // Enough tuples to fill a block and start the next.
    const auto numTuples = table.getNumTuplesPerBlock() + 3;
    for (auto i = 0u; i < numTuples; i++) {
        table.appendEmptyTuple();
    }
    for (auto i = 0u; i < numTuples; i++) {
        const auto tuple = reinterpret_cast<uintptr_t>(table.getTuple(i));
        for (auto col = 3u; col < 6u; col++) {
            ASSERT_EQ((tuple + schema.getColOffset(col)) % stateAlignment, 0u)
                << "tuple " << i << " column " << col;
        }
    }
}
// Code that reads a tuple has to take the column offsets from the schema. With a padded column,
// summing the widths of the columns before an unflat one read its element count from the wrong
// offset: getTotalNumFlatTuples() and the result iterator did, and the first layout fix for #58
// crashed agg~distinct_agg.AggDistinct there.
TEST(FactorizedTableTest, UnflatColumnAfterPaddingIsReadAtItsOffset) {
    main::Database db(":memory:");
    main::Connection conn(&db);
    auto* mm = storage::MemoryManager::Get(*conn.getClientContext());
    FactorizedTableSchema schema;
    schema.appendColumn(ColumnSchema(false /* isUnFlat */, 0 /* groupID */, sizeof(bool)));
    schema.appendColumn(ColumnSchema(true /* isUnFlat */, 1 /* groupID */,
        sizeof(common::overflow_value_t), alignof(common::overflow_value_t)));
    ASSERT_EQ(schema.getColOffset(1), alignof(common::overflow_value_t));
    FactorizedTable table(mm, schema.copy());

    common::ValueVector flatVector(common::LogicalType::BOOL(), mm,
        common::DataChunkState::getSingleValueDataChunkState());
    flatVector.setValue<bool>(0, true);
    auto unflatState = std::make_shared<common::DataChunkState>(common::DEFAULT_VECTOR_CAPACITY);
    unflatState->initOriginalAndSelectedSize(3);
    common::ValueVector unflatVector(common::LogicalType::INT64(), mm, unflatState);
    for (auto i = 0u; i < 3; i++) {
        unflatVector.setValue<int64_t>(i, 10 + i);
    }
    table.append(std::vector<common::ValueVector*>{&flatVector, &unflatVector});

    EXPECT_EQ(table.getTotalNumFlatTuples(), 3u);
    std::vector<common::LogicalType> types;
    types.push_back(common::LogicalType::BOOL());
    types.push_back(common::LogicalType::INT64());
    FlatTuple tuple(types);
    FactorizedTableIterator iterator(table);
    std::vector<int64_t> values;
    while (iterator.hasNext()) {
        iterator.getNext(tuple);
        EXPECT_TRUE(tuple[0].getValue<bool>());
        values.push_back(tuple[1].getValue<int64_t>());
    }
    EXPECT_EQ(values, (std::vector<int64_t>{10, 11, 12}));
}

// Merging copies the tuples of one table's last block into the other's last block, past the part
// that block had zeroed. Later claims must neither zero over the copied tuples nor hand out dirty
// bytes.
TEST(FactorizedTableTest, ClaimsAfterMergeKeepCopiedTuples) {
    main::Database db(":memory:");
    main::Connection conn(&db);
    auto* mm = storage::MemoryManager::Get(*conn.getClientContext());
    FactorizedTable target(mm, makeSchema());
    FactorizedTable source(mm, makeSchema());
    const auto numBytesPerTuple = target.getTableSchema()->getNumBytesPerTuple();
    // The source's tuples end just short of its first 4 KB step, and the target's tuples are
    // copied after them, across that step.
    const auto numSourceTuples = (4096 - 8) / numBytesPerTuple;
    const auto numTargetTuples = 100u;
    appendFilled(target, numTargetTuples, 0xA1);
    appendFilled(source, numSourceTuples, 0xB2);
    target.merge(source);
    ASSERT_EQ(target.getNumTuples(), numSourceTuples + numTargetTuples);
    for (auto i = 0u; i < numSourceTuples; i++) {
        ASSERT_TRUE(isFilled(target.getTuple(i), numBytesPerTuple, 0xB2)) << i;
    }
    auto* appended = target.appendEmptyTuple();
    ASSERT_TRUE(isZero(appended, numBytesPerTuple));
    for (auto i = numSourceTuples; i < numSourceTuples + numTargetTuples; i++) {
        ASSERT_TRUE(isFilled(target.getTuple(i), numBytesPerTuple, 0xA1)) << i;
    }
}
