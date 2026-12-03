#include <algorithm>

#include "binder/binder.h"
#include "binder/expression/expression_util.h"
#include "binder/expression/scalar_function_expression.h"
#include "binder/query/return_with_clause/bound_return_clause.h"
#include "binder/query/return_with_clause/bound_with_clause.h"
#include "common/exception/binder.h"
#include "function/cast/vector_cast_functions.h"
#include "function/struct/vector_struct_functions.h"
#include "parser/query/regular_query.h"
#include <format>

using namespace riag::common;
using namespace riag::parser;

namespace riag {
namespace binder {

// tryGetMaxLogicalType has no rule for two different NODE, REL, path or UNION types (it throws a
// RuntimeException or ConversionException), so columns holding one are not combined and must
// match exactly, as before.
static bool containsGraphOrUnionType(const LogicalType& type) {
    switch (type.getLogicalTypeID()) {
    case LogicalTypeID::NODE:
    case LogicalTypeID::REL:
    case LogicalTypeID::RECURSIVE_REL:
    case LogicalTypeID::UNION:
        return true;
    case LogicalTypeID::LIST:
        return containsGraphOrUnionType(ListType::getChildType(type));
    case LogicalTypeID::ARRAY:
        return containsGraphOrUnionType(ArrayType::getChildType(type));
    case LogicalTypeID::STRUCT:
    case LogicalTypeID::MAP: {
        const auto& structType =
            type.getLogicalTypeID() == LogicalTypeID::MAP ? ListType::getChildType(type) : type;
        for (const auto& field : StructType::getFields(structType)) {
            if (containsGraphOrUnionType(field.getType())) {
                return true;
            }
        }
        return false;
    }
    default:
        return false;
    }
}

static BinderException unionTypeMismatch(const std::string& columnName, const LogicalType& type,
    const LogicalType& otherType) {
    return BinderException(
        std::format("Cannot combine the data types of column {} in UNION: {} and {}.", columnName,
            type.toString(), otherType.toString()));
}

// Whether the values of a column cast to the combined type of a UNION. A map that is not a
// constant is a STRUCT_PACK call, and it types a NULL value as STRING (StructPackFunctions), so
// {a: i, b: NULL} is a STRUCT(a INT64, b STRING) that does not cast implicitly to
// STRUCT(a INT64, b INT64). A list literal re-packs such a map around the cast of each value
// (ExpressionBinder::tryRepackStructLiteral). Above a RETURN the values are out of scope, but a
// field that is a NULL literal holds only NULLs, and those cast to any type
// (cntSafety/RiaGraph#321).
static bool castsToUnionColumnType(const Expression& expression, const LogicalType& targetType) {
    const auto& type = expression.getDataType();
    if (type == targetType || ExpressionUtil::isNullLiteral(expression) ||
        function::CastFunction::hasImplicitCast(type, targetType)) {
        return true;
    }
    if (type.getLogicalTypeID() != LogicalTypeID::STRUCT ||
        targetType.getLogicalTypeID() != LogicalTypeID::STRUCT ||
        expression.expressionType != ExpressionType::FUNCTION ||
        expression.constCast<ScalarFunctionExpression>().getFunction().name !=
            function::StructPackFunctions::name ||
        expression.getNumChildren() != StructType::getNumFields(type)) {
        return false;
    }
    for (auto i = 0u; i < expression.getNumChildren(); ++i) {
        const auto fieldName = StructType::getField(type, i).getName();
        if (!StructType::hasField(targetType, fieldName) ||
            !castsToUnionColumnType(*expression.getChild(i),
                StructType::getFieldType(targetType, fieldName))) {
            return false;
        }
    }
    return true;
}

// UNION combines the type of each column over its branches, the way a list literal combines its
// elements: RETURN 1 AS x UNION RETURN 1.5 AS x is a DOUBLE column, and two maps whose keys are in
// another order combine by name. A branch whose column has another type gets one more projection
// on top of its RETURN that casts that column, so every branch hands the combined types, by
// position, to the union and to the DISTINCT of a UNION. UNION used to require identical types,
// which made both examples binder errors (cntSafety/RiaGraph#219). Columns whose types do not
// combine, or that do not cast implicitly to the combined type, stay a binder error.
void Binder::combineUnionColumnTypes(std::vector<NormalizedSingleQuery>& normalizedSingleQueries) {
    if (normalizedSingleQueries.size() <= 1) {
        return;
    }
    const auto numColumns = normalizedSingleQueries[0].getStatementResult()->getColumns().size();
    for (auto i = 1u; i < normalizedSingleQueries.size(); i++) {
        if (normalizedSingleQueries[i].getStatementResult()->getColumns().size() != numColumns) {
            throw BinderException("The number of columns to union/union all must be the same.");
        }
    }
    const auto columnNames = normalizedSingleQueries[0].getStatementResult()->getColumnNames();
    std::vector<LogicalType> combinedTypes;
    combinedTypes.reserve(numColumns);
    for (auto j = 0u; j < numColumns; j++) {
        expression_vector branchColumns;
        for (const auto& query : normalizedSingleQueries) {
            branchColumns.push_back(query.getStatementResult()->getColumns()[j]);
        }
        const auto& firstType = branchColumns[0]->getDataType();
        auto other = std::find_if(branchColumns.begin(), branchColumns.end(),
            [&](const auto& column) { return column->getDataType() != firstType; });
        if (other == branchColumns.end()) {
            combinedTypes.push_back(firstType.copy());
            continue;
        }
        const auto& otherType = (*other)->getDataType();
        const auto hasGraphOrUnionType = std::any_of(branchColumns.begin(), branchColumns.end(),
            [](const auto& column) { return containsGraphOrUnionType(column->getDataType()); });
        LogicalType combinedType(LogicalTypeID::ANY);
        if (hasGraphOrUnionType ||
            !ExpressionUtil::tryCombineDataType(branchColumns, combinedType)) {
            throw unionTypeMismatch(columnNames[j], firstType, otherType);
        }
        combinedTypes.push_back(std::move(combinedType));
    }
    for (auto& query : normalizedSingleQueries) {
        auto columns = query.getStatementResult()->getColumns();
        auto names = query.getStatementResult()->getColumnNames();
        bool needsCast = false;
        for (auto j = 0u; j < numColumns; j++) {
            needsCast |= columns[j]->getDataType() != combinedTypes[j];
        }
        if (!needsCast) {
            continue;
        }
        expression_vector castColumns;
        castColumns.reserve(numColumns);
        for (auto j = 0u; j < numColumns; j++) {
            const auto& column = columns[j];
            if (column->getDataType() == combinedTypes[j]) {
                castColumns.push_back(column);
                continue;
            }
            const auto columnType = column->getDataType().copy();
            std::shared_ptr<Expression> castColumn;
            try {
                // The cast runs above the branch's RETURN, where only the returned columns are in
                // scope. implicitCastIfNecessary may rebuild a map from its arguments
                // (tryRepackStructLiteral), which is only safe when they are constants. Any
                // other column is cast as a value, by field name for a STRUCT.
                const bool isConstant = column->expressionType == ExpressionType::LITERAL ||
                                        column->expressionType == ExpressionType::PARAMETER;
                if (isConstant) {
                    castColumn = expressionBinder.implicitCastIfNecessary(column, combinedTypes[j]);
                } else if (castsToUnionColumnType(*column, combinedTypes[j])) {
                    castColumn = expressionBinder.forceCast(column, combinedTypes[j]);
                } else {
                    castColumn = expressionBinder.implicitCast(column, combinedTypes[j]);
                }
            } catch (const BinderException&) {
                throw unionTypeMismatch(columnNames[j], columnType, combinedTypes[j]);
            }
            // A combined type that still contains ANY is not cast to (implicitCastIfNecessary
            // leaves the column as it is); the branches would then disagree.
            if (castColumn->getDataType() != combinedTypes[j]) {
                throw unionTypeMismatch(columnNames[j], columnType, combinedTypes[j]);
            }
            if (castColumn != column) {
                castColumn->setAlias(names[j]);
            }
            castColumns.push_back(std::move(castColumn));
        }
        auto projectionBody = BoundProjectionBody(false /* distinct */);
        projectionBody.setProjectionExpressions(castColumns);
        auto castPart = NormalizedQueryPart();
        castPart.setProjectionBody(std::move(projectionBody));
        query.appendQueryPart(std::move(castPart));
        query.setStatementResult(BoundStatementResult(std::move(castColumns), std::move(names)));
    }
}

void validateIsAllUnionOrUnionAll(const BoundRegularQuery& regularQuery) {
    auto unionAllExpressionCounter = 0u;
    for (auto i = 0u; i < regularQuery.getNumSingleQueries() - 1; i++) {
        unionAllExpressionCounter += regularQuery.getIsUnionAll(i);
    }
    if ((0 < unionAllExpressionCounter) &&
        (unionAllExpressionCounter < regularQuery.getNumSingleQueries() - 1)) {
        throw BinderException("Union and union all can not be used together.");
    }
}

std::unique_ptr<BoundRegularQuery> Binder::bindQuery(const Statement& statement) {
    auto& regularQuery = statement.constCast<RegularQuery>();
    std::vector<NormalizedSingleQuery> normalizedSingleQueries;
    for (auto i = 0u; i < regularQuery.getNumSingleQueries(); i++) {
        // Don't clear scope within bindSingleQuery() yet because it is also used for subquery
        // binding.
        scope.clear();
        normalizedSingleQueries.push_back(bindSingleQuery(*regularQuery.getSingleQuery(i)));
    }
    combineUnionColumnTypes(normalizedSingleQueries);
    DASSERT(!normalizedSingleQueries.empty());
    auto boundRegularQuery = std::make_unique<BoundRegularQuery>(regularQuery.getIsUnionAll(),
        normalizedSingleQueries[0].getStatementResult()->copy());
    for (auto& normalizedSingleQuery : normalizedSingleQueries) {
        boundRegularQuery->addSingleQuery(std::move(normalizedSingleQuery));
    }
    validateIsAllUnionOrUnionAll(*boundRegularQuery);
    return boundRegularQuery;
}

NormalizedSingleQuery Binder::bindSingleQuery(const SingleQuery& singleQuery) {
    auto normalizedSingleQuery = NormalizedSingleQuery();
    for (auto i = 0u; i < singleQuery.getNumQueryParts(); ++i) {
        normalizedSingleQuery.appendQueryPart(bindQueryPart(*singleQuery.getQueryPart(i)));
    }
    auto lastQueryPart = NormalizedQueryPart();
    for (auto i = 0u; i < singleQuery.getNumReadingClauses(); i++) {
        lastQueryPart.addReadingClause(bindReadingClause(*singleQuery.getReadingClause(i)));
    }
    for (auto i = 0u; i < singleQuery.getNumUpdatingClauses(); ++i) {
        lastQueryPart.addUpdatingClause(bindUpdatingClause(*singleQuery.getUpdatingClause(i)));
    }
    auto statementResult = BoundStatementResult();
    if (singleQuery.hasReturnClause()) {
        auto boundReturnClause = bindReturnClause(*singleQuery.getReturnClause());
        lastQueryPart.setProjectionBody(boundReturnClause.getProjectionBody()->copy());
        statementResult = boundReturnClause.getStatementResult()->copy();
    } else {
        statementResult = BoundStatementResult::createEmptyResult();
    }
    normalizedSingleQuery.appendQueryPart(std::move(lastQueryPart));
    normalizedSingleQuery.setStatementResult(std::move(statementResult));
    return normalizedSingleQuery;
}

NormalizedQueryPart Binder::bindQueryPart(const QueryPart& queryPart) {
    auto normalizedQueryPart = NormalizedQueryPart();
    for (auto i = 0u; i < queryPart.getNumReadingClauses(); i++) {
        normalizedQueryPart.addReadingClause(bindReadingClause(*queryPart.getReadingClause(i)));
    }
    for (auto i = 0u; i < queryPart.getNumUpdatingClauses(); ++i) {
        normalizedQueryPart.addUpdatingClause(bindUpdatingClause(*queryPart.getUpdatingClause(i)));
    }
    auto boundWithClause = bindWithClause(*queryPart.getWithClause());
    normalizedQueryPart.setProjectionBody(boundWithClause.getProjectionBody()->copy());
    if (boundWithClause.hasWhereExpression()) {
        normalizedQueryPart.setProjectionBodyPredicate(boundWithClause.getWhereExpression());
    }
    return normalizedQueryPart;
}

} // namespace binder
} // namespace riag
