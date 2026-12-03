#include <utility>

#include "binder/binder.h"
#include "binder/expression/expression_util.h"
#include "binder/expression/lambda_expression.h"
#include "binder/expression_visitor.h"
#include "common/exception/binder.h"
#include "common/string_utils.h"
#include "parser/expression/parsed_expression_visitor.h"
#include "parser/expression/parsed_lambda_expression.h"

using namespace riag::common;
using namespace riag::parser;

namespace riag {
namespace binder {

void ExpressionBinder::bindLambdaExpression(const Expression& lambdaInput,
    Expression& lambdaExpr) const {
    ExpressionUtil::validateDataType(lambdaInput, LogicalTypeID::LIST);
    auto& listChildType = ListType::getChildType(lambdaInput.getDataType());
    auto& boundLambdaExpr = lambdaExpr.cast<LambdaExpression>();
    auto& parsedLambdaExpr =
        boundLambdaExpr.getParsedLambdaExpr()->constCast<ParsedLambdaExpression>();
    // A subquery is planned as a join below the operator that evaluates the expression holding
    // it, once per row. A lambda body is evaluated once per list element by the list function
    // itself, where no such join exists, so a subquery in it cannot be planned.
    static constexpr auto subqueryInLambdaMessage =
        "A subquery or pattern predicate inside a lambda or a list predicate is not supported. "
        "UNWIND the list and use the subquery on its elements instead.";
    auto parsedSubqueryCollector = ParsedSubqueryExprCollector();
    parsedSubqueryCollector.visit(parsedLambdaExpr.getFunctionExpr());
    if (parsedSubqueryCollector.hasSubqueryExprs()) {
        throw BinderException(subqueryInLambdaMessage);
    }
    auto prevScope = binder->saveScope();
    // A lambda variable is local to the body and hides a variable of the same name of the
    // enclosing scope there, as in Neo4j: WITH 10 AS x RETURN all(x IN [1, 2] WHERE x > 0) is
    // true, and x is 10 again after it (cntSafety/RiaGraph#333). The variables of one lambda
    // must differ from each other. The enclosing scope is restored after the body.
    const auto varNames = parsedLambdaExpr.getVarNames();
    for (auto i = 0u; i < varNames.size(); ++i) {
        const auto& varName = varNames[i];
        for (auto j = 0u; j < i; ++j) {
            if (StringUtils::caseInsensitiveEquals(varNames[j], varName)) {
                throw BinderException("Variable " + varName + " already exists.");
            }
        }
        auto variable = binder->createInvisibleVariable(varName, listChildType);
        if (binder->scope.contains(varName)) {
            binder->replaceExpressionInScope(varName, varName, std::move(variable));
        } else {
            binder->addToScope(varName, std::move(variable));
        }
    }
    // The projection does not compute aggregates inside a lambda body, so they keep their
    // structural names and read the earlier clause's column, as before.
    auto& config = binder->getExpressionBinder()->config;
    auto bindingProjectionList = std::exchange(config.bindingProjectionList, false);
    auto funcExpr =
        binder->getExpressionBinder()->bindExpression(*parsedLambdaExpr.getFunctionExpr());
    config.bindingProjectionList = bindingProjectionList;
    binder->restoreScope(std::move(prevScope));
    // A macro called in the body may expand to a subquery.
    auto subqueryCollector = SubqueryExprCollector();
    subqueryCollector.visit(funcExpr);
    if (subqueryCollector.hasSubquery()) {
        throw BinderException(subqueryInLambdaMessage);
    }
    boundLambdaExpr.cast(funcExpr->getDataType().copy());
    boundLambdaExpr.setFunctionExpr(std::move(funcExpr));
}

std::shared_ptr<Expression> ExpressionBinder::bindLambdaExpression(
    const parser::ParsedExpression& parsedExpr) const {
    auto uniqueName = getUniqueName(parsedExpr.getRawName());
    return std::make_shared<LambdaExpression>(parsedExpr.copy(), uniqueName);
}

} // namespace binder
} // namespace riag
