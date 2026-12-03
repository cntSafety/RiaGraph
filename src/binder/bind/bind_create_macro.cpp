#include "binder/binder.h"
#include "binder/bound_create_macro.h"
#include "catalog/catalog.h"
#include "common/exception/binder.h"
#include "common/string_utils.h"
#include "parser/create_macro.h"
#include "parser/expression/parsed_expression_visitor.h"
#include "parser/expression/parsed_parameter_expression.h"
#include "parser/expression/parsed_subquery_expression.h"
#include "transaction/transaction.h"
#include <format>

using namespace riag::common;
using namespace riag::parser;

namespace riag {
namespace binder {

std::unique_ptr<BoundStatement> Binder::bindCreateMacro(const Statement& statement) const {
    auto& createMacro = dynamic_cast_checked<const CreateMacro&>(statement);
    auto macroName = createMacro.getMacroName();
    StringUtils::toUpper(macroName);
    if (catalog::Catalog::Get(*clientContext)
            ->containsMacro(transaction::Transaction::Get(*clientContext), macroName)) {
        throw BinderException{std::format("Macro {} already exists.", macroName)};
    }
    // The macro body is stored in the catalog and expanded by later statements, where a
    // parameter of this one has no value. Reject it whether or not a value was supplied. Default
    // arguments are literals by the grammar.
    auto collector = ParsedParamExprCollector();
    collector.visit(createMacro.getMacroExpression());
    if (collector.hasParamExprs()) {
        auto parameterName =
            collector.getParamExprs()[0]->constCast<ParsedParameterExpression>().getParameterName();
        throw BinderException{std::format("Cannot use parameter ${} in the body of macro {}.",
            parameterName, macroName)};
    }
    // The same holds for a parameter that selects the namespaces of a pattern in a subquery.
    auto subqueryCollector = ParsedSubqueryExprCollector();
    subqueryCollector.visit(createMacro.getMacroExpression());
    for (auto subqueryExpr : subqueryCollector.getSubqueryExprs()) {
        auto& subquery = subqueryExpr->constCast<ParsedSubqueryExpression>();
        for (auto pattern : subquery.getNodeAndRelPatterns()) {
            auto& selector = pattern->getNamespaceSelector();
            if (selector.has_value() && selector->isParameter()) {
                throw BinderException{
                    std::format("Cannot use parameter ${} in the body of macro {}.",
                        selector->parameter, macroName)};
            }
        }
    }
    parser::default_macro_args defaultArgs;
    for (auto& defaultArg : createMacro.getDefaultArgs()) {
        defaultArgs.emplace_back(defaultArg.first, defaultArg.second->copy());
    }
    auto scalarMacro =
        std::make_unique<function::ScalarMacroFunction>(createMacro.getMacroExpression()->copy(),
            createMacro.getPositionalArgs(), std::move(defaultArgs));
    return std::make_unique<BoundCreateMacro>(std::move(macroName), std::move(scalarMacro));
}

} // namespace binder
} // namespace riag
