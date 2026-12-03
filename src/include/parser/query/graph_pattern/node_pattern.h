#pragma once

#include <optional>
#include <string>

#include "common/copy_constructors.h"
#include "parser/expression/parsed_expression.h"
#include "parser/namespace_selector.h"

namespace riag {
namespace parser {

class NodePattern {
public:
    NodePattern(std::string name, std::vector<std::string> tableNames,
        std::vector<s_parsed_expr_pair> propertyKeyVals)
        : variableName{std::move(name)}, tableNames{std::move(tableNames)},
          propertyKeyVals{std::move(propertyKeyVals)} {}
    EXPLICIT_COPY_DEFAULT_MOVE(NodePattern);

    virtual ~NodePattern() = default;

    inline std::string getVariableName() const { return variableName; }

    inline std::vector<std::string> getTableNames() const { return tableNames; }

    inline const std::vector<s_parsed_expr_pair>& getPropertyKeyVals() const {
        return propertyKeyVals;
    }
    inline std::vector<s_parsed_expr_pair>& getPropertyKeyValsUnsafe() { return propertyKeyVals; }

    void setNamespaceSelector(NamespaceSelector selector) {
        namespaceSelector = std::move(selector);
    }
    const std::optional<NamespaceSelector>& getNamespaceSelector() const {
        return namespaceSelector;
    }

    void serialize(common::Serializer& serializer) const;
    static NodePattern deserialize(common::Deserializer& deserializer);

protected:
    // A pattern is copied and serialized as part of the subquery expression that holds it
    // (ParsedSubqueryExpression): in a lambda body, a macro body or a macro argument.
    NodePattern(const NodePattern& other)
        : variableName{other.variableName}, tableNames{other.tableNames},
          namespaceSelector{other.namespaceSelector} {
        propertyKeyVals.reserve(other.propertyKeyVals.size());
        for (auto& [key, val] : other.propertyKeyVals) {
            propertyKeyVals.emplace_back(key, val->copy());
        }
    }

protected:
    std::string variableName;
    std::vector<std::string> tableNames;
    std::vector<s_parsed_expr_pair> propertyKeyVals;
    std::optional<NamespaceSelector> namespaceSelector;
};

} // namespace parser
} // namespace riag
