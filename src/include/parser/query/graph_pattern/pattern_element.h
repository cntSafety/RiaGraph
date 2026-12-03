#pragma once

#include <vector>

#include "pattern_element_chain.h"

namespace riag {
namespace parser {

class PatternElement {
public:
    explicit PatternElement(NodePattern nodePattern) : nodePattern{std::move(nodePattern)} {}
    EXPLICIT_COPY_DEFAULT_MOVE(PatternElement);

    inline void setPathName(std::string name) { pathName = std::move(name); }
    inline bool hasPathName() const { return !pathName.empty(); }
    inline std::string getPathName() const { return pathName; }

    inline const NodePattern* getFirstNodePattern() const { return &nodePattern; }
    inline NodePattern* getFirstNodePatternUnsafe() { return &nodePattern; }

    inline void addPatternElementChain(PatternElementChain chain) {
        patternElementChains.push_back(std::move(chain));
    }
    inline uint32_t getNumPatternElementChains() const { return patternElementChains.size(); }
    inline const PatternElementChain* getPatternElementChain(uint32_t idx) const {
        return &patternElementChains[idx];
    }
    inline PatternElementChain* getPatternElementChainUnsafe(uint32_t idx) {
        return &patternElementChains[idx];
    }

    void serialize(common::Serializer& serializer) const;
    static PatternElement deserialize(common::Deserializer& deserializer);

private:
    PatternElement(const PatternElement& other)
        : pathName{other.pathName}, nodePattern{other.nodePattern.copy()},
          patternElementChains{copyVector(other.patternElementChains)} {}

private:
    std::string pathName;
    NodePattern nodePattern;
    std::vector<PatternElementChain> patternElementChains;
};

} // namespace parser
} // namespace riag
