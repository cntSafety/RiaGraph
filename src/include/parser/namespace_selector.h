#pragma once

#include <string>
#include <vector>

namespace riag::parser {

// Presence is represented by optional<NamespaceSelector> on the owning AST node.
// `all` distinguishes explicit ALL NAMESPACES from a finite identifier list.
// The GLOBAL token is recorded separately so quoted identifiers remain identifiers.
// A parameter selector (`IN $ns`) names its parameter instead; its names arrive with the
// value, as a STRING or a STRING[] (namespace.md, section 6.2).
struct NamespaceSelector {
    bool all = false;
    bool global = false;
    std::vector<std::string> names;
    std::string parameter;

    bool isParameter() const { return !parameter.empty(); }
};

struct NamespaceMove {
    std::string variable;
    NamespaceSelector destination;
};

} // namespace riag::parser
