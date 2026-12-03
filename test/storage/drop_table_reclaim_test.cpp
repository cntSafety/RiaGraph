#include <filesystem>
#include <memory>
#include <string>

#include "catalog/catalog.h"
#include "catalog/catalog_entry/rel_group_catalog_entry.h"
#include "catalog/catalog_entry/table_catalog_entry.h"
#include "graph_test/base_graph_test.h"
#include "gtest/gtest.h"
#include "main/connection.h"
#include "main/database.h"
#include "processor/result/flat_tuple.h"
#include "storage/buffer_manager/buffer_manager.h"
#include "storage/buffer_manager/memory_manager.h"
#include "storage/storage_manager.h"
#include "test_helper/test_helper.h"
#include "transaction/transaction.h"
#include <format>

using namespace riag::common;
using namespace riag::main;

namespace riag {
namespace testing {

// A dropped table keeps its storage, and the buffer-pool memory behind it, until it is
// reclaimed: by a checkpoint on disk, and once no transaction can still see it in memory. A DROP
// writes almost no WAL, so the size-based auto-checkpoint never fired for it, and an in-memory
// database never checkpoints at all: every DROP TABLE / CREATE TABLE / reload cycle kept about
// 1 MB of the pool, and a 256 MiB pool was full after 224 cycles (RiaGraphDev#235).
class DropTableReclaimTest : public ::testing::TestWithParam<bool /* inMemory */> {
protected:
    void SetUp() override {
        if (!GetParam()) {
            databasePath = TestHelper::getTempDBPathStr(
                std::string("DropTableReclaimTest.") +
                ::testing::UnitTest::GetInstance()->current_test_info()->name());
            removeParentDirectoryOfDBPath(databasePath);
        }
        SystemConfig config;
        config.bufferPoolSize = 32 * 1024 * 1024;
        config.maxNumThreads = 2;
        database = std::make_unique<Database>(databasePath, config);
        conn = std::make_unique<Connection>(database.get());
    }

    void TearDown() override {
        conn.reset();
        database.reset();
        if (!databasePath.empty()) {
            removeParentDirectoryOfDBPath(databasePath);
        }
    }

    void run(Connection& connection, const std::string& query) {
        auto result = connection.query(query);
        ASSERT_TRUE(result->isSuccess()) << query << "\n" << result->getErrorMessage();
    }

    int64_t count(Connection& connection, const std::string& query) {
        auto result = connection.query(query);
        EXPECT_TRUE(result->isSuccess()) << query << "\n" << result->getErrorMessage();
        if (!result->isSuccess() || !result->hasNext()) {
            return -1;
        }
        return result->getNext()->getValue(0)->getValue<int64_t>();
    }

    // The runner's pattern: drop both tables, recreate them, reload with single statements.
    void dropCreateReload(int cycle) {
        run(*conn, "DROP TABLE IF EXISTS KN");
        run(*conn, "DROP TABLE IF EXISTS P");
        run(*conn, "CREATE NODE TABLE P(id INT64, name STRING, g INT64, PRIMARY KEY(id))");
        run(*conn, "CREATE REL TABLE KN(FROM P TO P, w INT64)");
        for (auto i = 0; i < 20; i++) {
            run(*conn, std::format("CREATE (:P {{id: {}, name: 'n{}', g: {}}})", i, cycle, i % 5));
        }
        for (auto i = 0; i < 20; i++) {
            run(*conn,
                std::format(
                    "MATCH (a:P {{id: {}}}), (b:P {{id: {}}}) CREATE (a)-[:KN {{w: {}}}]->(b)", i,
                    (i * 7 + cycle) % 20, i));
        }
    }

    uint64_t usedMemory() const {
        return database->getMemoryManager()->getBufferManager()->getUsedMemory();
    }

    common::table_id_t tableID(const std::string& name) const {
        return database->getCatalog()
            ->getTableCatalogEntry(&transaction::DUMMY_CHECKPOINT_TRANSACTION, name)
            ->getTableID();
    }

