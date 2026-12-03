#pragma once

#include "common/namespace_set.h"
#include "function/function.h"

namespace riag::binder {
class NodeOrRelExpression;
}

namespace riag::catalog {
class Catalog;
}

namespace riag::transaction {
class Transaction;
}

namespace riag::function {

struct RewriteFunctionBindInput;

struct NamespaceFunction {
    static constexpr const char* name = "NAMESPACE";
    static function_set getFunctionSet();
    static std::shared_ptr<binder::Expression> rewriteFunc(const RewriteFunctionBindInput& input);
};

// The scope of a namespace predicate or selector whose names arrive only at execution.
// resolve() reads the value the plan runs with, so one cached plan serves every value.
//
// A predicate source is the STRING or LIST(STRING) parameter (or literal) of
// `namespace(x) = $p` / `namespace(x) IN $list`. A name selects the named namespace it equals
// exactly, as the string comparison would; NULL, unknown names and GLOBAL select none.
//
// A selector source is the parameter of a read selector `IN $ns` (namespace.md, section 6.2). Its
// names are identifiers, so they resolve as a selector's identifiers do
// (resolveNamespaceSelector): an unknown name is an error.
class NamespaceScopeSource {
public:
    NamespaceScopeSource(std::shared_ptr<binder::Expression> names, const catalog::Catalog* owner)
        : names{std::move(names)}, owner{owner} {}
    // A selector `IN $parameter`. `bound` is false while the statement is prepared without
    // values; that plan never runs (the first execution binds again with the values).
    static std::shared_ptr<const NamespaceScopeSource> selector(
        std::shared_ptr<binder::Expression> parameter, std::string name,
        const catalog::Catalog* owner, bool bound);

    common::NamespaceSet resolve(const transaction::Transaction* transaction) const;
    // A selector's names, read now and frozen into the plan, so the statement binds again for
    // every execution (ParameterExpression::markBakedIntoPlan). Unrestricted while unbound.
    common::NamespaceSet bake(const transaction::Transaction* transaction) const;
    std::string toString() const;

private:
    std::shared_ptr<binder::Expression> names;
    const catalog::Catalog* owner;
    bool isSelector = false;
    bool bound = true;
    // A selector's parameter as written, `$name`; unbound parameters bind to a placeholder.
    std::string label;
};

// The namespaces a selector parameter's value names, validated as the identifiers of a written
// selector are when it is bound: a STRING names one namespace, a STRING[] (only where `list`)
// several; 'GLOBAL' in any casing is the global namespace, other names resolve under the catalog's
// identifier rules. NULL, an empty list, an empty or unknown name, and any other type are errors.
common::NamespaceSet resolveNamespaceSelector(const common::Value& value,
    const catalog::Catalog* owner, const transaction::Transaction* transaction,
    const std::string& parameter, bool list);

std::shared_ptr<binder::Expression> createNamespacePredicate(
    const binder::NodeOrRelExpression& entity, common::NamespaceSet scope,
    main::ClientContext* context, std::string uniqueName, bool assertion = false);
// The NAMESPACE_MATCH predicate of a read selector parameter: entity x belongs to the namespaces
// `source` resolves to when the plan runs.
std::shared_ptr<binder::Expression> createNamespacePredicate(
    const binder::NodeOrRelExpression& entity, std::shared_ptr<const NamespaceScopeSource> source,
    main::ClientContext* context, std::string uniqueName);
// The NAMESPACE_MATCH form of a filter conjunct `namespace(x) = c`, `c = namespace(x)` or
// `namespace(x) IN c`, c a parameter or literal, with its scope resolved at execution; nullptr
// for any other predicate. It keeps exactly the rows the conjunct keeps as a filter, but not its
// NULL results, so it may only replace a predicate whose NULL and FALSE both drop the row.
std::shared_ptr<binder::Expression> rewriteNamespaceComparison(
    const std::shared_ptr<binder::Expression>& predicate);
std::optional<common::NamespaceSet> getNamespacePredicateScope(const binder::Expression& predicate,
    const binder::Expression& internalID);
std::shared_ptr<const NamespaceScopeSource> getNamespacePredicateSource(
    const binder::Expression& predicate, const binder::Expression& internalID);
std::optional<double> getNamespacePredicateSelectivity(const binder::Expression& predicate);

} // namespace riag::function
