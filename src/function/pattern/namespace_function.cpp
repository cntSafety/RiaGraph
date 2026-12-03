#include "binder/expression/literal_expression.h"
#include "binder/expression/node_rel_expression.h"
#include "binder/expression/parameter_expression.h"
#include "binder/expression/scalar_function_expression.h"
#include "binder/expression_binder.h"
#include "catalog/catalog.h"
#include "catalog/catalog_entry/node_table_catalog_entry.h"
#include "catalog/catalog_entry/rel_group_catalog_entry.h"
#include "catalog/namespace_catalog.h"
#include "common/exception/binder.h"
#include "common/exception/runtime.h"
#include "common/types/value/nested.h"
#include "function/list/vector_list_functions.h"
#include "function/rewrite_function.h"
#include "function/scalar_function.h"
#include "function/schema/namespace_functions.h"
#include "function/struct/vector_struct_functions.h"
#include "main/client_context.h"
#include "storage/partition_storage_registry.h"
#include "storage/storage_manager.h"
#include "storage/table/table.h"
#include "transaction/transaction.h"
#include "transaction/transaction_context.h"
#include <format>

using namespace riag::common;
using namespace riag::binder;

namespace riag::function {
namespace {

using Owners = std::unordered_map<table_id_t, catalog::Catalog*>;

Owners getOwners(const NodeOrRelExpression& entity) {
    Owners owners;
    for (auto* entry : entity.getEntries()) {
        const auto add = [&](table_id_t id) {
            auto [it, inserted] = owners.emplace(id, entry->getOwningCatalog());
            if (!inserted && it->second != entry->getOwningCatalog()) {
                throw BinderException("Namespace selection cannot disambiguate overlapping table "
                                      "IDs across catalogs in one pattern.");
            }
        };
        if (entry->getType() == catalog::CatalogEntryType::REL_GROUP_ENTRY) {
            for (const auto& info :
                entry->constCast<catalog::RelGroupCatalogEntry>().getRelEntryInfos()) {
                add(info.oid);
            }
        } else {
            add(entry->getTableID());
        }
    }
    return owners;
}

bool isImplicitGlobal(const Owners& owners, main::ClientContext* context) {
    auto* transaction = transaction::Transaction::Get(*context);
    for (const auto& [id, owner] : owners) {
        if (const auto* namespaces = owner->getNamespaces()) {
            const auto* policy = namespaces->getPolicy(transaction, id);
            if (policy && policy->hasMembership) {
                return false;
            }
        }
    }
    return true;
}

struct NamespaceBindData final : FunctionBindData {
    NamespaceBindData(Owners owners, NamespaceSet scope, bool predicate,
        main::ClientContext* context, bool assertion = false,
        std::shared_ptr<const NamespaceScopeSource> source = nullptr)
        : FunctionBindData{predicate ? LogicalType::BOOL() : LogicalType::STRING()},
          owners{std::move(owners)}, scope{std::move(scope)}, predicate{predicate},
          assertion{assertion}, source{std::move(source)} {
        clientContext = context;
    }

    Owners owners;
    // With a source, the scope is the source's value as resolved for the current execution.
    NamespaceSet scope;
    bool predicate;
    bool assertion;
    std::shared_ptr<const NamespaceScopeSource> source;
    bool scopeResolved = false;
    transaction_t transactionID = INVALID_TRANSACTION;
    std::unordered_map<table_id_t, std::unique_ptr<catalog::NamespaceReadState>> readers;
    table_id_t currentTable = INVALID_TABLE_ID;
    catalog::NamespaceReadState* currentReader = nullptr;
    std::unordered_map<table_id_t, std::unordered_map<namespace_id_t, std::string>> names;
    mutable std::optional<double> estimatedSelectivity;

    std::unique_ptr<FunctionBindData> copy() const override {
        return std::make_unique<NamespaceBindData>(owners, scope, predicate, clientContext,
            assertion, source);
    }

    transaction::Transaction* beginVector() {
        auto* transaction = transaction::Transaction::Get(*clientContext);
        if (transactionID != transaction->getID()) {
            readers.clear();
            names.clear();
            currentTable = INVALID_TABLE_ID;
            currentReader = nullptr;
            transactionID = transaction->getID();
            scopeResolved = false;
        }
        if (source && !scopeResolved) {
            scope = source->resolve(transaction);
            scopeResolved = true;
        }
        return transaction;
    }

