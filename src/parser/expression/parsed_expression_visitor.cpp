#include "parser/expression/parsed_expression_visitor.h"

#include <algorithm>

#include "catalog/catalog.h"
#include "catalog/catalog_entry/function_catalog_entry.h"
#include "common/exception/not_implemented.h"
#include "parser/expression/parsed_case_expression.h"
#include "parser/expression/parsed_function_expression.h"
#include "parser/expression/parsed_lambda_expression.h"
#include "parser/expression/parsed_subquery_expression.h"
#include "parser/expression/parsed_variable_expression.h"
#include "transaction/transaction.h"
#include <format>

using namespace riag::common;
using namespace riag::catalog;

namespace riag {
namespace parser {

void ParsedExpressionVisitor::visit(const ParsedExpression* expr) {
    visitChildren(*expr);
    visitSwitch(expr);
}

void ParsedExpressionVisitor::visitUnsafe(ParsedExpression* expr) {
    visitChildrenUnsafe(*expr);
    visitSwitchUnsafe(expr);
}

void ParsedExpressionVisitor::visitSwitch(const ParsedExpression* expr) {
    switch (expr->getExpressionType()) {
    case ExpressionType::OR:
    case ExpressionType::XOR:
    case ExpressionType::AND:
    case ExpressionType::NOT:
    case ExpressionType::EQUALS:
    case ExpressionType::NOT_EQUALS:
    case ExpressionType::GREATER_THAN:
    case ExpressionType::GREATER_THAN_EQUALS:
    case ExpressionType::LESS_THAN:
    case ExpressionType::LESS_THAN_EQUALS:
    case ExpressionType::IS_NULL:
    case ExpressionType::IS_NOT_NULL:
    case ExpressionType::FUNCTION: {
        visitFunctionExpr(expr);
    } break;
    case ExpressionType::AGGREGATE_FUNCTION: {
        visitAggFunctionExpr(expr);
    } break;
    case ExpressionType::PROPERTY: {
        visitPropertyExpr(expr);
    } break;
    case ExpressionType::LITERAL: {
        visitLiteralExpr(expr);
    } break;
    case ExpressionType::VARIABLE: {
        visitVariableExpr(expr);
    } break;
    case ExpressionType::PATH: {
        visitPathExpr(expr);
    } break;
    case ExpressionType::PATTERN: {
        visitNodeRelExpr(expr);
    } break;
    case ExpressionType::PARAMETER: {
        visitParamExpr(expr);
    } break;
    case ExpressionType::SUBQUERY: {
        visitSubqueryExpr(expr);
    } break;
    case ExpressionType::CASE_ELSE: {
        visitCaseExpr(expr);
    } break;
    case ExpressionType::GRAPH: {
        visitGraphExpr(expr);
    } break;
    case ExpressionType::LAMBDA: {
        visitLambdaExpr(expr);
    } break;
    case ExpressionType::STAR: {
        visitStar(expr);
    } break;
        // LCOV_EXCL_START
    default:
        throw NotImplementedException("ExpressionVisitor::visitSwitch");
        // LCOV_EXCL_STOP
    }
}

void ParsedExpressionVisitor::visitChildren(const ParsedExpression& expr) {
    switch (expr.getExpressionType()) {
    case ExpressionType::CASE_ELSE: {
        visitCaseChildren(expr);
    } break;
    case ExpressionType::LAMBDA: {
        auto& lambda = expr.constCast<ParsedLambdaExpression>();
        visit(lambda.getFunctionExpr());
    } break;
    case ExpressionType::SUBQUERY: {
        // The where clause of a parsed subquery is not stored as a child expression, so it must
        // be visited explicitly. Otherwise parameter expressions (or any other nested parsed
        // expressions) inside e.g. "WHERE p.id IN $posts" of a COUNT subquery are invisible to
        // visitors like ParsedParamExprCollector.
        // The same holds for the expressions in its patterns: the property values of a node or
        // relationship, and the predicate and projections of a recursive relationship.
        auto& subquery = expr.constCast<ParsedSubqueryExpression>();
        for (auto& element : subquery.getPatternElements()) {
            visitNodePattern(*element.getFirstNodePattern());
            for (auto i = 0u; i < element.getNumPatternElementChains(); ++i) {
                auto chain = element.getPatternElementChain(i);
                visitRelPattern(*chain->getRelPattern());
                visitNodePattern(*chain->getNodePattern());
            }
        }
        if (subquery.hasWhereClause()) {
            visit(subquery.getWhereClause());
        }
        for (auto i = 0u; i < expr.getNumChildren(); ++i) {
            visit(expr.getChild(i));
        }
    } break;
    default: {
        for (auto i = 0u; i < expr.getNumChildren(); ++i) {
            visit(expr.getChild(i));
        }
    }
    }
}

void ParsedExpressionVisitor::visitNodePattern(const NodePattern& pattern) {
    for (auto& [_, value] : pattern.getPropertyKeyVals()) {
        visit(value.get());
    }
}

void ParsedExpressionVisitor::visitRelPattern(const RelPattern& pattern) {
    visitNodePattern(pattern);
    auto recursiveInfo = pattern.getRecursiveInfo();
    if (recursiveInfo->whereExpression != nullptr) {
        visit(recursiveInfo->whereExpression.get());
    }
    for (auto& projection : recursiveInfo->relProjectionList) {
        visit(projection.get());
    }
    for (auto& projection : recursiveInfo->nodeProjectionList) {
        visit(projection.get());
    }
}

void ParsedExpressionVisitor::visitChildrenUnsafe(ParsedExpression& expr) {
    switch (expr.getExpressionType()) {
    case ExpressionType::CASE_ELSE: {
        visitCaseChildrenUnsafe(expr);
    } break;
    case ExpressionType::LAMBDA: {
        visitUnsafe(expr.cast<ParsedLambdaExpression>().getFunctionExpr());
    } break;
    case ExpressionType::SUBQUERY: {
        auto& subquery = expr.cast<ParsedSubqueryExpression>();
        for (auto& element : subquery.getPatternElementsUnsafe()) {
            visitNodePatternUnsafe(*element.getFirstNodePatternUnsafe());
            for (auto i = 0u; i < element.getNumPatternElementChains(); ++i) {
                auto chain = element.getPatternElementChainUnsafe(i);
                visitRelPatternUnsafe(*chain->getRelPatternUnsafe());
                visitNodePatternUnsafe(*chain->getNodePatternUnsafe());
            }
        }
        if (subquery.hasWhereClause()) {
            visitUnsafe(subquery.getWhereClauseUnsafe());
        }
        for (auto i = 0u; i < expr.getNumChildren(); ++i) {
            visitUnsafe(expr.getChild(i));
        }
    } break;
    default: {
        for (auto i = 0u; i < expr.getNumChildren(); ++i) {
            visitUnsafe(expr.getChild(i));
        }
    }
    }
}

void ParsedExpressionVisitor::visitNodePatternUnsafe(NodePattern& pattern) {
    for (auto& [_, value] : pattern.getPropertyKeyValsUnsafe()) {
        visitUnsafe(value.get());
    }
}

void ParsedExpressionVisitor::visitRelPatternUnsafe(RelPattern& pattern) {
    visitNodePatternUnsafe(pattern);
    auto recursiveInfo = pattern.getRecursiveInfoUnsafe();
    if (recursiveInfo->whereExpression != nullptr) {
        visitUnsafe(recursiveInfo->whereExpression.get());
    }
    for (auto& projection : recursiveInfo->relProjectionList) {
        visitUnsafe(projection.get());
    }
    for (auto& projection : recursiveInfo->nodeProjectionList) {
        visitUnsafe(projection.get());
    }
}

void ParsedExpressionVisitor::visitCaseChildren(const ParsedExpression& expr) {
    auto& caseExpr = expr.constCast<ParsedCaseExpression>();
    if (caseExpr.hasCaseExpression()) {
        visit(caseExpr.getCaseExpression());
    }
    for (auto i = 0u; i < caseExpr.getNumCaseAlternative(); ++i) {
        auto alternative = caseExpr.getCaseAlternative(i);
        visit(alternative->whenExpression.get());
        visit(alternative->thenExpression.get());
    }
    if (caseExpr.hasElseExpression()) {
        visit(caseExpr.getElseExpression());
    }
}

void ParsedExpressionVisitor::visitCaseChildrenUnsafe(ParsedExpression& expr) {
    auto& caseExpr = expr.cast<ParsedCaseExpression>();
    if (caseExpr.hasCaseExpression()) {
        visitUnsafe(caseExpr.getCaseExpression());
    }
    for (auto i = 0u; i < caseExpr.getNumCaseAlternative(); ++i) {
        auto alternative = caseExpr.getCaseAlternative(i);
        visitUnsafe(alternative->whenExpression.get());
        visitUnsafe(alternative->thenExpression.get());
    }
    if (caseExpr.hasElseExpression()) {
        visitUnsafe(caseExpr.getElseExpression());
    }
}

void ReadWriteExprAnalyzer::visitFunctionExpr(const ParsedExpression* expr) {
    if (expr->getExpressionType() != ExpressionType::FUNCTION) {
        // Can be AND/OR/... which guarantees to be readonly.
        return;
    }
    auto funcName = expr->constCast<ParsedFunctionExpression>().getFunctionName();
    auto catalog = Catalog::Get(*context);
    // Assume user cannot add function with sideeffect, i.e. all non-readonly function is
    // registered when database starts.
    auto transaction = &transaction::DUMMY_TRANSACTION;
    if (!catalog->containsFunction(transaction, funcName)) {
        return;
    }
    auto entry = catalog->getFunctionEntry(transaction, funcName);
    if (entry->getType() != CatalogEntryType::SCALAR_FUNCTION_ENTRY) {
        // Can be macro function which guarantees to be readonly.
        return;
    }
    auto& funcSet = entry->constPtrCast<FunctionCatalogEntry>()->getFunctionSet();
    DASSERT(!funcSet.empty());
    if (!funcSet[0]->isReadOnly) {
        readOnly = false;
    }
}

void ParsedVariableNameCollector::visitVariableExpr(const ParsedExpression* expr) {
    names.insert(expr->constCast<ParsedVariableExpression>().getVariableName());
}

void ParsedVariableNameCollector::visitLambdaExpr(const ParsedExpression* expr) {
    for (auto& name : expr->constCast<ParsedLambdaExpression>().getVarNames()) {
        names.insert(name);
    }
}

void ParsedVariableNameCollector::visitSubqueryExpr(const ParsedExpression* expr) {
    auto& subquery = expr->constCast<ParsedSubqueryExpression>();
    for (auto& name : subquery.getPatternVariableNames()) {
        names.insert(name);
    }
    for (auto& name : subquery.getRecursivePatternVariableNames()) {
        names.insert(name);
    }
}

MacroParameterReplacer::MacroParameterReplacer(
    const std::unordered_map<std::string, ParsedExpression*>& nameToExpr)
    : nameToExpr{nameToExpr} {
    auto collector = ParsedVariableNameCollector();
    for (auto& [_, expr] : nameToExpr) {
        if (expr != nullptr) {
            collector.visit(expr);
        }
    }
    argumentVarNames = collector.getNames();
}

std::unique_ptr<ParsedExpression> MacroParameterReplacer::replace(
    std::unique_ptr<ParsedExpression> input) {
    if (nameToExpr.contains(input->getRawName())) {
        return nameToExpr.at(input->getRawName())->copy();
    }
    auto collector = ParsedVariableNameCollector();
    collector.visit(input.get());
    usedVarNames = argumentVarNames;
    usedVarNames.insert(collector.getNames().begin(), collector.getNames().end());
    visitUnsafe(input.get());
    return input;
}

// A lambda variable hides a variable of the same name of the enclosing scope in the lambda body
// (cntSafety/RiaGraph#333). An argument put into the body of such a lambda still means the
// caller's variable: with CREATE MACRO m(y) AS list_transform(l, x -> x + y), m(x) adds the
// caller's x. So a lambda variable that an argument names is renamed first, to a name used
// nowhere in the arguments and the body.
std::string MacroParameterReplacer::renameLambdaVariable(ParsedLambdaExpression& lambda,
    const std::string& name) {
    std::string newName;
    auto suffix = 0u;
    do {
        newName = std::format("{}_{}", name, ++suffix);
    } while (usedVarNames.contains(newName));
    usedVarNames.insert(newName);
    auto variable = ParsedVariableExpression(newName, newName);
    auto renaming = std::unordered_map<std::string, ParsedExpression*>{{name, &variable}};
    lambda.setFunctionExpr(
        MacroParameterReplacer(renaming).replace(lambda.getFunctionExpr()->copy()));
    return newName;
}

void MacroParameterReplacer::visitUnsafe(ParsedExpression* expr) {
    const auto numBoundNames = boundNames.size();
    switch (expr->getExpressionType()) {
    case ExpressionType::LAMBDA: {
        auto& lambda = expr->cast<ParsedLambdaExpression>();
        auto varNames = lambda.getVarNames();
        for (auto& name : varNames) {
            if (argumentVarNames.contains(name)) {
                name = renameLambdaVariable(lambda, name);
            }
            boundNames.push_back(name);
        }
        lambda.setVarNames(std::move(varNames));
    } break;
    case ExpressionType::SUBQUERY: {
        auto& subquery = expr->constCast<ParsedSubqueryExpression>();
        for (auto& name : subquery.getPatternVariableNames()) {
            boundNames.push_back(name);
        }
        // The variables of a recursive relationship (r, n | WHERE ...) are bound in its
        // predicate and projections only. Hiding them in the whole subquery is the simpler rule.
        for (auto& name : subquery.getRecursivePatternVariableNames()) {
            boundNames.push_back(name);
        }
    } break;
    default:
        break;
    }
    ParsedExpressionVisitor::visitUnsafe(expr);
    boundNames.resize(numBoundNames);
}

void MacroParameterReplacer::replaceSlot(std::unique_ptr<ParsedExpression>& slot) {
    if (slot == nullptr) {
        return;
    }
    if (auto replace = getReplace(slot->getRawName())) {
        slot = std::move(replace);
    }
}

void MacroParameterReplacer::visitSwitchUnsafe(ParsedExpression* expr) {
    switch (expr->getExpressionType()) {
    case ExpressionType::CASE_ELSE: {
        auto& caseExpr = expr->cast<ParsedCaseExpression>();
        if (caseExpr.hasCaseExpression()) {
            auto replace = getReplace(caseExpr.getCaseExpression()->getRawName());
            if (replace) {
                caseExpr.setCaseExpression(std::move(replace));
            }
        }
        for (auto i = 0u; i < caseExpr.getNumCaseAlternative(); i++) {
            auto caseAlternative = caseExpr.getCaseAlternativeUnsafe(i);
            auto whenReplace = getReplace(caseAlternative->whenExpression->getRawName());
            auto thenReplace = getReplace(caseAlternative->thenExpression->getRawName());
            if (whenReplace) {
                caseAlternative->whenExpression = std::move(whenReplace);
            }
            if (thenReplace) {
                caseAlternative->thenExpression = std::move(thenReplace);
            }
        }
        if (caseExpr.hasElseExpression()) {
            auto replace = getReplace(caseExpr.getElseExpression()->getRawName());
            if (replace) {
                caseExpr.setElseExpression(std::move(replace));
            }
        }
    } break;
    // The body of a lambda and the expressions of a subquery are not children of the
    // expression, so the default case below does not reach them (cntSafety/RiaGraph#297).
    case ExpressionType::LAMBDA: {
        auto& lambda = expr->cast<ParsedLambdaExpression>();
        if (auto replace = getReplace(lambda.getFunctionExpr()->getRawName())) {
            lambda.setFunctionExpr(std::move(replace));
        }
    } break;
    case ExpressionType::SUBQUERY: {
        auto& subquery = expr->cast<ParsedSubqueryExpression>();
        auto replaceInNode = [&](NodePattern& pattern) {
            for (auto& [_, value] : pattern.getPropertyKeyValsUnsafe()) {
                replaceSlot(value);
            }
        };
        auto replaceInRel = [&](RelPattern& pattern) {
            replaceInNode(pattern);
            auto recursiveInfo = pattern.getRecursiveInfoUnsafe();
            replaceSlot(recursiveInfo->whereExpression);
            for (auto& projection : recursiveInfo->relProjectionList) {
                replaceSlot(projection);
            }
            for (auto& projection : recursiveInfo->nodeProjectionList) {
                replaceSlot(projection);
            }
        };
        for (auto& element : subquery.getPatternElementsUnsafe()) {
            replaceInNode(*element.getFirstNodePatternUnsafe());
            for (auto i = 0u; i < element.getNumPatternElementChains(); ++i) {
                auto chain = element.getPatternElementChainUnsafe(i);
                replaceInRel(*chain->getRelPatternUnsafe());
                replaceInNode(*chain->getNodePatternUnsafe());
            }
        }
        if (subquery.hasWhereClause()) {
            if (auto replace = getReplace(subquery.getWhereClause()->getRawName())) {
                subquery.setWhereClause(std::move(replace));
            }
        }
    } break;
    default: {
        for (auto i = 0u; i < expr->getNumChildren(); ++i) {
            auto child = expr->getChild(i);
            auto replace = getReplace(child->getRawName());
            if (replace) {
                expr->setChild(i, std::move(replace));
            }
        }
    }
    }
}

std::unique_ptr<ParsedExpression> MacroParameterReplacer::getReplace(const std::string& name) {
    if (std::find(boundNames.begin(), boundNames.end(), name) != boundNames.end()) {
        return nullptr;
    }
    if (nameToExpr.contains(name)) {
        return nameToExpr.at(name)->copy();
    }
    return nullptr;
}

} // namespace parser
} // namespace riag
