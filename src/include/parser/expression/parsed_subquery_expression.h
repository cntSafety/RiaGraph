#pragma once

#include "common/enums/subquery_type.h"
#include "parsed_expression.h"
#include "parser/query/graph_pattern/pattern_element.h"
#include "parser/query/reading_clause/join_hint.h"

namespace riag {
namespace parser {

class ParsedSubqueryExpression : public ParsedExpression {
    static constexpr common::ExpressionType type_ = common::ExpressionType::SUBQUERY;

public:
    ParsedSubqueryExpression(common::SubqueryType subqueryType, std::string rawName)
        : ParsedExpression{type_, std::move(rawName)}, subqueryType{subqueryType} {}

    common::SubqueryType getSubqueryType() const { return subqueryType; }

    void addPatternElement(PatternElement element) {
        patternElements.push_back(std::move(element));
    }
    void setPatternElements(std::vector<PatternElement> elements) {
        patternElements = std::move(elements);
    }
    const std::vector<PatternElement>& getPatternElements() const { return patternElements; }
    std::vector<PatternElement>& getPatternElementsUnsafe() { return patternElements; }
    // Every node and relationship pattern, in the order written.
    std::vector<const NodePattern*> getNodeAndRelPatterns() const;
    // The names the patterns bind: path, node and relationship variables.
    std::vector<std::string> getPatternVariableNames() const;
    // The relationship and node variables of its recursive relationships, (r, n | ...).
    std::vector<std::string> getRecursivePatternVariableNames() const;

    void setWhereClause(std::unique_ptr<ParsedExpression> expression) {
        whereClause = std::move(expression);
    }
    bool hasWhereClause() const { return whereClause != nullptr; }
    const ParsedExpression* getWhereClause() const { return whereClause.get(); }
    ParsedExpression* getWhereClauseUnsafe() { return whereClause.get(); }

    void setHint(std::shared_ptr<JoinHintNode> root) { hintRoot = std::move(root); }
    bool hasHint() const { return hintRoot != nullptr; }
    std::shared_ptr<JoinHintNode> getHint() const { return hintRoot; }

    static std::unique_ptr<ParsedSubqueryExpression> deserialize(
        common::Deserializer& deserializer);

    // A lambda body is copied into its bound LambdaExpression, a macro body into the catalog and
    // out of it for every call, and a macro argument into each place the body uses it. A
    // subquery in any of them is copied with its patterns, and a macro body is serialized with
    // them. The hint is not modified after parsing, so the copy shares it.
    std::unique_ptr<ParsedExpression> copy() const override;

private:
    void serializeInternal(common::Serializer& serializer) const override;

private:
    common::SubqueryType subqueryType;
    std::vector<PatternElement> patternElements;
    std::unique_ptr<ParsedExpression> whereClause;
    std::shared_ptr<JoinHintNode> hintRoot = nullptr;
};

} // namespace parser
} // namespace riag
