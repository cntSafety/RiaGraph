#include <limits>

#include "api_test/api_test.h"
#include "catalog/catalog.h"
#include "catalog/catalog_entry/node_table_catalog_entry.h"
#include "storage/index/index.h"
#include "storage/storage_manager.h"
#include "storage/table/node_table.h"
#include "test_helper/test_helper.h"
#include "transaction/transaction.h"
#include <format>

using namespace riag::common;
using namespace riag::catalog;
using namespace riag::storage;
using namespace riag::testing;
using namespace riag::main;
using namespace riag::transaction;

namespace {

// A SET or DELETE keeps the old entries of an ART secondary index for the snapshots that predate
// it (#180), and they are erased when no snapshot needs them. A lookup re-checks what the index
// returns, so a query cannot tell whether that happened: these tests count the entries the tree
// holds. The entries of a few rows are erased by their keys, those of many rows by one pass over
// the index (#320); both must leave one entry per row that holds a value.
class ArtIndexStaleEntriesTest : public ApiTest {
public:
    static constexpr uint64_t NUM_ROWS = 1000;

    void SetUp() override {
        BaseGraphTest::SetUp();
        createDBAndConn();
        run("CREATE NODE TABLE foo(id INT64, v INT64, s STRING, PRIMARY KEY (id))");
        run(std::format("UNWIND range(1, {}) AS i CREATE (:foo {{id: i, v: i, s: concat('s', "
                        "to_string(i % 10))}})",
            NUM_ROWS));
        run("CREATE ART INDEX foo_v FOR (f:foo) ON (f.v)");
        run("CREATE ART INDEX foo_s FOR (f:foo) ON (f.s)");
    }

    void run(const std::string& query) { run(*conn, query); }

    static void run(Connection& connection, const std::string& query) {
        const auto result = connection.query(query);
        ASSERT_TRUE(result->isSuccess()) << query << ": " << result->toString();
    }

    static std::vector<std::string> rows(Connection& connection, const std::string& query) {
        const auto result = connection.query(query);
        EXPECT_TRUE(result->isSuccess()) << query << ": " << result->toString();
        return TestHelper::convertResultToString(*result);
    }

    uint64_t numEntries(const std::string& indexName) {
        auto* entry = database->getCatalog()
                          ->getTableCatalogEntry(&DUMMY_CHECKPOINT_TRANSACTION, "foo")
                          ->ptrCast<NodeTableCatalogEntry>();
        auto& table =
            database->getStorageManager()->getTable(entry->getTableID())->cast<NodeTable>();
        std::vector<offset_t> offsets;
        table.getIndex(indexName).value()->scanPrimaryKeyRange(nullptr, 0, true, nullptr, 0, true,
            std::numeric_limits<idx_t>::max(), offsets, [](offset_t) { return true; });
        return offsets.size();
    }
};

} // namespace

