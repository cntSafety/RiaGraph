#pragma once

#include "common/assert.h"
#include "parsed_expression.h"

namespace riag {
namespace parser {

class ParsedParameterExpression : public ParsedExpression {
public:
    explicit ParsedParameterExpression(std::string parameterName, std::string raw)
        : ParsedExpression{common::ExpressionType::PARAMETER, std::move(raw)},
          parameterName{std::move(parameterName)} {}

    inline std::string getParameterName() const { return parameterName; }

    static std::unique_ptr<ParsedParameterExpression> deserialize(common::Deserializer&) {
        UNREACHABLE_CODE;
    }

    // A lambda body is copied into its bound LambdaExpression, and a macro argument into each
    // place the macro body uses it, so a parameter in either is copied while binding. A parameter
    // is never serialized: the binder rejects one in a DEFAULT and in a macro body, the two
    // parsed expressions the catalog stores.
    inline std::unique_ptr<ParsedExpression> copy() const override {
        auto result = std::make_unique<ParsedParameterExpression>(parameterName, rawName);
        result->setAlias(alias);
        return result;
    }

private:
    void serializeInternal(common::Serializer&) const override { UNREACHABLE_CODE; }

private:
    std::string parameterName;
};

} // namespace parser
} // namespace riag
