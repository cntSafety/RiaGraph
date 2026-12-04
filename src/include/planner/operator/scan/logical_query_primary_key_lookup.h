#pragma once

#include "common/namespace_set.h"
#include "planner/operator/logical_operator.h"

namespace riag {
namespace function {
class NamespaceScopeSource;
} // namespace function

namespace planner {

class LogicalQueryPrimaryKeyLookup final : public LogicalOperator {
    static constexpr LogicalOperatorType type_ = LogicalOperatorType::QUERY_PRIMARY_KEY_LOOKUP;

public:
    LogicalQueryPrimaryKeyLookup(common::table_id_t tableID,
        std::shared_ptr<binder::Expression> nodeID, binder::expression_vector properties,
        std::shared_ptr<binder::Expression> key, f_group_pos outputGroupPos,
        std::shared_ptr<LogicalOperator> child)
        : LogicalOperator{type_, std::move(child)}, tableID{tableID}, nodeID{std::move(nodeID)},
          properties{std::move(properties)}, key{std::move(key)}, outputGroupPos{outputGroupPos} {}

    void computeFactorizedSchema() override;
    void computeFlatSchema() override;
    std::string getExpressionsForPrinting() const override { return key->toString(); }

    common::table_id_t getTableID() const { return tableID; }
    const std::shared_ptr<binder::Expression>& getNodeID() const { return nodeID; }
    const binder::expression_vector& getProperties() const { return properties; }
    const std::shared_ptr<binder::Expression>& getKey() const { return key; }
    f_group_pos getOutputGroupPos() const { return outputGroupPos; }

    // The key is a LOCAL primary key value, which is unique in one namespace only: the lookup
    // probes the namespaces of `scope` intersected with what `sources` resolve to when the plan
    // runs, and returns one row per namespace that holds the key. The namespace predicates the
    // scope was read from stay in the plan as filters.
    void setLocalKeyScope(common::NamespaceSet scope,
        std::vector<std::shared_ptr<const function::NamespaceScopeSource>> sources) {
        localKey = true;
        namespaceScope = std::move(scope);
        namespaceScopeSources = std::move(sources);
    }
    bool isLocalKey() const { return localKey; }
    const common::NamespaceSet& getNamespaceScope() const { return namespaceScope; }
    const std::vector<std::shared_ptr<const function::NamespaceScopeSource>>&
    getNamespaceScopeSources() const {
        return namespaceScopeSources;
    }

    std::unique_ptr<LogicalOperator> copy() override {
        auto result = std::make_unique<LogicalQueryPrimaryKeyLookup>(tableID, nodeID, properties,
            key, outputGroupPos, children[0]->copy());
        result->localKey = localKey;
        result->namespaceScope = namespaceScope;
        result->namespaceScopeSources = namespaceScopeSources;
        return result;
    }

private:
    // Resolves the group the node ID and properties are written into, from the current schema.
    f_group_pos resolveOutputGroupPos() const;

private:
    common::table_id_t tableID;
    std::shared_ptr<binder::Expression> nodeID;
    binder::expression_vector properties;
    std::shared_ptr<binder::Expression> key;
    f_group_pos outputGroupPos;
    bool localKey = false;
    common::NamespaceSet namespaceScope;
    std::vector<std::shared_ptr<const function::NamespaceScopeSource>> namespaceScopeSources;
};

} // namespace planner
} // namespace riag
