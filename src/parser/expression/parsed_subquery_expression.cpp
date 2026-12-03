#include "parser/expression/parsed_subquery_expression.h"

#include "common/serializer/deserializer.h"
#include "common/serializer/serializer.h"

using namespace riag::common;

namespace riag {
namespace parser {

// The patterns of a subquery are serialized here, next to the only expression that stores them.

static void serializeKeyVals(Serializer& serializer, const std::vector<s_parsed_expr_pair>& vals) {
    serializer.serializeValue<uint64_t>(vals.size());
    for (auto& [key, val] : vals) {
        serializer.serializeValue(key);
        val->serialize(serializer);
    }
}

static std::vector<s_parsed_expr_pair> deserializeKeyVals(Deserializer& deserializer) {
    uint64_t size = 0;
    deserializer.deserializeValue(size);
    std::vector<s_parsed_expr_pair> result;
    for (auto i = 0u; i < size; ++i) {
        std::string key;
        deserializer.deserializeValue(key);
        result.emplace_back(std::move(key), ParsedExpression::deserialize(deserializer));
    }
    return result;
}

static void serializeHint(Serializer& serializer, const JoinHintNode& node) {
    serializer.serializeValue(node.variableName);
    serializer.serializeValue<uint64_t>(node.children.size());
    for (auto& child : node.children) {
        serializeHint(serializer, *child);
    }
}

static std::shared_ptr<JoinHintNode> deserializeHint(Deserializer& deserializer) {
    auto node = std::make_shared<JoinHintNode>();
    deserializer.deserializeValue(node->variableName);
    uint64_t size = 0;
    deserializer.deserializeValue(size);
    for (auto i = 0u; i < size; ++i) {
        node->addChild(deserializeHint(deserializer));
    }
    return node;
}

void NodePattern::serialize(Serializer& serializer) const {
    serializer.serializeValue(variableName);
    serializer.serializeVector(tableNames);
    serializeKeyVals(serializer, propertyKeyVals);
    serializer.serializeValue(namespaceSelector.has_value());
    if (namespaceSelector.has_value()) {
        serializer.serializeValue(namespaceSelector->all);
        serializer.serializeValue(namespaceSelector->global);
        serializer.serializeVector(namespaceSelector->names);
        serializer.serializeValue(namespaceSelector->parameter);
    }
}

NodePattern NodePattern::deserialize(Deserializer& deserializer) {
    std::string variableName;
    deserializer.deserializeValue(variableName);
    std::vector<std::string> tableNames;
    deserializer.deserializeVector(tableNames);
    auto propertyKeyVals = deserializeKeyVals(deserializer);
    auto result =
        NodePattern(std::move(variableName), std::move(tableNames), std::move(propertyKeyVals));
    bool hasNamespaceSelector = false;
    deserializer.deserializeValue(hasNamespaceSelector);
    if (hasNamespaceSelector) {
        NamespaceSelector selector;
        deserializer.deserializeValue(selector.all);
        deserializer.deserializeValue(selector.global);
        deserializer.deserializeVector(selector.names);
        deserializer.deserializeValue(selector.parameter);
        result.setNamespaceSelector(std::move(selector));
    }
    return result;
}

void RecursiveRelPatternInfo::serialize(Serializer& serializer) const {
    serializer.serializeValue(lowerBound);
    serializer.serializeValue(upperBound);
    serializer.serializeValue(weightPropertyName);
    serializer.serializeValue(relName);
    serializer.serializeValue(nodeName);
    serializer.serializeOptionalValue(whereExpression);
    serializer.serializeValue(hasProjection);
    serializer.serializeVectorOfPtrs(relProjectionList);
    serializer.serializeVectorOfPtrs(nodeProjectionList);
}

RecursiveRelPatternInfo RecursiveRelPatternInfo::deserialize(Deserializer& deserializer) {
    RecursiveRelPatternInfo result;
    deserializer.deserializeValue(result.lowerBound);
    deserializer.deserializeValue(result.upperBound);
    deserializer.deserializeValue(result.weightPropertyName);
    deserializer.deserializeValue(result.relName);
    deserializer.deserializeValue(result.nodeName);
    deserializer.deserializeOptionalValue(result.whereExpression);
    deserializer.deserializeValue(result.hasProjection);
    deserializer.deserializeVectorOfPtrs(result.relProjectionList);
    deserializer.deserializeVectorOfPtrs(result.nodeProjectionList);
    return result;
}

void RelPattern::serialize(Serializer& serializer) const {
    NodePattern::serialize(serializer);
    serializer.serializeValue(relType);
    serializer.serializeValue(arrowDirection);
    recursiveInfo.serialize(serializer);
}

RelPattern RelPattern::deserialize(Deserializer& deserializer) {
    auto nodePattern = NodePattern::deserialize(deserializer);
    auto relType = QueryRelType::NON_RECURSIVE;
    deserializer.deserializeValue(relType);
    auto arrowDirection = ArrowDirection::BOTH;
    deserializer.deserializeValue(arrowDirection);
    auto recursiveInfo = RecursiveRelPatternInfo::deserialize(deserializer);
    return RelPattern(std::move(nodePattern), relType, arrowDirection, std::move(recursiveInfo));
}

void PatternElementChain::serialize(Serializer& serializer) const {
    relPattern.serialize(serializer);
    nodePattern.serialize(serializer);
}

PatternElementChain PatternElementChain::deserialize(Deserializer& deserializer) {
    auto relPattern = RelPattern::deserialize(deserializer);
    auto nodePattern = NodePattern::deserialize(deserializer);
    return PatternElementChain(std::move(relPattern), std::move(nodePattern));
}

void PatternElement::serialize(Serializer& serializer) const {
    serializer.serializeValue(pathName);
    nodePattern.serialize(serializer);
    serializer.serializeValue<uint64_t>(patternElementChains.size());
    for (auto& chain : patternElementChains) {
        chain.serialize(serializer);
    }
}

PatternElement PatternElement::deserialize(Deserializer& deserializer) {
    std::string pathName;
    deserializer.deserializeValue(pathName);
    auto result = PatternElement(NodePattern::deserialize(deserializer));
    result.setPathName(std::move(pathName));
    uint64_t numChains = 0;
    deserializer.deserializeValue(numChains);
    for (auto i = 0u; i < numChains; ++i) {
        result.addPatternElementChain(PatternElementChain::deserialize(deserializer));
    }
    return result;
}

std::vector<const NodePattern*> ParsedSubqueryExpression::getNodeAndRelPatterns() const {
    std::vector<const NodePattern*> result;
    for (auto& element : patternElements) {
        result.push_back(element.getFirstNodePattern());
        for (auto i = 0u; i < element.getNumPatternElementChains(); ++i) {
            auto chain = element.getPatternElementChain(i);
            result.push_back(chain->getRelPattern());
            result.push_back(chain->getNodePattern());
        }
    }
    return result;
}

std::vector<std::string> ParsedSubqueryExpression::getPatternVariableNames() const {
    std::vector<std::string> result;
    for (auto& element : patternElements) {
        if (element.hasPathName()) {
            result.push_back(element.getPathName());
        }
    }
    for (auto pattern : getNodeAndRelPatterns()) {
        if (!pattern->getVariableName().empty()) {
            result.push_back(pattern->getVariableName());
        }
    }
    return result;
}

std::vector<std::string> ParsedSubqueryExpression::getRecursivePatternVariableNames() const {
    std::vector<std::string> result;
    for (auto& element : patternElements) {
        for (auto i = 0u; i < element.getNumPatternElementChains(); ++i) {
            auto recursiveInfo =
                element.getPatternElementChain(i)->getRelPattern()->getRecursiveInfo();
            if (!recursiveInfo->relName.empty()) {
                result.push_back(recursiveInfo->relName);
            }
            if (!recursiveInfo->nodeName.empty()) {
                result.push_back(recursiveInfo->nodeName);
            }
        }
    }
    return result;
}

std::unique_ptr<ParsedExpression> ParsedSubqueryExpression::copy() const {
    auto result = std::make_unique<ParsedSubqueryExpression>(subqueryType, rawName);
    result->alias = alias;
    result->children = copyVector(children);
    result->patternElements = copyVector(patternElements);
    if (whereClause != nullptr) {
        result->whereClause = whereClause->copy();
    }
    result->hintRoot = hintRoot;
    return result;
}

void ParsedSubqueryExpression::serializeInternal(Serializer& serializer) const {
    serializer.serializeValue(subqueryType);
    serializer.serializeValue<uint64_t>(patternElements.size());
    for (auto& element : patternElements) {
        element.serialize(serializer);
    }
    serializer.serializeOptionalValue(whereClause);
    serializer.serializeValue(hasHint());
    if (hasHint()) {
        serializeHint(serializer, *hintRoot);
    }
}

std::unique_ptr<ParsedSubqueryExpression> ParsedSubqueryExpression::deserialize(
    Deserializer& deserializer) {
    auto subqueryType = SubqueryType::EXISTS;
    deserializer.deserializeValue(subqueryType);
    // ParsedExpression::deserialize sets the alias, the raw name and the children.
    auto result = std::make_unique<ParsedSubqueryExpression>(subqueryType, std::string{});
    uint64_t numPatternElements = 0;
    deserializer.deserializeValue(numPatternElements);
    for (auto i = 0u; i < numPatternElements; ++i) {
        result->addPatternElement(PatternElement::deserialize(deserializer));
    }
    deserializer.deserializeOptionalValue(result->whereClause);
    bool hasHint = false;
    deserializer.deserializeValue(hasHint);
    if (hasHint) {
        result->setHint(deserializeHint(deserializer));
    }
    return result;
}

} // namespace parser
} // namespace riag