    // The storage of a rel group lives under the IDs of its FROM/TO pairs, not the group's.
    common::table_id_t relTableID(const std::string& name) const {
        return database->getCatalog()
            ->getTableCatalogEntry(&transaction::DUMMY_CHECKPOINT_TRANSACTION, name)
            ->constCast<catalog::RelGroupCatalogEntry>()
            .getRelEntryInfos()
            .front()
            .oid;
    }

    std::string databasePath;
    std::unique_ptr<Database> database;
    std::unique_ptr<Connection> conn;
};

TEST_P(DropTableReclaimTest, DropCreateCyclesDoNotFillTheBufferPool) {
    // Before the fix the 32 MiB pool was full at cycle 27; 60 cycles would need about 70 MB.
    constexpr auto numCycles = 60;
    uint64_t baseline = 0;
    for (auto cycle = 0; cycle < numCycles; cycle++) {
        dropCreateReload(cycle);
        if (HasFatalFailure()) {
            FAIL() << "cycle " << cycle << " failed, pool use " << usedMemory();
        }
        if (cycle == 4) {
            baseline = usedMemory();
        }
    }
    EXPECT_EQ(count(*conn, "MATCH (n:P) RETURN count(*)"), 20);
    EXPECT_EQ(count(*conn, "MATCH ()-[k:KN]->() RETURN count(*)"), 20);
    // Flat, not merely below the limit: one cycle's worth of drift at most.
    EXPECT_LE(usedMemory(), baseline + 1024 * 1024)
        << "baseline after 5 cycles " << baseline << ", after " << numCycles << " " << usedMemory();
}

// A read transaction that began before the DROP still sees the table through its snapshot, so
// its storage must outlive that transaction even though the DROP now reclaims promptly.
TEST_P(DropTableReclaimTest, OpenReaderKeepsDroppedTableUntilItEnds) {
    dropCreateReload(0);
    const auto pID = tableID("P");
    const auto knID = relTableID("KN");
    Connection reader(database.get());
    run(reader, "BEGIN TRANSACTION READ ONLY");
    EXPECT_EQ(count(reader, "MATCH (n:P) RETURN count(*)"), 20);
    run(*conn, "DROP TABLE KN");
    run(*conn, "DROP TABLE P");
    if (!GetParam()) {
        run(*conn, "CHECKPOINT");
    }
    auto* storageManager = database->getStorageManager();
    EXPECT_TRUE(storageManager->containsTable(pID));
    EXPECT_TRUE(storageManager->containsTable(knID));
    EXPECT_EQ(count(reader, "MATCH (n:P) RETURN count(*)"), 20);
    // sum() over INT64 is INT128; cast so the helper's INT64 read is well-typed.
    EXPECT_EQ(count(reader, "MATCH (n:P) RETURN CAST(sum(n.g) AS INT64)"), 40);
    EXPECT_EQ(count(reader, "MATCH ()-[k:KN]->() RETURN count(*)"), 20);
    run(reader, "COMMIT");
    if (!GetParam()) {
        run(*conn, "CHECKPOINT");
    }
    EXPECT_FALSE(storageManager->containsTable(pID));
    EXPECT_FALSE(storageManager->containsTable(knID));
    run(*conn, "CREATE NODE TABLE P(id INT64, name STRING, g INT64, PRIMARY KEY(id))");
    EXPECT_EQ(count(*conn, "MATCH (n:P) RETURN count(*)"), 0);
}

// The reader guard above keeps a dropped table's storage while a reader from before the DROP is
// open, but the checkpoint that runs meanwhile already writes a catalog and table metadata
// without the table. If its free list does not own the table's pages either, a crash before the
// in-memory reclaim leaves them referenced by nothing: re-creating the table then grew the file
// by the table's size, for good (RiaGraphDev#294).
TEST_P(DropTableReclaimTest, CrashAfterCheckpointUnderOpenReaderDoesNotLeakDroppedTable) {
    if (GetParam()) {
        GTEST_SKIP();
    }
    constexpr auto numRows = 20000;
    const auto fillBig = [&]() {
        run(*conn, "CREATE NODE TABLE Big(id INT64, g INT64, s STRING, PRIMARY KEY(id))");
        run(*conn, "CREATE REL TABLE BigRel(FROM Big TO Big, w INT64)");
        run(*conn, "CREATE ART INDEX big_g FOR (b:Big) ON (b.g)");
        run(*conn, std::format("UNWIND range(1, {}) AS i CREATE (:Big {{id: i, g: i % 97, s: "
                               "'payload-' + cast(i, 'STRING') + '-xxxxxxxxxxxxxxxxxxxxxxxx'}})",
                       numRows));
        run(*conn, std::format("UNWIND range(1, {}) AS i MATCH (a:Big {{id: i}}), (b:Big {{id: i "
                               "+ 1}}) CREATE (a)-[:BigRel {{w: i}}]->(b)",
                       numRows - 1));
    };
    const auto fileSize = [&]() { return std::filesystem::file_size(databasePath); };
    run(*conn, "CALL auto_checkpoint=false");
    run(*conn, "CALL force_checkpoint_on_close=false");
    run(*conn, "CREATE NODE TABLE Keep(id INT64, PRIMARY KEY(id))");
    run(*conn, "CREATE (:Keep {id: 1})");
    fillBig();
    run(*conn, "CHECKPOINT");
    const auto sizeWithBig = fileSize();

    auto reader = std::make_unique<Connection>(database.get());
    run(*reader, "BEGIN TRANSACTION READ ONLY");
    EXPECT_EQ(count(*reader, "MATCH (b:Big) RETURN count(*)"), numRows);
    run(*conn, "DROP TABLE BigRel");
    run(*conn, "DROP TABLE Big");
    run(*conn, "CHECKPOINT");
    // A second checkpoint under the same reader writes the free list again.
    run(*conn, "CREATE (:Keep {id: 2})");
    run(*conn, "CHECKPOINT");
    // The reader still reads the dropped tables, so their pages were not handed out.
    EXPECT_EQ(count(*reader, "MATCH (b:Big) RETURN count(*)"), numRows);
    EXPECT_EQ(count(*reader, "MATCH (b:Big) WHERE b.g = 5 RETURN count(*)"),
        (numRows - 5) / 97 + 1);
    EXPECT_EQ(count(*reader, "MATCH (:Big)-[r:BigRel]->(:Big) RETURN count(*)"), numRows - 1);
    EXPECT_EQ(count(*reader, "MATCH (b:Big {id: 777}) RETURN size(b.s)"), 36);

    // A crash: no closing checkpoint, so the last durable state is the one written above.
    reader.reset();
    conn.reset();
    database.reset();
    SystemConfig config;
    config.bufferPoolSize = 32 * 1024 * 1024;
    config.maxNumThreads = 2;
    database = std::make_unique<Database>(databasePath, config);
    conn = std::make_unique<Connection>(database.get());
    EXPECT_EQ(count(*conn, "MATCH (k:Keep) RETURN count(*)"), 2);
    run(*conn, "CALL auto_checkpoint=false");
    fillBig();
    run(*conn, "CHECKPOINT");
    EXPECT_EQ(count(*conn, "MATCH (b:Big) RETURN count(*)"), numRows);
    EXPECT_EQ(count(*conn, "MATCH (:Big)-[r:BigRel]->(:Big) RETURN count(*)"), numRows - 1);
    // The same tables fit where the dropped ones were. A leak doubles the file.
    EXPECT_LE(fileSize(), sizeWithBig + sizeWithBig / 4)
        << "with the tables " << sizeWithBig << ", after crash and re-create " << fileSize();
}

// A CHECKPOINT that rewrites a relationship table while a reader from before the rewrite is open
// keeps the old CSR groups for that reader and frees their pages only when the reader is gone.
// The image it writes no longer refers to those pages, so its free list has to own them, or a
// crash while the reader is open leaves them referenced by nothing: every later rewrite then
// needed a new copy of the table, for good (RiaGraphDev#337).
TEST_P(DropTableReclaimTest, CrashAfterRelRewriteUnderOpenReaderDoesNotLeakOldPages) {
    if (GetParam()) {
        GTEST_SKIP();
    }
    constexpr auto numNodes = 2000;
    constexpr auto numRels = 20000;
    const auto rewrite = [&](int round) {
        run(*conn, "MATCH ()-[e:E]->() DELETE e");
        run(*conn, std::format("UNWIND range(1, {}) AS i MATCH (a:N {{id: i % {}}}), (b:N {{id: (i "
                               "* 7) % {}}}) CREATE (a)-[:E {{w: i + {}, s: 'payload-' + cast(i, "
                               "'STRING') + '-xxxxxxxxxxxxxxxxxxxxxxxx'}}]->(b)",
                       numRels, numNodes, numNodes, round));
        run(*conn, "CHECKPOINT");
    };
    const auto weightSum = [&](Connection& connection) {
        return count(connection, "MATCH ()-[e:E]->() RETURN cast(sum(e.w), 'INT64')");
    };
    // Sum of i + round over 1..numRels.
    const auto expectedSum = [&](int round) {
        return int64_t{numRels} * (numRels + 1) / 2 + int64_t{numRels} * round;
    };
    const auto fileSize = [&]() { return std::filesystem::file_size(databasePath); };
    run(*conn, "CALL auto_checkpoint=false");
    run(*conn, "CALL force_checkpoint_on_close=false");
    run(*conn, "CREATE NODE TABLE N(id INT64, PRIMARY KEY(id))");
    run(*conn, "CREATE REL TABLE E(FROM N TO N, w INT64, s STRING)");
    run(*conn, std::format("UNWIND range(0, {}) AS i CREATE (:N {{id: i}})", numNodes - 1));
    rewrite(0);
    const auto sizeWithOneCopy = fileSize();
    // Without a reader every rewrite reuses the pages the one before it freed.
    rewrite(1);
    rewrite(2);
    const auto steadySize = fileSize();
    const auto copySize = steadySize - sizeWithOneCopy;

    auto reader = std::make_unique<Connection>(database.get());
    run(*reader, "BEGIN TRANSACTION READ ONLY");
    EXPECT_EQ(weightSum(*reader), expectedSum(2));
    rewrite(3);
    // A second pinned checkpoint writes the free list again.
    run(*conn, "CREATE (:N {id: 100000})");
    run(*conn, "CHECKPOINT");
    // The reader still reads the old groups, so their pages were not handed out.
    EXPECT_EQ(weightSum(*reader), expectedSum(2));
    EXPECT_EQ(count(*reader, "MATCH ()-[e:E]->() RETURN count(*)"), numRels);
    EXPECT_EQ(weightSum(*conn), expectedSum(3));

    // A crash: no closing checkpoint, so the last durable state is the one written above.
    reader.reset();
    conn.reset();
    database.reset();
    SystemConfig config;
    config.bufferPoolSize = 32 * 1024 * 1024;
    config.maxNumThreads = 2;
    database = std::make_unique<Database>(databasePath, config);
    conn = std::make_unique<Connection>(database.get());
    run(*conn, "CALL auto_checkpoint=false");
    EXPECT_EQ(weightSum(*conn), expectedSum(3));
    rewrite(4);
    rewrite(5);
    EXPECT_EQ(weightSum(*conn), expectedSum(5));
    EXPECT_EQ(count(*conn, "MATCH ()-[e:E]->() RETURN count(*)"), numRels);
    // The old groups' pages are free again, so the rewrites fit where the copies were. A leak
    // keeps one more copy of the table in the file.
    EXPECT_LE(fileSize(), steadySize + copySize / 2)
        << "one copy " << sizeWithOneCopy << ", steady " << steadySize << ", after crash "
        << fileSize();
}

INSTANTIATE_TEST_SUITE_P(DropTableReclaim, DropTableReclaimTest, ::testing::Values(false, true),
    [](const ::testing::TestParamInfo<bool>& info) {
        return info.param ? std::string("InMemory") : std::string("OnDisk");
    });

} // namespace testing
} // namespace riag
