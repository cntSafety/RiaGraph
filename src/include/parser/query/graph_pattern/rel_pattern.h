#pragma once

#include "common/copy_constructors.h"
#include "common/enums/query_rel_type.h"
#include "node_pattern.h"

namespace riag {
namespace parser {

enum class ArrowDirection : uint8_t { LEFT = 0, RIGHT = 1, BOTH = 2 };

struct RecursiveRelPatternInfo {
    std::string lowerBound;
    std::string upperBound;
    std::string weightPropertyName;
    std::string relName;
    std::string nodeName;
    std::unique_ptr<ParsedExpression> whereExpression = nullptr;
    bool hasProjection = false;
    parsed_expr_vector relProjectionList;
    parsed_expr_vector nodeProjectionList;

    RecursiveRelPatternInfo() = default;
    EXPLICIT_COPY_DEFAULT_MOVE(RecursiveRelPatternInfo);

    void serialize(common::Serializer& serializer) const;
    static RecursiveRelPatternInfo deserialize(common::Deserializer& deserializer);

private:
    RecursiveRelPatternInfo(const RecursiveRelPatternInfo& other)
        : lowerBound{other.lowerBound}, upperBound{other.upperBound},
          weightPropertyName{other.weightPropertyName}, relName{other.relName},
          nodeName{other.nodeName},
          whereExpression{other.whereExpression ? other.whereExpression->copy() : nullptr},
          hasProjection{other.hasProjection},
          relProjectionList{copyVector(other.relProjectionList)},
          nodeProjectionList{copyVector(other.nodeProjectionList)} {}
};

class RelPattern : public NodePattern {
public:
    RelPattern(std::string name, std::vector<std::string> tableNames, common::QueryRelType relType,
        ArrowDirection arrowDirection, std::vector<s_parsed_expr_pair> propertyKeyValPairs,
        RecursiveRelPatternInfo recursiveInfo)
        : NodePattern{std::move(name), std::move(tableNames), std::move(propertyKeyValPairs)},
          relType{relType}, arrowDirection{arrowDirection},
          recursiveInfo{std::move(recursiveInfo)} {}
    EXPLICIT_COPY_DEFAULT_MOVE(RelPattern);

    common::QueryRelType getRelType() const { return relType; }

    ArrowDirection getDirection() const { return arrowDirection; }

    const RecursiveRelPatternInfo* getRecursiveInfo() const { return &recursiveInfo; }
    RecursiveRelPatternInfo* getRecursiveInfoUnsafe() { return &recursiveInfo; }

    void serialize(common::Serializer& serializer) const;
    static RelPattern deserialize(common::Deserializer& deserializer);

private:
    RelPattern(const RelPattern& other)
        : NodePattern{other}, relType{other.relType}, arrowDirection{other.arrowDirection},
          recursiveInfo{other.recursiveInfo.copy()} {}
    RelPattern(NodePattern nodePattern, common::QueryRelType relType, ArrowDirection arrowDirection,
        RecursiveRelPatternInfo recursiveInfo)
        : NodePattern{std::move(nodePattern)}, relType{relType}, arrowDirection{arrowDirection},
          recursiveInfo{std::move(recursiveInfo)} {}

private:
    common::QueryRelType relType;
    ArrowDirection arrowDirection;
    RecursiveRelPatternInfo recursiveInfo;
};

} // namespace parser
} // namespace riag
