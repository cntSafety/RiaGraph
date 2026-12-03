#pragma once

#include "common/enums/expression_type.h"
#include "common/serializer/deserializer.h"
#include "common/serializer/serializer.h"
#include "parsed_expression.h"

namespace riag {
namespace parser {

class ParsedLambdaExpression : public ParsedExpression {
    static constexpr const common::ExpressionType type_ = common::ExpressionType::LAMBDA;

public:
    ParsedLambdaExpression(std::vector<std::string> varNames,
        std::unique_ptr<ParsedExpression> expr, std::string rawName)
        : ParsedExpression{type_, rawName}, varNames{std::move(varNames)},
          functionExpr{std::move(expr)} {}

    std::vector<std::string> getVarNames() const { return varNames; }
    void setVarNames(std::vector<std::string> names) { varNames = std::move(names); }

    ParsedExpression* getFunctionExpr() const { return functionExpr.get(); }
    void setFunctionExpr(std::unique_ptr<ParsedExpression> expr) { functionExpr = std::move(expr); }

    // A lambda in a macro body or in a DEFAULT is stored in the catalog.
    static std::unique_ptr<ParsedLambdaExpression> deserialize(common::Deserializer& deserializer) {
        std::vector<std::string> varNames;
        deserializer.deserializeVector(varNames);
        auto functionExpr = ParsedExpression::deserialize(deserializer);
        // ParsedExpression::deserialize sets the alias, the raw name and the children.
        return std::make_unique<ParsedLambdaExpression>(std::move(varNames),
            std::move(functionExpr), std::string{});
    }

    std::unique_ptr<ParsedExpression> copy() const override {
        auto result =
            std::make_unique<ParsedLambdaExpression>(varNames, functionExpr->copy(), rawName);
        result->setAlias(alias);
        return result;
    }

private:
    void serializeInternal(common::Serializer& serializer) const override {
        serializer.serializeVector(varNames);
        functionExpr->serialize(serializer);
    }

private:
    std::vector<std::string> varNames;
    std::unique_ptr<ParsedExpression> functionExpr;
};

} // namespace parser
} // namespace riag
