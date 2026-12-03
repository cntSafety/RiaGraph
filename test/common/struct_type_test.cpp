#include <vector>

#include "common/types/types.h"
#include "gtest/gtest.h"

using namespace riag::common;

static std::vector<StructField> fieldsAa() {
    std::vector<StructField> fields;
    fields.emplace_back("a", LogicalType::INT64());
    fields.emplace_back("A", LogicalType::STRING());
    return fields;
}

static std::vector<StructField> singleField(const std::string& name) {
    std::vector<StructField> fields;
    fields.emplace_back(name, LogicalType::INT64());
    return fields;
}

// cntSafety/RiaGraph#218: STRUCT field names are map keys and are case-sensitive, as in Neo4j.
TEST(StructTypeTest, StructFieldLookupIsCaseSensitive) {
    auto type = LogicalType::STRUCT(fieldsAa());
    EXPECT_EQ(StructType::getFieldIdx(type, "a"), 0);
    EXPECT_EQ(StructType::getFieldIdx(type, "A"), 1);
    EXPECT_EQ(StructType::getFieldType(type, "A"), LogicalType::STRING());
    auto single = LogicalType::STRUCT(singleField("a"));
    EXPECT_TRUE(StructType::hasField(single, "a"));
    EXPECT_FALSE(StructType::hasField(single, "A"));
    EXPECT_EQ(StructType::getFieldIdx(single, "A"), INVALID_STRUCT_FIELD_IDX);
}

TEST(StructTypeTest, StructTypesWithFieldNamesInAnotherCaseDiffer) {
    EXPECT_NE(LogicalType::STRUCT(singleField("a")), LogicalType::STRUCT(singleField("A")));
    EXPECT_EQ(LogicalType::STRUCT(singleField("a")), LogicalType::STRUCT(singleField("a")));
}

TEST(StructTypeTest, CombiningStructsKeepsKeysInAnotherCaseApart) {
    LogicalType result;
    ASSERT_TRUE(LogicalTypeUtils::tryGetMaxLogicalType(LogicalType::STRUCT(singleField("a")),
        LogicalType::STRUCT(singleField("A")), result));
    EXPECT_EQ(result.toString(), "STRUCT(a INT64, A INT64)");
}

// NODE and REL field names are catalog property names, which bind case-insensitively; an exact
// match still wins.
TEST(StructTypeTest, NodeAndRelFieldLookupIsCaseInsensitive) {
    std::vector<LogicalType> types;
    types.push_back(LogicalType::NODE(singleField("name")));
    types.push_back(LogicalType::REL(singleField("name")));
    for (const auto& type : types) {
        EXPECT_EQ(StructType::getFieldIdx(type, "name"), 0);
        EXPECT_EQ(StructType::getFieldIdx(type, "NAME"), 0);
        EXPECT_TRUE(StructType::hasField(type, "Name"));
        EXPECT_FALSE(StructType::hasField(type, "other"));
    }
}

// cntSafety/RiaGraph#334: a UNION's members are looked up after its internal tag field, which is
// found by position only, so a member may have the tag field's name.
TEST(StructTypeTest, UnionMemberMayHaveTheTagFieldName) {
    std::vector<StructField> fields;
    fields.emplace_back(UnionType::TAG_FIELD_NAME, LogicalType::INT64());
    fields.emplace_back("s", LogicalType::STRING());
    auto type = LogicalType::UNION(std::move(fields));
    EXPECT_EQ(UnionType::getNumFields(type), 2u);
    EXPECT_EQ(UnionType::getFieldIdx(type, UnionType::TAG_FIELD_NAME), 0);
    EXPECT_EQ(UnionType::getFieldType(type, UnionType::TAG_FIELD_NAME), LogicalType::INT64());
    EXPECT_EQ(UnionType::getFieldIdx(type, "s"), 1);
    EXPECT_EQ(type.toString(), "UNION(tag INT64, s STRING)");

    auto other = LogicalType::UNION(singleField("a"));
    EXPECT_FALSE(UnionType::hasField(other, UnionType::TAG_FIELD_NAME));
    EXPECT_EQ(UnionType::getFieldIdx(other, UnionType::TAG_FIELD_NAME), INVALID_STRUCT_FIELD_IDX);
    EXPECT_TRUE(UnionType::hasField(other, "a"));
    EXPECT_FALSE(UnionType::hasField(other, "A"));
}
