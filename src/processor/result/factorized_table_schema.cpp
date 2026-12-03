#include "processor/result/factorized_table_schema.h"

#include "common/null_buffer.h"

using namespace riag::common;

namespace riag {
namespace processor {

ColumnSchema::ColumnSchema(const ColumnSchema& other) {
    isUnFlat = other.isUnFlat;
    groupID = other.groupID;
    numBytes = other.numBytes;
    alignment = other.alignment;
    mayContainNulls = other.mayContainNulls;
}

FactorizedTableSchema::FactorizedTableSchema(const FactorizedTableSchema& other) {
    for (auto i = 0u; i < other.columns.size(); ++i) {
        appendColumn(other.columns[i].copy());
    }
}

static uint32_t alignUp(uint32_t value, uint32_t alignment) {
    return (value + alignment - 1) / alignment * alignment;
}

// A column starts right after the one before it, padded only up to the alignment it asks for, and
// the tuple size is rounded up to the largest such alignment. Blocks start page-aligned, so those
// columns are aligned in every tuple. A schema whose columns ask for nothing stays packed.
void FactorizedTableSchema::appendColumn(ColumnSchema column) {
    const auto alignment = column.getAlignment();
    const auto offset = alignUp(numBytesForDataPerTuple, alignment);
    colOffsets.push_back(offset);
    numBytesForDataPerTuple = offset + column.getNumBytes();
    tupleAlignment = std::max(tupleAlignment, alignment);
    columns.push_back(std::move(column));
    numBytesForNullMapPerTuple = NullBuffer::getNumBytesForNullValues(getNumColumns());
    numBytesPerTuple =
        alignUp(numBytesForDataPerTuple + numBytesForNullMapPerTuple, tupleAlignment);
}

bool FactorizedTableSchema::operator==(const FactorizedTableSchema& other) const {
    if (columns.size() != other.columns.size()) {
        return false;
    }
    for (auto i = 0u; i < columns.size(); i++) {
        if (columns[i] != other.columns[i]) {
            return false;
        }
    }
    return numBytesForDataPerTuple == other.numBytesForDataPerTuple &&
           numBytesForNullMapPerTuple == other.numBytesForNullMapPerTuple &&
           numBytesPerTuple == other.numBytesPerTuple;
}

uint64_t FactorizedTableSchema::getNumFlatColumns() const {
    auto numFlatColumns = 0u;
    for (auto& column : columns) {
        if (column.isFlat()) {
            numFlatColumns++;
        }
    }
    return numFlatColumns;
}

uint64_t FactorizedTableSchema::getNumUnFlatColumns() const {
    auto numUnflatColumns = 0u;
    for (auto& column : columns) {
        if (!column.isFlat()) {
            numUnflatColumns++;
        }
    }
    return numUnflatColumns;
}

} // namespace processor
} // namespace riag
