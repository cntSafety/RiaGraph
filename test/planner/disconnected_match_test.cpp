#include <memory>
#include <string>

#include "graph_test/base_graph_test.h"
#include "gtest/gtest.h"
#include "main/connection.h"
#include "main/database.h"
#include "processor/result/flat_tuple.h"
#include "test_helper/test_helper.h"
#include <format>

using namespace riag::common;
using namespace riag::main;

namespace riag {
namespace testing {

// A MATCH of disconnected patterns after an earlier clause, each tied to that clause:
//   UNWIND range(1, n) AS i MATCH (a:L {id: i}), (b:L {id: i + 1}) CREATE (a)-[:E]->(b)
// used to cross-product a full scan of L with another full scan of L before either met i, and
// to hash that product on a.id. The build side grew with the square of the table, not with n:
// a 64 MiB pool was full at 30k rows of L even for n = 10 (RiaGraphDev#221). The patterns are
// now joined onto the UNWIND one at a time, so each build side is at most one scan of L.
struct DisconnectedMatchCase {
    bool localKey;
    bool inMemory;
};

class DisconnectedMatchTest : public ::testing::TestWithParam<DisconnectedMatchCase> {
protected:
    // Before the fix the statements below needed about 64 MB of pool for this table.
    static constexpr auto numRows = 30000;
    static constexpr auto numEdges = 2000;

    void SetUp() override {
        if (!GetParam().inMemory) {
            databasePath = TestHelper::getTempDBPathStr(
                std::string("DisconnectedMatchTest.") +
                ::testing::UnitTest::GetInstance()->current_test_info()->name());
            removeParentDirectoryOfDBPath(databasePath);
        }
        SystemConfig config;
        config.bufferPoolSize = 32 * 1024 * 1024;
        config.maxNumThreads = 2;
        database = std::make_unique<Database>(databasePath, config);
        conn = std::make_unique<Connection>(database.get());
        // The reported shape keys L by a LOCAL primary key inside a namespace; a global key
        // without namespaces failed the same way, so both are covered.
        if (GetParam().localKey) {
            selector = " IN big";
            run("CREATE NAMESPACE big");
            run("CREATE NODE TABLE L IN big (id INT64 LOCAL PRIMARY KEY)");
            run("CREATE REL TABLE E IN big (FROM L TO L)");
        } else {
            run("CREATE NODE TABLE L (id INT64 PRIMARY KEY)");
            run("CREATE REL TABLE E (FROM L TO L)");
        }
        run(std::format("UNWIND range(1, {}) AS i CREATE (:L {{id: i}}{})", numRows, selector));
    }

    void TearDown() override {
        conn.reset();
        database.reset();
        if (!databasePath.empty()) {
            removeParentDirectoryOfDBPath(databasePath);
        }
    }

    void run(const std::string& query) {
        auto result = conn->query(query);
        ASSERT_TRUE(result->isSuccess()) << query << "\n" << result->getErrorMessage();
    }

    int64_t count(const std::string& query) {
        auto result = conn->query(query);
        EXPECT_TRUE(result->isSuccess()) << query << "\n" << result->getErrorMessage();
        if (!result->isSuccess() || !result->hasNext()) {
            return -1;
        }
        return result->getNext()->getValue(0)->getValue<int64_t>();
    }

    std::string databasePath;
    std::string selector;
    std::unique_ptr<Database> database;
    std::unique_ptr<Connection> conn;
};

TEST_P(DisconnectedMatchTest, PatternsCorrelatedWithUnwindDoNotFillTheBufferPool) {
    const auto& sel = selector;
    EXPECT_EQ(count(std::format("UNWIND range(1, 10) AS i MATCH (a:L {{id: i}}{0}), "
                                "(b:L {{id: i + 1}}{0}) RETURN count(*)",
                  sel)),
        10);
    run(std::format("UNWIND range(1, {1}) AS i MATCH (a:L {{id: i}}{0}), (b:L {{id: i + 1}}{0}) "
                    "CREATE (a)-[:E{0}]->(b)",
        sel, numEdges));
    EXPECT_EQ(count(std::format("MATCH (a:L{0})-[e:E{0}]->(b:L{0}) RETURN count(*)", sel)),
        numEdges);
    EXPECT_EQ(count(std::format("MATCH (a:L{0})-[e:E{0}]->(b:L{0}) WHERE b.id <> a.id + 1 "
                                "RETURN count(*)",
                  sel)),
        0);
    // The same pair from the other end: the second pattern is the one keyed by i.
    EXPECT_EQ(count(std::format("UNWIND range(2, 11) AS i MATCH (a:L {{id: i - 1}}{0}), "
                                "(b:L {{id: i}}{0}) RETURN count(*)",
                  sel)),
        10);
}

TEST_P(DisconnectedMatchTest, PredicatesAcrossPatternsStillApply) {
    const auto& sel = selector;
    // A predicate over both patterns can only run once both are joined.
    EXPECT_EQ(count(std::format("UNWIND range(1, 10) AS i MATCH (a:L {{id: i}}{0}), "
                                "(b:L {{id: i + 1}}{0}) WHERE a.id + b.id > 15 RETURN count(*)",
                  sel)),
        3);
    // A pattern not tied to the UNWIND at all stays a cross product.
    EXPECT_EQ(count(std::format("UNWIND range(1, 3) AS i MATCH (a:L {{id: i}}{0}), (b:L{0}) "
                                "WHERE b.id <= 4 RETURN count(*)",
                  sel)),
        12);
    // A row the first pattern does not match drops out; one with no match in the second too.
    EXPECT_EQ(count(std::format("UNWIND [0, 1, {1}] AS i MATCH (a:L {{id: i}}{0}), "
                                "(b:L {{id: i + 1}}{0}) RETURN count(*)",
                  sel, numRows)),
        1);
}

INSTANTIATE_TEST_SUITE_P(DisconnectedMatch, DisconnectedMatchTest,
    ::testing::Values(DisconnectedMatchCase{false, true}, DisconnectedMatchCase{false, false},
        DisconnectedMatchCase{true, true}, DisconnectedMatchCase{true, false}),
    [](const ::testing::TestParamInfo<DisconnectedMatchCase>& info) {
        return std::string(info.param.localKey ? "LocalKey" : "GlobalKey") +
               (info.param.inMemory ? "InMemory" : "OnDisk");
    });

} // namespace testing
} // namespace riag