TEST_F(ArtIndexStaleEntriesTest, FewRowsAreCleanedByTheirKeys) {
    run("MATCH (f:foo {id: 1}) SET f.v = 5000");
    EXPECT_EQ(numEntries("foo_v"), NUM_ROWS);
    // Several values in one transaction, a value the row had before, and NULL.
    run("BEGIN TRANSACTION");
    run("MATCH (f:foo {id: 1}) SET f.v = 5001");
    run("MATCH (f:foo {id: 1}) SET f.v = 5002");
    run("MATCH (f:foo {id: 1}) SET f.v = 5000");
    run("MATCH (f:foo {id: 2}) SET f.v = 6000");
    run("MATCH (f:foo {id: 2}) SET f.v = NULL");
    run("MATCH (f:foo {id: 3}) SET f.s = 'other'");
    run("COMMIT");
    EXPECT_EQ(numEntries("foo_v"), NUM_ROWS - 1);
    EXPECT_EQ(numEntries("foo_s"), NUM_ROWS);
    EXPECT_EQ(rows(*conn, "MATCH (f:foo) WHERE f.v = 5000 RETURN f.id"),
        std::vector<std::string>{"1"});
    // A rollback leaves the entries of the values the rows had before it.
    run("BEGIN TRANSACTION");
    run("MATCH (f:foo {id: 3}) SET f.v = 7000");
    run("MATCH (f:foo {id: 2}) SET f.v = 7001");
    run("MATCH (f:foo {id: 4}) DELETE f");
    run("ROLLBACK");
    EXPECT_EQ(numEntries("foo_v"), NUM_ROWS - 1);
    EXPECT_EQ(numEntries("foo_s"), NUM_ROWS);
    EXPECT_EQ(rows(*conn, "MATCH (f:foo) WHERE f.v = 3 OR f.v = 4 RETURN f.id ORDER BY f.id"),
        (std::vector<std::string>{"3", "4"}));
    // A DELETE erases the row's entry in every index, also the one of a value set before it in
    // the same transaction.
    run("BEGIN TRANSACTION");
    run("MATCH (f:foo {id: 5}) SET f.v = 8000");
    run("MATCH (f:foo {id: 5}) DELETE f");
    run("MATCH (f:foo {id: 6}) DELETE f");
    run("COMMIT");
    EXPECT_EQ(numEntries("foo_v"), NUM_ROWS - 3);
    EXPECT_EQ(numEntries("foo_s"), NUM_ROWS - 2);
    run("MATCH (f:foo {id: 2}) SET f.v = 2");
    EXPECT_EQ(numEntries("foo_v"), NUM_ROWS - 2);
    // The same on the tree a checkpoint wrote.
    run("CHECKPOINT");
    run("MATCH (f:foo {id: 7}) SET f.v = 9000");
    run("MATCH (f:foo {id: 8}) DELETE f");
    EXPECT_EQ(numEntries("foo_v"), NUM_ROWS - 3);
    EXPECT_EQ(numEntries("foo_s"), NUM_ROWS - 3);
    EXPECT_EQ(rows(*conn, "MATCH (f:foo) WHERE f.v = 9000 RETURN f.id"),
        std::vector<std::string>{"7"});
    EXPECT_TRUE(rows(*conn, "MATCH (f:foo) WHERE f.v = 7 RETURN f.id").empty());
}

TEST_F(ArtIndexStaleEntriesTest, EntriesAnOpenSnapshotNeedsAreKept) {
    Connection reader{database.get()};
    run(reader, "BEGIN TRANSACTION READ ONLY");
    EXPECT_EQ(rows(reader, "MATCH (f:foo) WHERE f.v = 1 RETURN f.id"),
        std::vector<std::string>{"1"});
    run("MATCH (f:foo {id: 1}) SET f.v = 5000");
    run("MATCH (f:foo {id: 1}) SET f.v = 5001");
    run("MATCH (f:foo {id: 2}) DELETE f");
    EXPECT_EQ(numEntries("foo_v"), NUM_ROWS + 2);
    EXPECT_EQ(rows(reader, "MATCH (f:foo) WHERE f.v = 1 OR f.v = 2 RETURN f.id ORDER BY f.id"),
        (std::vector<std::string>{"1", "2"}));
    EXPECT_TRUE(rows(reader, "MATCH (f:foo) WHERE f.v = 5001 RETURN f.id").empty());
    run(reader, "COMMIT");
    // The next writer of the table to end erases them, with those of its own change.
    run("MATCH (f:foo {id: 3}) SET f.v = 5003");
    EXPECT_EQ(numEntries("foo_v"), NUM_ROWS - 1);
    EXPECT_EQ(rows(*conn, "MATCH (f:foo) WHERE f.v = 5001 RETURN f.id"),
        std::vector<std::string>{"1"});
}

TEST_F(ArtIndexStaleEntriesTest, ManyRowsAreCleanedByAPass) {
    run("MATCH (f:foo) SET f.v = f.v + 10000");
    EXPECT_EQ(numEntries("foo_v"), NUM_ROWS);
    run("BEGIN TRANSACTION");
    run("MATCH (f:foo) SET f.v = f.v + 10000");
    run("MATCH (f:foo) WHERE f.id % 2 = 0 DELETE f");
    run("ROLLBACK");
    EXPECT_EQ(numEntries("foo_v"), NUM_ROWS);
    EXPECT_EQ(numEntries("foo_s"), NUM_ROWS);
    // Rows that wait with their keys join the pass of a later transaction.
    {
        Connection reader{database.get()};
        run(reader, "BEGIN TRANSACTION READ ONLY");
        EXPECT_EQ(rows(reader, "MATCH (f:foo) WHERE f.v = 10001 RETURN f.id"),
            std::vector<std::string>{"1"});
        run("MATCH (f:foo {id: 1}) SET f.v = 1");
        EXPECT_EQ(numEntries("foo_v"), NUM_ROWS + 1);
        run(reader, "COMMIT");
    }
    run("MATCH (f:foo) WHERE f.id % 2 = 0 DELETE f");
    EXPECT_EQ(numEntries("foo_v"), NUM_ROWS / 2);
    EXPECT_EQ(numEntries("foo_s"), NUM_ROWS / 2);
    EXPECT_EQ(rows(*conn, "MATCH (f:foo) WHERE f.v = 1 OR f.v = 10002 RETURN f.id"),
        std::vector<std::string>{"1"});
}

