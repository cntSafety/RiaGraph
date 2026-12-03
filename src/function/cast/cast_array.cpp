#include "function/cast/functions/cast_array.h"

#include "common/exception/conversion.h"
#include "common/type_utils.h"
#include <format>

namespace riag {
namespace function {

bool CastArrayHelper::checkCompatibleNestedTypes(LogicalTypeID sourceTypeID,
    LogicalTypeID targetTypeID) {
    switch (sourceTypeID) {
    case LogicalTypeID::ANY: {
        return true;
    }
    case LogicalTypeID::LIST: {
        return targetTypeID == LogicalTypeID::ARRAY || targetTypeID == LogicalTypeID::LIST;
    }
    case LogicalTypeID::UNION:
    case LogicalTypeID::MAP:
    case LogicalTypeID::STRUCT: {
        return sourceTypeID == targetTypeID || targetTypeID == LogicalTypeID::UNION;
    }
    case LogicalTypeID::ARRAY: {
        return targetTypeID == LogicalTypeID::LIST || targetTypeID == LogicalTypeID::ARRAY;
    }
    default:
        return false;
    }
}

// A UNION written to a file (Parquet) is read back as the STRUCT that holds it: the tag field
// first, then the members. Such a STRUCT is recognised by its tag field (position, name and type)
// and is cast to a UNION like the UNION it holds (see getUnionCastTagMap). Requiring its members
// to match the target's exactly sent a file written from another UNION type to the cast of a plain
// value, which stored the STRUCT's text in a STRING member (cntSafety/RiaGraph#335).
bool CastArrayHelper::isUnionSpecialCast(const LogicalType& srcType, const LogicalType& dstType) {
    if (srcType.getLogicalTypeID() != LogicalTypeID::STRUCT ||
        dstType.getLogicalTypeID() != LogicalTypeID::UNION) {
        return false;
    }
    const auto& fields = StructType::getFields(srcType);
    return fields.size() > UnionType::getInternalFieldIdx(0) &&
           fields[UnionType::TAG_FIELD_IDX].getName() == UnionType::TAG_FIELD_NAME &&
           fields[UnionType::TAG_FIELD_IDX].getType().getLogicalTypeID() ==
               UnionType::TAG_FIELD_TYPE;
}

LogicalType CastArrayHelper::getUnionSpecialCastSourceType(const LogicalType& srcType) {
    const auto& fields = StructType::getFields(srcType);
    std::vector<StructField> members;
    for (auto i = UnionType::getInternalFieldIdx(0); i < fields.size(); ++i) {
        members.push_back(fields[i].copy());
    }
    return LogicalType::UNION(std::move(members));
}

// Two equal UNION types are one type, and a value keeps its member: the cast leaves the values
// where they are, as the binder does when it needs no cast at all. Otherwise each member goes to
// the target member of the same name, as in a cast between two UNION values.
std::vector<union_field_idx_t> CastArrayHelper::getUnionCastTagMap(const LogicalType& srcType,
    const LogicalType& dstType) {
    auto numFields = UnionType::getNumFields(srcType);
    std::vector<union_field_idx_t> tagMap(numFields);
    for (auto i = 0u; i < numFields; ++i) {
        tagMap[i] = srcType == dstType ?
                        i :
                        UnionType::getFieldIdx(dstType, UnionType::getFieldName(srcType, i));
    }
    return tagMap;
}

bool CastArrayHelper::containsListToArray(const LogicalType& srcType, const LogicalType& dstType) {
    auto srcTypeID = srcType.getLogicalTypeID();
    auto dstTypeID = dstType.getLogicalTypeID();

    if ((srcTypeID == LogicalTypeID::LIST || srcTypeID == LogicalTypeID::ARRAY) &&
        dstTypeID == LogicalTypeID::ARRAY) {
        return true;
    }

    if (isUnionSpecialCast(srcType, dstType)) {
        auto srcUnionType = getUnionSpecialCastSourceType(srcType);
        auto tagMap = getUnionCastTagMap(srcUnionType, dstType);
        for (auto i = 0u; i < tagMap.size(); ++i) {
            if (tagMap[i] != INVALID_STRUCT_FIELD_IDX &&
                containsListToArray(UnionType::getFieldType(srcUnionType, i),
                    UnionType::getFieldType(dstType, tagMap[i]))) {
                return true;
            }
        }
        return false;
    }

    if (srcTypeID == LogicalTypeID::UNION || dstTypeID == LogicalTypeID::UNION) {
        return false;
    }

    if (checkCompatibleNestedTypes(srcTypeID, dstTypeID)) {
        switch (srcType.getPhysicalType()) {
        case PhysicalTypeID::LIST: {
            return containsListToArray(ListType::getChildType(srcType),
                ListType::getChildType(dstType));
        }
        case PhysicalTypeID::ARRAY: {
            return containsListToArray(ArrayType::getChildType(srcType),
                ListType::getChildType(dstType));
        }
        case PhysicalTypeID::STRUCT: {
            // STRUCT fields are cast by name (see resolveNestedVector), so look at the target
            // field of the same name. A source field without one is reported by the cast itself.
            for (const auto& srcField : StructType::getFields(srcType)) {
                if (StructType::hasField(dstType, srcField.getName()) &&
                    containsListToArray(srcField.getType(),
                        StructType::getFieldType(dstType, srcField.getName()))) {
                    return true;
                }
            }
        } break;
        default:
            return false;
        }
    }
    return false;
}

void CastArrayHelper::validateListEntry(ValueVector* inputVector, const LogicalType& resultType,
    uint64_t pos) {
    if (inputVector->isNull(pos)) {
        return;
    }
    const auto& inputType = inputVector->dataType;

    switch (resultType.getPhysicalType()) {
    case PhysicalTypeID::ARRAY: {
        if (inputType.getPhysicalType() == PhysicalTypeID::LIST) {
            auto listEntry = inputVector->getValue<list_entry_t>(pos);
            if (listEntry.size != ArrayType::getNumElements(resultType)) {
                throw ConversionException{
                    std::format("Unsupported casting LIST with incorrect list entry to ARRAY. "
                                "Expected: {}, Actual: {}.",
                        ArrayType::getNumElements(resultType),
                        inputVector->getValue<list_entry_t>(pos).size)};
            }
            auto inputChildVector = ListVector::getDataVector(inputVector);
            for (auto i = listEntry.offset; i < listEntry.offset + listEntry.size; i++) {
                validateListEntry(inputChildVector, ArrayType::getChildType(resultType), i);
            }
        } else if (inputType.getPhysicalType() == PhysicalTypeID::ARRAY) {
            if (ArrayType::getNumElements(inputType) != ArrayType::getNumElements(resultType)) {
                throw ConversionException(std::format("Unsupported casting function from {} to {}.",
                    inputType.toString(), resultType.toString()));
            }
            auto listEntry = inputVector->getValue<list_entry_t>(pos);
            auto inputChildVector = ListVector::getDataVector(inputVector);
            for (auto i = listEntry.offset; i < listEntry.offset + listEntry.size; i++) {
                validateListEntry(inputChildVector, ArrayType::getChildType(resultType), i);
            }
        }
    } break;
    case PhysicalTypeID::LIST: {
        if (inputType.getPhysicalType() == PhysicalTypeID::LIST ||
            inputType.getPhysicalType() == PhysicalTypeID::ARRAY) {
            auto listEntry = inputVector->getValue<list_entry_t>(pos);
            auto inputChildVector = ListVector::getDataVector(inputVector);
            for (auto i = listEntry.offset; i < listEntry.offset + listEntry.size; i++) {
                validateListEntry(inputChildVector, ListType::getChildType(resultType), i);
            }
        }
    } break;
    case PhysicalTypeID::STRUCT: {
        if (isUnionSpecialCast(inputType, resultType)) {
            // Only the active member holds a value; an invalid tag is reported by the cast.
            auto srcUnionType = getUnionSpecialCastSourceType(inputType);
            auto tagMap = getUnionCastTagMap(srcUnionType, resultType);
            auto structEntry = inputVector->getValue<struct_entry_t>(pos);
            auto tagVector = StructVector::getFieldVector(inputVector, UnionType::TAG_FIELD_IDX);
            if (tagVector->isNull(structEntry.pos)) {
                return;
            }
            auto tag = tagVector->getValue<union_field_idx_t>(structEntry.pos);
            if (tag >= tagMap.size() || tagMap[tag] == INVALID_STRUCT_FIELD_IDX) {
                return;
            }
            validateListEntry(
                StructVector::getFieldVector(inputVector, UnionType::getInternalFieldIdx(tag))
                    .get(),
                UnionType::getFieldType(resultType, tagMap[tag]), structEntry.pos);
        } else if (inputType.getPhysicalType() == PhysicalTypeID::STRUCT) {
            // Fields are matched by name, as in the cast itself.
            auto fieldVectors = StructVector::getFieldVectors(inputVector);
            const auto& inputFields = StructType::getFields(inputType);
            auto structEntry = inputVector->getValue<struct_entry_t>(pos);
            for (auto i = 0u; i < fieldVectors.size(); i++) {
                const auto& name = inputFields[i].getName();
                if (StructType::hasField(resultType, name)) {
                    validateListEntry(fieldVectors[i].get(),
                        StructType::getFieldType(resultType, name), structEntry.pos);
                }
            }
        }
    } break;
    default: {
        return;
    }
    }
}

} // namespace function
} // namespace riag
