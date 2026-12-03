#pragma once

#include "rel_pattern.h"

namespace riag {
namespace parser {

class PatternElementChain {
public:
    PatternElementChain(RelPattern relPattern, NodePattern nodePattern)
        : relPattern{std::move(relPattern)}, nodePattern{std::move(nodePattern)} {}
    EXPLICIT_COPY_DEFAULT_MOVE(PatternElementChain);

    inline const RelPattern* getRelPattern() const { return &relPattern; }
    inline RelPattern* getRelPatternUnsafe() { return &relPattern; }

    inline const NodePattern* getNodePattern() const { return &nodePattern; }
    inline NodePattern* getNodePatternUnsafe() { return &nodePattern; }

    void serialize(common::Serializer& serializer) const;
    static PatternElementChain deserialize(common::Deserializer& deserializer);

private:
    PatternElementChain(const PatternElementChain& other)
        : relPattern{other.relPattern.copy()}, nodePattern{other.nodePattern.copy()} {}

private:
    RelPattern relPattern;
    NodePattern nodePattern;
};

} // namespace parser
} // namespace riag