// A SET that reaches the table only through WAL replay maintains the index as the original one did
// (#330): the row is found by its new value, its old entries are gone, and the checkpoint after the
// replay keeps it so.
TEST_F(ArtIndexStaleEntriesTest, ReplayedSetsAreIndexed) {
    if (inMemMode) {
        GTEST_SKIP();
    }
    run("CHECKPOINT");
    run("CALL force_checkpoint_on_close=false");
    run("MATCH (f:foo {id: 1}) SET f.v = 5000");
    run("BEGIN TRANSACTION");
    run("MATCH (f:foo {id: 2}) SET f.v = 5001");
    run("MATCH (f:foo {id: 2}) SET f.v = 5002");
    run("COMMIT");
    run("MATCH (f:foo {id: 3}) SET f.s = 'other'");
    run("MATCH (f:foo {id: 4}) SET f.v = NULL");
    run("MATCH (f:foo {id: 5}) SET f.v = 6000");
    run("MATCH (f:foo {id: 5}) SET f.v = 5");
    run("BEGIN TRANSACTION");
    run("MATCH (f:foo {id: 6}) SET f.v = 7000");
    run("ROLLBACK");
    // The database is closed without a checkpoint: the SETs are in the WAL only.
    const auto check = [&]() {
        EXPECT_EQ(numEntries("foo_v"), NUM_ROWS - 1);
        EXPECT_EQ(numEntries("foo_s"), NUM_ROWS);
        EXPECT_EQ(rows(*conn, "MATCH (f:foo) WHERE f.v = 5000 RETURN f.id"),
            std::vector<std::string>{"1"});
        EXPECT_EQ(rows(*conn, "MATCH (f:foo) WHERE f.v = 5002 RETURN f.id"),
            std::vector<std::string>{"2"});
        EXPECT_EQ(rows(*conn, "MATCH (f:foo) WHERE f.s = 'other' RETURN f.id"),
            std::vector<std::string>{"3"});
        EXPECT_EQ(rows(*conn, "MATCH (f:foo) WHERE f.v = 5 OR f.v = 6 RETURN f.id ORDER BY f.id"),
            (std::vector<std::string>{"5", "6"}));
        EXPECT_TRUE(rows(*conn,
            "MATCH (f:foo) WHERE f.v = 1 OR f.v = 2 OR f.v = 4 OR f.v = 5001 OR f.v = 6000 OR "
            "f.v = 7000 RETURN f.id")
                        .empty());
    };
    conn.reset();
    createDBAndConn();
    check();
    run("CHECKPOINT");
    conn.reset();
    createDBAndConn();
    check();
}

// A transaction that changes row after row stops recording keys once a pass is cheaper.
TEST_F(ArtIndexStaleEntriesTest, ATransactionGrowsFromKeysToAPass) {
    run("BEGIN TRANSACTION");
    for (auto id = 1u; id <= 100; ++id) {
        run(std::format("MATCH (f:foo {{id: {}}}) SET f.v = {}", id, 20000 + id));
    }
    run("MATCH (f:foo {id: 1}) SET f.v = 30000");
    run("MATCH (f:foo {id: 100}) DELETE f");
    run("COMMIT");
    EXPECT_EQ(numEntries("foo_v"), NUM_ROWS - 1);
    EXPECT_EQ(numEntries("foo_s"), NUM_ROWS - 1);
    EXPECT_EQ(rows(*conn, "MATCH (f:foo) WHERE f.v = 30000 OR f.v = 20001 RETURN f.id"),
        std::vector<std::string>{"1"});
}
