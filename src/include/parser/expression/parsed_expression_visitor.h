#pragma once

#include "common/case_insensitive_map.h"
#include "parsed_expression.h"

namespace riag {
namespace parser {

class NodePattern;
class RelPattern;

class ParsedExpressionVisitor {
public:
    virtual ~ParsedExpressionVisitor() = default;

    void visit(const ParsedExpression* expr);
    virtual void visitUnsafe(ParsedExpression* expr);

    virtual void visitSwitch(const ParsedExpression* expr);
    virtual void visitFunctionExpr(const ParsedExpression*) {}
    virtual void visitAggFunctionExpr(const ParsedExpression*) {}
    virtual void visitPropertyExpr(const ParsedExpression*) {}
    virtual void visitLiteralExpr(const ParsedExpression*) {}
    virtual void visitVariableExpr(const ParsedExpression*) {}
    virtual void visitPathExpr(const ParsedExpression*) {}
    virtual void visitNodeRelExpr(const ParsedExpression*) {}
    virtual void visitParamExpr(const ParsedExpression*) {}
    virtual void visitSubqueryExpr(const ParsedExpression*) {}
    virtual void visitCaseExpr(const ParsedExpression*) {}
    virtual void visitGraphExpr(const ParsedExpression*) {}
    virtual void visitLambdaExpr(const ParsedExpression*) {}
    virtual void visitStar(const ParsedExpression*) {}

    void visitChildren(const ParsedExpression& expr);
    void visitCaseChildren(const ParsedExpression& expr);
    void visitNodePattern(const NodePattern& pattern);
    void visitRelPattern(const RelPattern& pattern);

    virtual void visitSwitchUnsafe(ParsedExpression*) {}
    virtual void visitChildrenUnsafe(ParsedExpression& expr);
    virtual void visitCaseChildrenUnsafe(ParsedExpression& expr);
    void visitNodePatternUnsafe(NodePattern& pattern);
    void visitRelPatternUnsafe(RelPattern& pattern);
};

class ParsedParamExprCollector : public ParsedExpressionVisitor {
public:
    std::vector<const ParsedExpression*> getParamExprs() const { return paramExprs; }
    bool hasParamExprs() const { return !paramExprs.empty(); }

    void visitParamExpr(const ParsedExpression* expr) override { paramExprs.push_back(expr); }

private:
    std::vector<const ParsedExpression*> paramExprs;
};

class ParsedSubqueryExprCollector : public ParsedExpressionVisitor {
public:
    std::vector<const ParsedExpression*> getSubqueryExprs() const { return subqueryExprs; }
    bool hasSubqueryExprs() const { return !subqueryExprs.empty(); }

    void visitSubqueryExpr(const ParsedExpression* expr) override { subqueryExprs.push_back(expr); }

private:
    std::vector<const ParsedExpression*> subqueryExprs;
};

class ReadWriteExprAnalyzer : public ParsedExpressionVisitor {
public:
    explicit ReadWriteExprAnalyzer(main::ClientContext* context)
        : ParsedExpressionVisitor{}, context{context} {}

    bool isReadOnly() const { return readOnly; }
    void visitFunctionExpr(const ParsedExpression* expr) override;

private:
    main::ClientContext* context;
    bool readOnly = true;
};

// The names of the variables an expression refers to or binds (lambda variables, subquery pattern
// variables), case-insensitively like the binder's scope.
class ParsedVariableNameCollector : public ParsedExpressionVisitor {
public:
    const common::case_insensitve_set_t& getNames() const { return names; }

    void visitVariableExpr(const ParsedExpression* expr) override;
    void visitLambdaExpr(const ParsedExpression* expr) override;
    void visitSubqueryExpr(const ParsedExpression* expr) override;

private:
    common::case_insensitve_set_t names;
};

class ParsedLambdaExpression;

class MacroParameterReplacer : public ParsedExpressionVisitor {
public:
    explicit MacroParameterReplacer(
        const std::unordered_map<std::string, ParsedExpression*>& nameToExpr);

    std::unique_ptr<ParsedExpression> replace(std::unique_ptr<ParsedExpression> input);

private:
    void visitUnsafe(ParsedExpression* expr) override;
    void visitSwitchUnsafe(ParsedExpression* expr) override;

    std::unique_ptr<ParsedExpression> getReplace(const std::string& name);
    // Replaces an expression that its owner does not hold as a child.
    void replaceSlot(std::unique_ptr<ParsedExpression>& slot);
    // Gives a lambda variable of the macro body a name no argument and no expression of the body
    // uses, in the lambda and its body. Returns the new name.
    std::string renameLambdaVariable(ParsedLambdaExpression& lambda, const std::string& name);

private:
    const std::unordered_map<std::string, ParsedExpression*>& nameToExpr;
    // The variables bound by the lambdas and subqueries of the macro body around the expression
    // being visited. Inside them such a name is that variable, not a macro parameter.
    std::vector<std::string> boundNames;
    // The variables the arguments refer to. They are the caller's variables wherever the
    // arguments are put into the body, also inside a lambda of the body.
    common::case_insensitve_set_t argumentVarNames;
    // Every variable name in the arguments and the body, which a renamed lambda variable avoids.
    common::case_insensitve_set_t usedVarNames;
};

} // namespace parser
} // namespace riag