    namespace_id_t membership(internalID_t id, const transaction::Transaction* transaction) {
        if (currentReader && id.tableID == currentTable) {
            return currentReader->get(id.offset);
        }
        auto it = readers.find(id.tableID);
        if (it == readers.end()) {
            const auto owner = owners.find(id.tableID);
            if (owner == owners.end() || !owner->second) {
                throw RuntimeException("Cannot resolve namespace ownership for an element.");
            }
            it = readers
                     .emplace(id.tableID,
                         std::make_unique<catalog::NamespaceReadState>(
                             owner->second->getNamespaces(), transaction, id.tableID))
                     .first;
        }
        currentTable = id.tableID;
        currentReader = it->second.get();
        return currentReader->get(id.offset);
    }

    const std::string& namespaceName(internalID_t id, namespace_id_t namespaceID) {
        auto& tableNames = names[id.tableID];
        auto it = tableNames.find(namespaceID);
        if (it == tableNames.end()) {
            auto* namespaces = owners.at(id.tableID)->getNamespaces();
            it = tableNames
                     .emplace(namespaceID,
                         namespaces->getName(transaction::Transaction::Get(*clientContext),
                             namespaceID))
                     .first;
        }
        return it->second;
    }
};

void executeNamespace(const std::vector<std::shared_ptr<ValueVector>>& parameters,
    const std::vector<SelectionVector*>& selections, ValueVector& result,
    SelectionVector* resultSelection, void* pointer) {
    auto& data = *static_cast<NamespaceBindData*>(pointer);
    auto& input = *parameters[0];
    const auto* transaction = data.beginVector();
    if (!data.predicate) {
        result.resetAuxiliaryBuffer();
    }
    for (sel_t i = 0; i < selections[0]->getSelSize(); ++i) {
        const auto position = (*selections[0])[i];
        const auto output = (*resultSelection)[i];
        if (input.isNull(position)) {
            result.setNull(output, !data.assertion);
            if (data.assertion) {
                result.setValue<bool>(output, true);
            }
            continue;
        }
        const auto id = input.getValue<internalID_t>(position);
        const auto namespaceID = data.membership(id, transaction);
        if (data.predicate) {
            if (data.assertion && !data.scope.contains(namespaceID)) {
                throw RuntimeException(
                    "A bound element does not belong to its asserted namespace.");
            }
            result.setNull(output, false);
            result.setValue<bool>(output, data.scope.contains(namespaceID));
        } else if (namespaceID == GLOBAL_NAMESPACE_ID) {
            result.setNull(output, true);
        } else {
            result.setNull(output, false);
            StringVector::addString(&result, output, data.namespaceName(id, namespaceID));
        }
    }
}

bool selectNamespace(const std::vector<std::shared_ptr<ValueVector>>& parameters,
    SelectionVector& selection, void* pointer) {
    auto& data = *static_cast<NamespaceBindData*>(pointer);
    auto& input = *parameters[0];
    const auto* transaction = data.beginVector();
    const auto& candidates = input.state->getSelVector();
    auto output = selection.getMutableBuffer();
    sel_t count = 0;
    for (sel_t i = 0; i < candidates.getSelSize(); ++i) {
        const auto position = candidates[i];
        if (input.isNull(position)) {
            if (data.assertion) {
                output[count++] = position;
            }
            continue;
        }
        const bool matches = data.scope.contains(
            data.membership(input.getValue<internalID_t>(position), transaction));
        if (data.assertion && !matches) {
            throw RuntimeException("A bound element does not belong to its asserted namespace.");
        }
        if (matches) {
            output[count++] = position;
        }
    }
    selection.setToFiltered(count);
    return count != 0;
}

// Evaluator initialisation, once per execution: the parameter may hold another value now, so
// the scope is resolved again with the first vector, as a parameter literal is read again.
void resetNamespaceScope(FunctionBindData* bindData,
    const std::vector<std::shared_ptr<ValueVector>>& /*parameters*/,
    std::shared_ptr<ValueVector>& /*result*/) {
    static_cast<NamespaceBindData*>(bindData)->scopeResolved = false;
}

std::shared_ptr<Expression> makeExpression(std::shared_ptr<Expression> internalID, Owners owners,
    NamespaceSet scope, bool predicate, main::ClientContext* context, std::string uniqueName,
    bool assertion = false, std::shared_ptr<const NamespaceScopeSource> source = nullptr) {
    auto function =
        std::make_unique<ScalarFunction>(predicate ? "NAMESPACE_MATCH" : NamespaceFunction::name,
            std::vector<LogicalTypeID>{LogicalTypeID::INTERNAL_ID},
            predicate ? LogicalTypeID::BOOL : LogicalTypeID::STRING, executeNamespace,
            predicate ? selectNamespace : scalar_func_select_t{});
    if (source) {
        function->compileFunc = resetNamespaceScope;
    }
    auto data = std::make_unique<NamespaceBindData>(std::move(owners), std::move(scope), predicate,
        context, assertion, std::move(source));
    return std::make_shared<ScalarFunctionExpression>(ExpressionType::FUNCTION, std::move(function),
        std::move(data), expression_vector{std::move(internalID)}, std::move(uniqueName));
}

// namespace(x) of an element that is implicitly global is the constant NULL. A literal reads as
// its value, which for NULL is empty, so the constant reads as the function expression it stands
// for, NAMESPACE(x._ID), and names its column as that would. It is not given an alias: an alias
// would also let an unaliased WITH item pass, and only while the table has no named member.
std::shared_ptr<Expression> createGlobalNamespace(const ExpressionBinder& binder,
    const Expression& internalID) {
    auto value = Value::createNullValue(LogicalType::STRING());
    const auto uniqueName = binder.createNullLiteralExpression(value)->getUniqueName();
    return std::make_shared<LiteralExpression>(std::move(value), uniqueName,
        std::format("{}({})", NamespaceFunction::name, internalID.toString()));
}

bool isNamespaceFunction(const Expression& expression) {
    return expression.expressionType == ExpressionType::FUNCTION &&
           expression.constCast<ScalarFunctionExpression>().getFunction().name ==
               NamespaceFunction::name;
}

// A value read when the plan runs (cf. LiteralExpressionEvaluator) holding one name, or a list
// of names for IN. Anything computed, or cast to a string, keeps the general comparison.
bool isNameSource(const Expression& expression, bool list) {
    if (expression.expressionType != ExpressionType::PARAMETER &&
        expression.expressionType != ExpressionType::LITERAL) {
        return false;
    }
    const auto& type = expression.getDataType();
    if (!list) {
        return type.getLogicalTypeID() == LogicalTypeID::STRING;
    }
    return type.getLogicalTypeID() == LogicalTypeID::LIST &&
           ListType::getChildType(type).getLogicalTypeID() == LogicalTypeID::STRING;
}

const NamespaceBindData* getMatchData(const Expression& predicate, const Expression& internalID) {
    if (predicate.expressionType != ExpressionType::FUNCTION) {
        return nullptr;
    }
    const auto& function = predicate.constCast<ScalarFunctionExpression>();
    if (function.getFunction().name != "NAMESPACE_MATCH" ||
        function.getChild(0)->getUniqueName() != internalID.getUniqueName()) {
        return nullptr;
    }
    const auto* data = static_cast<const NamespaceBindData*>(function.getBindData());
    return data->assertion ? nullptr : data;
}

} // namespace

NamespaceSet resolveNamespaceSelector(const Value& value, const catalog::Catalog* owner,
    const transaction::Transaction* transaction, const std::string& parameter, bool list) {
    const auto& type = value.getDataType();
    const auto isList = type.getLogicalTypeID() == LogicalTypeID::LIST;
    // An empty or all-NULL list from a client binding carries no element type.
    const auto typeOK =
        type.getLogicalTypeID() == LogicalTypeID::STRING ||
        (list && isList &&
            (ListType::getChildType(type).getLogicalTypeID() == LogicalTypeID::STRING ||
                ListType::getChildType(type).getLogicalTypeID() == LogicalTypeID::ANY)) ||
        (type.getLogicalTypeID() == LogicalTypeID::ANY && value.isNull());
    if (!typeOK) {
        throw BinderException(std::format("Namespace parameter {} must be a STRING{}, not {}.",
            parameter, list ? " or STRING[]" : "", type.toString()));
    }
    const auto nullError = [&]() {
        return BinderException(std::format(
            "Namespace parameter {} is NULL. Use 'GLOBAL' for the global namespace.", parameter));
    };
    if (value.isNull()) {
        throw nullError();
    }
    const auto* namespaces = owner ? owner->getNamespaces() : nullptr;
    std::vector<namespace_id_t> ids;
    const auto add = [&](const Value& name) {
        if (name.isNull()) {
            throw nullError();
        }
        const auto& text = name.getValue<std::string>();
        if (text.empty()) {
            throw BinderException(
                std::format("Namespace parameter {} holds an empty namespace name.", parameter));
        }
        // A value has no keyword form, so the exact text GLOBAL stands for the keyword: the global
        // namespace. Any other text is a name, matched exactly (section 3.1); a namespace created
        // as the quoted name `GLOBAL` is therefore not reachable through a parameter.
        if (text == "GLOBAL") {
            ids.push_back(GLOBAL_NAMESPACE_ID);
        } else if (!namespaces) {
            throw BinderException("Namespace " + text + " does not exist.");
        } else {
            ids.push_back(namespaces->resolve(transaction, text));
        }
    };
    if (isList) {
        for (auto i = 0u; i < NestedVal::getChildrenSize(&value); ++i) {
            add(*NestedVal::getChildVal(&value, i));
        }
        if (ids.empty()) {
            throw BinderException("A finite namespace selection must not be empty.");
        }
    } else {
        add(value);
    }
    return NamespaceSet::finite(std::move(ids));
}

std::shared_ptr<const NamespaceScopeSource> NamespaceScopeSource::selector(
    std::shared_ptr<Expression> parameter, std::string name, const catalog::Catalog* owner,
    bool bound) {
    auto result = std::make_shared<NamespaceScopeSource>(std::move(parameter), owner);
    result->isSelector = true;
    result->bound = bound;
    result->label = "$" + std::move(name);
    return result;
}

NamespaceSet NamespaceScopeSource::bake(const transaction::Transaction* transaction) const {
    DASSERT(isSelector);
    names->constCast<ParameterExpression>().markBakedIntoPlan();
    return bound ? resolve(transaction) : NamespaceSet{};
}

NamespaceSet NamespaceScopeSource::resolve(const transaction::Transaction* transaction) const {
    const auto value = names->expressionType == ExpressionType::PARAMETER ?
                           names->constCast<ParameterExpression>().getValue() :
                           names->constCast<LiteralExpression>().getValue();
    if (isSelector) {
        // Only a statement run without its parameters (Connection::query) gets here unbound.
        if (!bound) {
            throw BinderException(std::format("Namespace parameter {} has no value.", label));
        }
        return resolveNamespaceSelector(value, owner, transaction, label, true);
    }
    const auto* namespaces = owner->getNamespaces();
    if (value.isNull() || namespaces == nullptr) {
        return NamespaceSet::none();
    }
    std::vector<namespace_id_t> ids;
    const auto add = [&](const Value& name) {
        if (name.isNull() || name.getDataType().getLogicalTypeID() != LogicalTypeID::STRING) {
            return;
        }
        if (const auto id = namespaces->find(transaction, name.getValue<std::string>())) {
            ids.push_back(*id);
        }
    };
    if (value.getDataType().getLogicalTypeID() == LogicalTypeID::LIST) {
        for (auto i = 0u; i < NestedVal::getChildrenSize(&value); ++i) {
            add(*NestedVal::getChildVal(&value, i));
        }
    } else {
        add(value);
    }
    return NamespaceSet::finite(std::move(ids));
}

std::string NamespaceScopeSource::toString() const {
    return isSelector ? label : names->toString();
}

std::shared_ptr<Expression> rewriteNamespaceComparison(
    const std::shared_ptr<Expression>& predicate) {
    std::shared_ptr<Expression> function;
    std::shared_ptr<Expression> names;
    bool list = false;
    if (predicate->expressionType == ExpressionType::EQUALS) {
        function = predicate->getChild(0);
        names = predicate->getChild(1);
        if (!isNamespaceFunction(*function)) {
            std::swap(function, names);
        }
    } else if (predicate->expressionType == ExpressionType::FUNCTION &&
               predicate->constCast<ScalarFunctionExpression>().getFunction().name ==
                   ListContainsFunction::name) {
        // x IN list binds as LIST_CONTAINS(list, x).
        names = predicate->getChild(0);
        function = predicate->getChild(1);
        list = true;
    } else {
        return nullptr;
    }
    if (!isNamespaceFunction(*function) || !isNameSource(*names, list)) {
        return nullptr;
    }
    const auto& data = *static_cast<const NamespaceBindData*>(
        function->constCast<ScalarFunctionExpression>().getBindData());
    // Namespace IDs are per catalog; names resolve against the one catalog all tables share.
    const catalog::Catalog* owner = nullptr;
    for (const auto& [_, tableOwner] : data.owners) {
        if (tableOwner == nullptr || tableOwner->getNamespaces() == nullptr ||
            (owner != nullptr && owner != tableOwner)) {
            return nullptr;
        }
        owner = tableOwner;
    }
    if (owner == nullptr) {
        return nullptr;
    }
    return makeExpression(function->getChild(0), data.owners, NamespaceSet::none(), true,
        data.clientContext, "NAMESPACE_MATCH(" + predicate->getUniqueName() + ")", false,
        std::make_shared<const NamespaceScopeSource>(std::move(names), owner));
}

std::shared_ptr<Expression> createNamespacePredicate(const NodeOrRelExpression& entity,
    NamespaceSet scope, main::ClientContext* context, std::string uniqueName, bool assertion) {
    if (scope.isUnrestricted()) {
        return nullptr;
    }
    const auto owners = getOwners(entity);
    const auto ids = scope.getIDs();
    if (std::any_of(ids.begin(), ids.end(),
            [](namespace_id_t id) { return id != GLOBAL_NAMESPACE_ID; })) {
        const auto* selectedOwner = catalog::Catalog::Get(*context);
        for (const auto& [_, owner] : owners) {
            if (owner != selectedOwner) {
                throw BinderException("Named namespace selectors require the element's owning "
                                      "catalog to be selected.");
            }
        }
    }
    if (!entity.namespaceMutable &&
        transaction::TransactionContext::Get(*context)->isAutoTransaction() &&
        isImplicitGlobal(owners, context)) {
        if (scope.contains(GLOBAL_NAMESPACE_ID)) {
            return nullptr;
        }
        if (!assertion) {
            return std::make_shared<LiteralExpression>(Value(false), std::move(uniqueName));
        }
    }
    return makeExpression(entity.getInternalID(), owners, std::move(scope), true, context,
        std::move(uniqueName), assertion);
}

std::shared_ptr<Expression> createNamespacePredicate(const NodeOrRelExpression& entity,
    std::shared_ptr<const NamespaceScopeSource> source, main::ClientContext* context,
    std::string uniqueName) {
    // Names resolve against the selected catalog, as a written selector's do. Which of them the
    // value will name is not known yet, so the element's catalog must be the selected one.
    const auto* selectedOwner = catalog::Catalog::Get(*context);
    auto owners = getOwners(entity);
    for (const auto& [_, owner] : owners) {
        if (owner != selectedOwner) {
            throw BinderException("Named namespace selectors require the element's owning "
                                  "catalog to be selected.");
        }
    }
    return makeExpression(entity.getInternalID(), std::move(owners), NamespaceSet::none(), true,
        context, std::move(uniqueName), false, std::move(source));
}

std::shared_ptr<Expression> NamespaceFunction::rewriteFunc(const RewriteFunctionBindInput& input) {
    if (input.arguments.size() != 1) {
        throw BinderException("namespace() requires one node or relationship argument.");
    }
    auto& argument = *input.arguments[0];
    if (argument.expressionType == ExpressionType::LITERAL &&
        argument.constCast<LiteralExpression>().getValue().isNull()) {
        return input.expressionBinder->createNullLiteralExpression(
            Value::createNullValue(LogicalType::STRING()));
    }
    if (argument.getDataType().getLogicalTypeID() != LogicalTypeID::NODE &&
        argument.getDataType().getLogicalTypeID() != LogicalTypeID::REL) {
        throw BinderException("namespace() requires a node or relationship value.");
    }
    if (argument.expressionType != ExpressionType::PATTERN) {
        auto internalID = input.expressionBinder->bindScalarFunctionExpression(
            {input.arguments[0],
                input.expressionBinder->createLiteralExpression(InternalKeyword::ID)},
            StructExtractFunctions::name);
        auto* owner = catalog::Catalog::Get(*input.context);
        if (!owner->getNamespaces()) {
            return createGlobalNamespace(*input.expressionBinder, *internalID);
        }
        auto* transaction = transaction::Transaction::Get(*input.context);
        Owners owners;
        if (argument.getDataType().getLogicalTypeID() == LogicalTypeID::NODE) {
            for (auto* entry : owner->getNodeTableEntries(transaction, false)) {
                owners.emplace(entry->getTableID(), owner);
            }
        } else {
            for (auto* entry : owner->getRelGroupEntries(transaction, false)) {
                for (const auto& info : entry->getRelEntryInfos()) {
                    owners.emplace(info.oid, owner);
                }
            }
        }
        return makeExpression(internalID, std::move(owners), NamespaceSet{}, false, input.context,
            ScalarFunctionExpression::getUniqueName(name, {internalID}));
    }
    auto& entity = argument.constCast<NodeOrRelExpression>();
    const auto owners = getOwners(entity);
    if (!entity.namespaceMutable &&
        transaction::TransactionContext::Get(*input.context)->isAutoTransaction() &&
        isImplicitGlobal(owners, input.context)) {
        return createGlobalNamespace(*input.expressionBinder, *entity.getInternalID());
    }
    return makeExpression(entity.getInternalID(), owners, NamespaceSet{}, false, input.context,
        ScalarFunctionExpression::getUniqueName(name, {entity.getInternalID()}));
}

std::optional<NamespaceSet> getNamespacePredicateScope(const Expression& predicate,
    const Expression& internalID) {
    const auto* data = getMatchData(predicate, internalID);
    return data && !data->source ? std::optional{data->scope} : std::nullopt;
}

std::shared_ptr<const NamespaceScopeSource> getNamespacePredicateSource(const Expression& predicate,
    const Expression& internalID) {
    const auto* data = getMatchData(predicate, internalID);
    return data ? data->source : nullptr;
}

std::optional<double> getNamespacePredicateSelectivity(const Expression& predicate) {
    if (predicate.expressionType != ExpressionType::FUNCTION) {
        return std::nullopt;
    }
    const auto& expression = predicate.constCast<ScalarFunctionExpression>();
    if (expression.getFunction().name != "NAMESPACE_MATCH") {
        return std::nullopt;
    }
    const auto& data = *static_cast<const NamespaceBindData*>(expression.getBindData());
    // A scope resolved at execution has no value to estimate by when the plan is built.
    if (data.assertion || data.source) {
        return std::nullopt;
    }
    if (data.estimatedSelectivity) {
        return data.estimatedSelectivity;
    }
    uint64_t rows = 0;
    uint64_t selected = 0;
    auto* transaction = transaction::Transaction::Get(*data.clientContext);
    for (const auto& [tableID, owner] : data.owners) {
        auto* storage = storage::PartitionStorageRegistry::resolveOwnerStorageManager(
            data.clientContext, owner);
        const auto count = storage->getTable(tableID)->getNumTotalRows(transaction);
        rows += count;
        const auto* namespaces = owner->getNamespaces();
        if (!data.scope.contains(GLOBAL_NAMESPACE_ID)) {
            selected += namespaces ? namespaces->countMembers(transaction, tableID, data.scope) : 0;
            continue;
        }
        uint64_t named = 0;
        if (namespaces) {
            for (const auto& [id, members] :
                namespaces->countNamedMemberships(transaction, tableID)) {
                named += members;
                if (data.scope.contains(id)) {
                    selected += members;
                }
            }
        }
        if (data.scope.contains(GLOBAL_NAMESPACE_ID)) {
            selected += count > named ? count - named : 0;
        }
    }
    data.estimatedSelectivity = rows == 0 ? 0.0 : std::min(1.0, double(selected) / double(rows));
    return data.estimatedSelectivity;
}

function_set NamespaceFunction::getFunctionSet() {
    function_set functions;
    for (const auto type : {LogicalTypeID::NODE, LogicalTypeID::REL, LogicalTypeID::ANY}) {
        functions.push_back(
            std::make_unique<RewriteFunction>(name, std::vector<LogicalTypeID>{type}, rewriteFunc));
    }
    return functions;
}

} // namespace riag::function
