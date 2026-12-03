#pragma once

#include "common/types/types.h"
#include "common/vector/value_vector.h"

using namespace riag::common;

namespace riag {
namespace function {

struct CastArrayHelper {
    static bool checkCompatibleNestedTypes(LogicalTypeID sourceTypeID, LogicalTypeID targetTypeID);

    // Whether srcType is the STRUCT that holds a UNION read back from a file (its tag field, then
    // its members) and dstType a UNION it is cast to.
    static bool isUnionSpecialCast(const LogicalType& srcType, const LogicalType& dstType);
    // The UNION such a STRUCT holds: its fields after the tag field.
    static LogicalType getUnionSpecialCastSourceType(const LogicalType& srcType);
    // For each member of the UNION srcType, the member of the UNION dstType its values go to, or
    // INVALID_STRUCT_FIELD_IDX if dstType has none.
    static std::vector<union_field_idx_t> getUnionCastTagMap(const LogicalType& srcType,
        const LogicalType& dstType);

    static bool containsListToArray(const LogicalType& srcType, const LogicalType& dstType);

    static void validateListEntry(ValueVector* inputVector, const LogicalType& resultType,
        uint64_t pos);
};

} // namespace function
} // namespace riag
