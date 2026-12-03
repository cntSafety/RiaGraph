#include <string>
#include <utility>
#include <vector>

#include "glob/glob.hpp"
#include "gtest/gtest.h"

// The vendored glob translates a pattern to an RE2 regex the way CPython's fnmatch.translate
// does. The bracket set-difference branch ("--") used to read past a string literal and produced
// regexes that RE2 rejected; these cases pin the translation to CPython 3.12's answers.

namespace {

// The single characters every pattern is matched against.
const std::string candidates = "abcdez-]!^\\&~|[";

// Pattern, and the candidates CPython's fnmatch.fnmatchcase matches with it (generated with
// CPython 3.12).
const std::vector<std::pair<std::string, std::string>> cases = {
    {"[a--b]", "b"},
    {"[a-b]", "ab"},
    {"[!a-b]", "cdez-]!^\\&~|["},
    {"[a-]", "a-"},
    {"[-a]", "a-"},
    {"[!-a]", "bcdez]!^\\&~|["},
    {"[]a]", "a]"},
    {"[!]a]", "bcdez-!^\\&~|["},
    {"[]]", "]"},
    {"[!]]", "abcdez-!^\\&~|["},
    {"[a--c]", "c"},
    {"[z-a]", ""},
    {"[a-c-e]", "abce-"},
    {"[--z]", "abcdez-]^\\["},
    {"[!--]", "abcdez]!^\\&~|["},
    {"[^a]", "a^"},
    {"[\\]", "\\"},
    {"[a\\-c]", "abc]^\\"},
    {"[a-c--e]", "abcde-]^\\["},
    {"[]-a]", "a]^"},
    {"[!]-a]", "bcdez-!\\&~|["},
    {"[--]", "-"},
    {"[-]", "-"},
    {"[!-]", "abcdez]!^\\&~|["},
    {"[a-c--]", "abc-"},
    {"[!a--b]", "acdez-]!^\\&~|["},
    {"[a&&b]", "ab&"},
    {"[a~~b]", "ab~"},
    {"[a||b]", "ab|"},
    {"[!z-a]", "abcdez-]!^\\&~|["},
    {"[[]", "["},
    {"[!!]", "abcdez-]^\\&~|["},
    {"[!]", ""},
};

} // namespace

TEST(GlobTest, BracketExpressionsMatchCPythonFnmatch) {
    for (const auto& [pattern, expected] : cases) {
        std::string matched;
        for (auto c : candidates) {
            if (glob::fnmatch(glob::fs::path(std::string(1, c)), pattern)) {
                matched.push_back(c);
            }
        }
        EXPECT_EQ(matched, expected) << "pattern " << pattern << " -> " << glob::translate(pattern);
    }
}

TEST(GlobTest, SetDifferenceFollowedByLiteral) {
    // The fuzz reproducer of RiaGraphDev#241: the old translation read past the literal "-" here.
    const std::string pattern = "[a--b]yyyyyyyyyyyy";
    EXPECT_TRUE(glob::fnmatch(glob::fs::path("byyyyyyyyyyyy"), pattern));
    EXPECT_FALSE(glob::fnmatch(glob::fs::path("ayyyyyyyyyyyy"), pattern));
    EXPECT_FALSE(glob::fnmatch(glob::fs::path("-yyyyyyyyyyyy"), pattern));
}

TEST(GlobTest, PlainRangesKeepMatching) {
    EXPECT_TRUE(glob::fnmatch(glob::fs::path("vPerson1.csv"), "vPerson[0-9].csv"));
    EXPECT_TRUE(glob::fnmatch(glob::fs::path("vPerson2.csv"), "vPerson[!13].csv"));
    EXPECT_FALSE(glob::fnmatch(glob::fs::path("vPerson1.csv"), "vPerson[!13].csv"));
    EXPECT_TRUE(glob::fnmatch(glob::fs::path("eKnows1.csv"), "eK*[0-9a-z].csv"));
}
