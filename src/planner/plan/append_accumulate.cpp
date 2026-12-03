#include "planner/operator/logical_accumulate.h"
#include "planner/operator/scan/logical_dummy_scan.h"
#include "planner/planner.h"

using namespace riag::binder;
using namespace riag::common;

namespace riag {
namespace planner {

void Planner::tryAppendAccumulate(LogicalPlan& plan) {
    if (plan.getLastOperator()->getOperatorType() == LogicalOperatorType::ACCUMULATE) {
        return;
    }
    appendAccumulate(plan);
}

void Planner::appendAccumulate(LogicalPlan& plan) {
    appendAccumulate(AccumulateType::REGULAR, expression_vector{}, nullptr /* mark */, plan);
}

void Planner::appendOptionalAccumulate(std::shared_ptr<Expression> mark, LogicalPlan& plan) {
    appendAccumulate(AccumulateType::OPTIONAL_, expression_vector{}, mark, plan);
}

void Planner::appendAccumulate(const expression_vector& flatExprs, LogicalPlan& plan) {
    appendAccumulate(AccumulateType::REGULAR, flatExprs, nullptr /* mark */, plan);
}

void Planner::appendPlaceholderIfScopeIsEmpty(LogicalPlan& plan) {
    // A materialized table (a ResultCollector under an accumulate or a cross product's build side)
    // holds its rows only through their columns: an input with nothing in scope is materialized as
    // no column, so the table keeps no row and everything reading it runs zero times instead of
    // once per input row. A plan prefix has nothing in scope when it starts with a dummy scan and
    // adds no column: WITH 5 AS x (the binder drops the constant from the WITH projection), a
    // passing ASSERT at the start of a statement. WITH 5 AS x CREATE (:T {id: x}) created nothing
    // (#203), and ASSERT true MATCH (n) RETURN count(*) returned 0 (#233). Give such rows a column
    // to be counted by; a projection turns the rows of the groups it leaves out of scope into its
    // multiplicity, so the column carries exactly the input's rows.
    if (plan.getSchema()->getExpressionsInScope().empty()) {
        appendProjection(expression_vector{LogicalDummyScan::getDummyExpression()}, plan);
    }
}

void Planner::appendAccumulate(AccumulateType accumulateType, const expression_vector& flatExprs,
    std::shared_ptr<Expression> mark, LogicalPlan& plan) {
    appendPlaceholderIfScopeIsEmpty(plan);
    auto op =
        make_shared<LogicalAccumulate>(accumulateType, flatExprs, mark, plan.getLastOperator());
    appendFlattens(op->getGroupPositionsToFlatten(), plan);
    op->setChild(0, plan.getLastOperator());
    op->computeFactorizedSchema();
    plan.setLastOperator(std::move(op));
}

} // namespace planner
} // namespace riag
