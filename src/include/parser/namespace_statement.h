#pragma once

#include "namespace_selector.h"
#include "statement.h"

namespace riag::parser {

enum class NamespaceAction : uint8_t {
    CREATE,
    DROP,
    USE,
    TABLE_ADD,
    TABLE_REMOVE,
    TABLE_SET,
    RENAME
};

class NamespaceStatement final : public Statement {
public:
    explicit NamespaceStatement(NamespaceAction action)
        : Statement{common::StatementType::NAMESPACE}, action{action} {}

    NamespaceAction action;
    std::string name;
    // CREATE/DROP NAMESPACE $n: the parameter that holds the name; `name` is then empty.
    std::string nameParameter;
    // RENAME only: the namespace's new name.
    std::string newName;
    // `name` / `newName` is the unquoted keyword GLOBAL (any casing), which denotes the implicit
    // namespace; a quoted `GLOBAL` is an ordinary name. The binder rejects the keyword here.
    bool nameIsGlobal = false;
    bool newNameIsGlobal = false;
    bool ifExists = false;
    NamespaceSelector selector;
};

} // namespace riag::parser
