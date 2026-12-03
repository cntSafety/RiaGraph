#pragma once

#include <optional>

#include "expression_evaluator/expression_evaluator.h"
#include "processor/operator/filtering_operator.h"
#include "processor/operator/physical_operator.h"
#include "processor/operator/scan/scan_node_table.h"

namespace riag {
namespace processor {

struct QueryPrimaryKeyLookupPrintInfo final : OPPrintInfo {
    std::string tableName;
    std::string key;
    std::string alias;
    binder::expression_vector properties;

    QueryPrimaryKeyLookupPrintInfo(std::string tableName, std::string key, std::string alias,
        binder::expression_vector properties)
        : tableName{std::move(tableName)}, key{std::move(key)}, alias{std::move(alias)},
          properties{std::move(properties)} {}

    std::string toString() const override;

    std::unique_ptr<OPPrintInfo> copy() const override {
        return std::unique_ptr<QueryPrimaryKeyLookupPrintInfo>(
            new QueryPrimaryKeyLookupPrintInfo(*this));
    }

private:
    QueryPrimaryKeyLookupPrintInfo(const QueryPrimaryKeyLookupPrintInfo& other)
        : OPPrintInfo{other}, tableName{other.tableName}, key{other.key}, alias{other.alias},
          properties{other.properties} {}
};

class QueryPrimaryKeyLookup final : public PhysicalOperator, SelVectorOverWriter {
    static constexpr PhysicalOperatorType type_ = PhysicalOperatorType::QUERY_PRIMARY_KEY_LOOKUP;

public:
    QueryPrimaryKeyLookup(storage::NodeTable* table, ScanOpInfo opInfo, ScanNodeTableInfo tableInfo,
        std::unique_ptr<evaluator::ExpressionEvaluator> keyEvaluator,
        std::unique_ptr<PhysicalOperator> child, physical_op_id id,
        std::unique_ptr<OPPrintInfo> printInfo)
        : PhysicalOperator{type_, std::move(child), id, std::move(printInfo)}, table{table},
          opInfo{std::move(opInfo)}, tableInfo{std::move(tableInfo)},
          keyEvaluator{std::move(keyEvaluator)} {}

    // The key is a LOCAL primary key value: probe the namespaces of `scope` intersected with
    // what `sources` resolve to for this execution, one output row per namespace holding the key.
    void setLocalKeyScope(common::NamespaceSet scope,
        std::vector<std::shared_ptr<const function::NamespaceScopeSource>> sources) {
        localKey = true;
        namespaceScope = std::move(scope);
        namespaceScopeSources = std::move(sources);
    }

    void initLocalStateInternal(ResultSet* resultSet, ExecutionContext* context) override;
    bool getNextTuplesInternal(ExecutionContext* context) final;

    std::unique_ptr<PhysicalOperator> copy() final {
        auto result =
            std::make_unique<QueryPrimaryKeyLookup>(table, opInfo.copy(), tableInfo.copy(),
                keyEvaluator->copy(), children[0]->copy(), getOperatorID(), printInfo->copy());
        result->localKey = localKey;
        result->namespaceScope = namespaceScope;
        result->namespaceScopeSources = namespaceScopeSources;
        return result;
    }

private:
    // A key that is unique among the rows probed: at most one row per input row.
    bool lookupUnique(ExecutionContext* context);
    // A LOCAL key probed in several namespaces: one row per input row and match.
    bool lookupPerNamespace(ExecutionContext* context);

private:
    storage::NodeTable* table;
    ScanOpInfo opInfo;
    ScanNodeTableInfo tableInfo;
    std::unique_ptr<evaluator::ExpressionEvaluator> keyEvaluator;
    common::ValueVector* nodeIDVector = nullptr;
    std::vector<common::ValueVector*> outVectors;
    std::unique_ptr<storage::TableScanState> scanState;

    bool localKey = false;
    common::NamespaceSet namespaceScope;
    std::vector<std::shared_ptr<const function::NamespaceScopeSource>> namespaceScopeSources;
    // The scope of this execution. One namespace is the common case and keeps the batched path.
    common::NamespaceSet resolvedScope;
    std::optional<common::namespace_id_t> singleNamespace;
    // lookupPerNamespace: the input rows of the current batch not probed yet, and the matches of
    // the last probed one (at position matchedInputPos) not emitted yet.
    common::sel_t inputCursor = 0;
    common::sel_t numInputRows = 0;
    common::sel_t matchedInputPos = 0;
    std::vector<common::offset_t> matches;
    common::idx_t matchCursor = 0;
};

} // namespace processor
} // namespace riag
