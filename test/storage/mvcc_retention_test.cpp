#include <algorithm>
#include <tuple>

#include "catalog/catalog.h"
#include "catalog/catalog_entry/node_table_catalog_entry.h"
#include "common/serializer/buffer_reader.h"
#include "common/serializer/buffer_writer.h"
#include "common/serializer/deserializer.h"
#include "common/serializer/serializer.h"
#include "graph_test/private_graph_test.h"
#include "main/connection.h"
#include "storage/buffer_manager/memory_manager.h"
#include "storage/table/column_chunk_data.h"
#include "storage/table/node_table.h"
#include "storage/table/update_info.h"
#include "storage/table/version_info.h"
#include "transaction/transaction.h"
#include "transaction/transaction_manager.h"
#include <format>

using namespace riag::common;
using namespace riag::storage;
using namespace riag::transaction;

namespace riag {
namespace testing {

class MVCCRetentionTest : public EmptyDBTest {
protected:
    void SetUp() override {
        EmptyDBTest::SetUp();
        createDBAndConn();
    }

    void TearDown() override { EmptyDBTest::TearDown(); }

    TransactionManager* getTM() { return database->getTransactionManager(); }

    static void setIntValue(ValueVector& values, int64_t value) {
        values.setValue<int64_t>(0, value);
    }
};

TEST_F(MVCCRetentionTest, EmptyHorizonIsNone) {
    EXPECT_EQ(getTM()->snapshotHorizon(), INVALID_TRANSACTION);
}

TEST_F(MVCCRetentionTest, ReadTransactionPinsAndReleasesHorizon) {
    ASSERT_TRUE(conn->query("BEGIN TRANSACTION READ ONLY;")->isSuccess());
    const auto pinned = getTM()->snapshotHorizon();
    EXPECT_NE(pinned, INVALID_TRANSACTION);
    ASSERT_TRUE(conn->query("COMMIT;")->isSuccess());
    EXPECT_EQ(getTM()->snapshotHorizon(), INVALID_TRANSACTION);
}

TEST_F(MVCCRetentionTest, RollbackReleasesHorizon) {
    ASSERT_TRUE(conn->query("BEGIN TRANSACTION;")->isSuccess());
    EXPECT_NE(getTM()->snapshotHorizon(), INVALID_TRANSACTION);
    ASSERT_TRUE(conn->query("ROLLBACK;")->isSuccess());
    EXPECT_EQ(getTM()->snapshotHorizon(), INVALID_TRANSACTION);
}

TEST_F(MVCCRetentionTest, HorizonIsMinimumOverOpenTransactions) {
    auto readerB = std::make_unique<main::Connection>(database.get());
    ASSERT_TRUE(conn->query("BEGIN TRANSACTION READ ONLY;")->isSuccess());
    const auto first = getTM()->snapshotHorizon();
    // A write between the two begins separates their start timestamps.
    ASSERT_TRUE(readerB->query("CREATE NODE TABLE H(id INT64 PRIMARY KEY);")->isSuccess());
    ASSERT_TRUE(readerB->query("BEGIN TRANSACTION READ ONLY;")->isSuccess());
    const auto second = getTM()->snapshotHorizon();
    // The first reader opened earlier, so the horizon stays pinned at its start timestamp.
    EXPECT_EQ(second, first);
    EXPECT_NE(second, INVALID_TRANSACTION);
    ASSERT_TRUE(conn->query("COMMIT;")->isSuccess());
    const auto afterFirstClose = getTM()->snapshotHorizon();
    EXPECT_NE(afterFirstClose, INVALID_TRANSACTION);
    EXPECT_GE(afterFirstClose, first);
    ASSERT_TRUE(readerB->query("COMMIT;")->isSuccess());
    EXPECT_EQ(getTM()->snapshotHorizon(), INVALID_TRANSACTION);
    readerB.reset();
}

TEST_F(MVCCRetentionTest, OpenStartTSsTracksOpenTransactions) {
    EXPECT_TRUE(getTM()->snapshotOpenStartTSs().empty());
    ASSERT_TRUE(conn->query("BEGIN TRANSACTION READ ONLY;")->isSuccess());
    const auto open = getTM()->snapshotOpenStartTSs();
    ASSERT_EQ(open.size(), 1u);
    EXPECT_EQ(open[0], getTM()->snapshotHorizon());
    ASSERT_TRUE(conn->query("COMMIT;")->isSuccess());
    EXPECT_TRUE(getTM()->snapshotOpenStartTSs().empty());
}

TEST_F(MVCCRetentionTest, AutoTransactionDoesNotPinHorizon) {
    ASSERT_TRUE(conn->query("CREATE NODE TABLE H(id INT64 PRIMARY KEY);")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE (:H {id: 1});")->isSuccess());
    // Auto-commit queries register only for their own duration.
    EXPECT_EQ(getTM()->snapshotHorizon(), INVALID_TRANSACTION);
}

TEST(VersionRetentionTest, InsertCommitTimestampsRoundTrip) {
    VersionInfo info;
    constexpr auto writerID = Transaction::START_TRANSACTION_ID;
    info.append(writerID, 0, 3);
    info.commitInsert(0, 3, 10);
    EXPECT_EQ(info.getInsertCommitTS(0), 10u);
    EXPECT_EQ(info.getInsertCommitTS(2), 10u);
    EXPECT_EQ(info.getInsertCommitTS(2 * DEFAULT_VECTOR_CAPACITY), INVALID_TRANSACTION);
    EXPECT_FALSE(info.hasRetainedEntries(11));
    EXPECT_TRUE(info.hasRetainedEntries(10));
}

TEST(VersionRetentionTest, FreshStampsFilterAtHorizon) {
    VersionInfo info;
    info.stampInsertCommitTS(5, 12);
    EXPECT_EQ(info.getInsertCommitTS(5), 12u);
    // Fresh vectors default unstamped rows to baked-visible rather than absent.
    EXPECT_EQ(info.getInsertCommitTS(6), 0u);
    // Unstamped rows in a fresh vector stay baked-visible.
    const Transaction oldReader{TransactionType::READ_ONLY, 7, 11};
    EXPECT_TRUE(info.isInserted(&oldReader, 6));
    EXPECT_FALSE(info.isInserted(&oldReader, 5));
    const Transaction newReader{TransactionType::READ_ONLY, 8, 12};
    EXPECT_TRUE(info.isInserted(&newReader, 5));
    EXPECT_TRUE(info.hasRetainedEntries(12));
    EXPECT_FALSE(info.hasRetainedEntries(13));
}

TEST(VersionRetentionTest, DeleteStampsFilterAtHorizon) {
    VersionInfo info;
    info.delete_(Transaction::DUMMY_TRANSACTION_ID, 7);
    info.stampDeleteCommitTS(7, 20);
    EXPECT_EQ(info.getDeleteCommitTS(7), 20u);
    EXPECT_EQ(info.getDeleteCommitTS(8), INVALID_TRANSACTION);
    const Transaction oldReader{TransactionType::READ_ONLY, 9, 15};
    EXPECT_FALSE(info.isDeleted(&oldReader, 7));
    const Transaction newReader{TransactionType::READ_ONLY, 10, 25};
    EXPECT_TRUE(info.isDeleted(&newReader, 7));
    EXPECT_TRUE(info.hasRetainedEntries(20));
    EXPECT_FALSE(info.hasRetainedEntries(21));
}

TEST(VersionRetentionTest, DeletedRowsAcrossVectorBoundaries) {
    VersionInfo info;
    constexpr auto writerID = Transaction::START_TRANSACTION_ID;
    constexpr row_idx_t numRows = 2 * DEFAULT_VECTOR_CAPACITY + 10;
    info.append(writerID, 0, numRows);
    info.commitInsert(0, numRows, 5);
    const std::vector<row_idx_t> committed{DEFAULT_VECTOR_CAPACITY - 1, DEFAULT_VECTOR_CAPACITY,
        numRows - 1};
    for (const auto row : committed) {
        info.delete_(writerID + 1, row);
        info.commitDelete(row, 1, 6);
    }
    info.delete_(writerID + 2, 3); // Not committed: hidden from every other transaction.
    const Transaction reader{TransactionType::READ_ONLY, 7, 10};
    std::vector<row_idx_t> rows;
    info.getDeletedRows(&reader, 0, numRows, rows);
    EXPECT_EQ(rows, committed);
    EXPECT_EQ(info.getNumDeletions(&reader, 0, numRows), committed.size());
    rows.clear();
    info.getDeletedRows(&reader, DEFAULT_VECTOR_CAPACITY, DEFAULT_VECTOR_CAPACITY + 9, rows);
    EXPECT_EQ(rows, std::vector<row_idx_t>{DEFAULT_VECTOR_CAPACITY});
    rows.clear();
    const Transaction olderReader{TransactionType::READ_ONLY, 8, 5};
    info.getDeletedRows(&olderReader, 0, numRows, rows);
    EXPECT_TRUE(rows.empty());
}

TEST(VersionRetentionTest, InsertedRowsIgnoreDeletions) {
    VersionInfo info;
    constexpr auto writerID = Transaction::START_TRANSACTION_ID;
    constexpr row_idx_t numCommitted = DEFAULT_VECTOR_CAPACITY + 5;
    info.append(writerID, 0, numCommitted);
    info.commitInsert(0, numCommitted, 5);
    info.append(writerID + 1, numCommitted, 3); // Not committed.
    info.delete_(writerID + 2, 1);
    info.commitDelete(1, 1, 6);
    const Transaction reader{TransactionType::READ_ONLY, 7, 10};
    EXPECT_EQ(info.getNumInsertedRows(&reader, 0, numCommitted + 3), numCommitted);
    EXPECT_EQ(info.getNumVisibleRows(&reader, 0, numCommitted + 3), numCommitted - 1);
    const Transaction olderReader{TransactionType::READ_ONLY, 8, 4};
    EXPECT_EQ(info.getNumInsertedRows(&olderReader, 0, numCommitted + 3), 0u);
}

TEST(VersionRetentionTest, HasDeletionsSeesOnlyVisibleDeletes) {
    VersionInfo info;
    constexpr auto writerID = Transaction::START_TRANSACTION_ID;
    constexpr row_idx_t numRows = DEFAULT_VECTOR_CAPACITY + 5;
    info.append(writerID, 0, numRows);
    info.commitInsert(0, numRows, 5);
    const Transaction reader{TransactionType::READ_ONLY, 7, 10};
    EXPECT_FALSE(info.hasDeletions(&reader));
    info.delete_(writerID + 1, DEFAULT_VECTOR_CAPACITY + 1);
    EXPECT_FALSE(info.hasDeletions(&reader));
    const Transaction deleter{TransactionType::WRITE, writerID + 1, 10};
    EXPECT_TRUE(info.hasDeletions(&deleter));
    info.commitDelete(DEFAULT_VECTOR_CAPACITY + 1, 1, 12);
    EXPECT_FALSE(info.hasDeletions(&reader));
    const Transaction laterReader{TransactionType::READ_ONLY, 8, 12};
    EXPECT_TRUE(info.hasDeletions(&laterReader));
}

TEST(VersionRetentionTest, BakedEntriesDoNotCountAsRetained) {
    VersionInfo info;
    constexpr auto writerID = Transaction::START_TRANSACTION_ID;
    info.append(writerID, 0, 2);
    info.commitInsert(0, 2, 5);
    info.delete_(Transaction::DUMMY_TRANSACTION_ID, 0);
    info.commitDelete(0, 1, 6);
    // Everything committed below the horizon: retained set is empty.
    EXPECT_FALSE(info.hasRetainedEntries(10));
    // Uncommitted entries always count: no type test needed on the retain path.
    VersionInfo pending;
    pending.append(writerID + 42, 0, 1);
    EXPECT_TRUE(pending.hasRetainedEntries(10));
}

TEST(VersionRetentionTest, RetainedInsertsCollapseOnTheWire) {
    VersionInfo info;
    info.stampInsertCommitTS(5, 12);
    info.delete_(Transaction::DUMMY_TRANSACTION_ID, 9);
    info.stampDeleteCommitTS(9, 14);
    const auto writer = std::make_shared<BufferWriter>();
    Serializer ser{writer};
    info.serialize(ser);
    Deserializer deser{std::make_unique<BufferReader>(writer->getBlobData(), writer->getSize())};
    auto restored = VersionInfo::deserialize(deser);
    // Recovery collapses retained inserts to baked-visible: no pre-restart reader survives
    // and post-restart timestamps start fresh, so this resolves identically.
    const Transaction oldReader{TransactionType::READ_ONLY, 7, 11};
    EXPECT_TRUE(restored->isInserted(&oldReader, 5));
    // Retained deletes collapse to always-deleted on the wire: post-restart timestamps
    // start fresh (a reopened database never assigns the stored stamp), so the delete
    // must already hold for the oldest possible reader.
    EXPECT_TRUE(restored->isDeleted(&oldReader, 9));
    const Transaction newReader{TransactionType::READ_ONLY, 8, 14};
    EXPECT_TRUE(restored->isDeleted(&newReader, 9));
    // Post-restart readers observe both the collapsed insert and the collapsed delete.
    const Transaction restartedReader{TransactionType::READ_ONLY, 50, 1};
    EXPECT_TRUE(restored->isInserted(&restartedReader, 5));
    EXPECT_TRUE(restored->isDeleted(&restartedReader, 9));
}

TEST_F(MVCCRetentionTest, RetainedDeleteSurvivesReopen) {
    if (inMemMode) {
        GTEST_SKIP();
    }
    ASSERT_TRUE(conn->query("CALL auto_checkpoint=false;")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE NODE TABLE P(id INT64 PRIMARY KEY, v INT64);")->isSuccess());
    ASSERT_TRUE(conn->query("UNWIND range(1, 5) AS i CREATE (:P {id: i, v: 0});")->isSuccess());
    ASSERT_TRUE(conn->query("CHECKPOINT;")->isSuccess());
    auto reader = std::make_unique<main::Connection>(database.get());
    ASSERT_TRUE(reader->query("BEGIN TRANSACTION READ ONLY;")->isSuccess());
    ASSERT_TRUE(conn->query("MATCH (p:P {id: 3}) DETACH DELETE p;")->isSuccess());
    ASSERT_TRUE(conn->query("CHECKPOINT;")->isSuccess());
    ASSERT_TRUE(reader->query("COMMIT;")->isSuccess());
    reader.reset();
    // Reopen: the committed delete must stay deleted; the row must not come back.
    createDBAndConn();
    auto res = conn->query("MATCH (p:P) RETURN p.id ORDER BY p.id;");
    ASSERT_TRUE(res->isSuccess()) << res->getErrorMessage();
    std::vector<int64_t> ids;
    while (res->hasNext()) {
        ids.push_back(res->getNext()->getValue(0)->getValue<int64_t>());
    }
    EXPECT_EQ(ids, std::vector<int64_t>({1, 2, 4, 5}));
}

TEST_F(MVCCRetentionTest, RetainedDeleteSurvivesCrash) {
    if (inMemMode) {
        GTEST_SKIP();
    }
    ASSERT_TRUE(conn->query("CALL auto_checkpoint=false;")->isSuccess());
    ASSERT_TRUE(conn->query("CALL force_checkpoint_on_close=false;")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE NODE TABLE P(id INT64 PRIMARY KEY, v INT64);")->isSuccess());
    ASSERT_TRUE(conn->query("UNWIND range(1, 5) AS i CREATE (:P {id: i, v: 0});")->isSuccess());
    ASSERT_TRUE(conn->query("CHECKPOINT;")->isSuccess());
    auto reader = std::make_unique<main::Connection>(database.get());
    ASSERT_TRUE(reader->query("BEGIN TRANSACTION READ ONLY;")->isSuccess());
    ASSERT_TRUE(conn->query("MATCH (p:P {id: 3}) DETACH DELETE p;")->isSuccess());
    ASSERT_TRUE(conn->query("CHECKPOINT;")->isSuccess());
    ASSERT_TRUE(reader->query("COMMIT;")->isSuccess());
    reader.reset();
    // Simulate a crash: drop the connections without a closing checkpoint.
    conn.reset();
    database.reset();
    createDBAndConn();
    auto res = conn->query("MATCH (p:P) RETURN p.id ORDER BY p.id;");
    ASSERT_TRUE(res->isSuccess()) << res->getErrorMessage();
    std::vector<int64_t> ids;
    while (res->hasNext()) {
        ids.push_back(res->getNext()->getValue(0)->getValue<int64_t>());
    }
    EXPECT_EQ(ids, std::vector<int64_t>({1, 2, 4, 5}));
}

TEST_F(MVCCRetentionTest, CommittedUpdatesSurvivePinnedCheckpoint) {
    if (inMemMode) {
        GTEST_SKIP();
    }
    ASSERT_TRUE(conn->query("CALL auto_checkpoint=false;")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE NODE TABLE P(id INT64 PRIMARY KEY, v INT64);")->isSuccess());
    ASSERT_TRUE(conn->query("UNWIND range(1, 5) AS i CREATE (:P {id: i, v: 0});")->isSuccess());
    // No checkpoint before the updates: the groups are still in memory.
    ASSERT_TRUE(conn->query("MATCH (p:P {id: 1}) SET p.v = 10;")->isSuccess());
    ASSERT_TRUE(conn->query("MATCH (p:P {id: 2}) SET p.v = 20;")->isSuccess());
    auto reader = std::make_unique<main::Connection>(database.get());
    ASSERT_TRUE(reader->query("BEGIN TRANSACTION READ ONLY;")->isSuccess());
    ASSERT_TRUE(conn->query("MATCH (p:P {id: 1}) SET p.v = 30;")->isSuccess());
    ASSERT_TRUE(conn->query("CHECKPOINT;")->isSuccess());
    // The parked reader still observes the pre-begin values.
    auto parked = reader->query("MATCH (p:P {id: 2}) RETURN p.v;");
    ASSERT_TRUE(parked->isSuccess()) << parked->getErrorMessage();
    ASSERT_TRUE(parked->hasNext());
    EXPECT_EQ(parked->getNext()->getValue(0)->getValue<int64_t>(), 20);
    parked = reader->query("MATCH (p:P {id: 1}) RETURN p.v;");
    ASSERT_TRUE(parked->isSuccess()) << parked->getErrorMessage();
    ASSERT_TRUE(parked->hasNext());
    EXPECT_EQ(parked->getNext()->getValue(0)->getValue<int64_t>(), 10);
    ASSERT_TRUE(reader->query("COMMIT;")->isSuccess());
    reader.reset();
    // The committed updates are durable, not just visible to the parked reader.
    auto fresh = conn->query("MATCH (p:P {id: 2}) RETURN p.v;");
    ASSERT_TRUE(fresh->isSuccess()) << fresh->getErrorMessage();
    ASSERT_TRUE(fresh->hasNext());
    EXPECT_EQ(fresh->getNext()->getValue(0)->getValue<int64_t>(), 20);
    fresh = conn->query("MATCH (p:P {id: 1}) RETURN p.v;");
    ASSERT_TRUE(fresh->isSuccess()) << fresh->getErrorMessage();
    ASSERT_TRUE(fresh->hasNext());
    EXPECT_EQ(fresh->getNext()->getValue(0)->getValue<int64_t>(), 30);
    // And they survive a reopen.
    createDBAndConn();
    auto reopened = conn->query("MATCH (p:P) RETURN p.id, p.v ORDER BY p.id;");
    ASSERT_TRUE(reopened->isSuccess()) << reopened->getErrorMessage();
    std::vector<std::pair<int64_t, int64_t>> rows;
    while (reopened->hasNext()) {
        auto row = reopened->getNext();
        rows.emplace_back(row->getValue(0)->getValue<int64_t>(),
            row->getValue(1)->getValue<int64_t>());
    }
    const std::vector<std::pair<int64_t, int64_t>> expectedRows = {{1, 30}, {2, 20}, {3, 0}, {4, 0},
        {5, 0}};
    EXPECT_EQ(rows, expectedRows);
}

TEST_F(MVCCRetentionTest, UpdatedLongStringSurvivesPinnedCheckpoint) {
    if (inMemMode) {
        GTEST_SKIP();
    }
    const auto strings = [](main::Connection& connection) {
        auto result = connection.query("MATCH (p:P) RETURN p.s ORDER BY p.id;");
        EXPECT_TRUE(result->isSuccess()) << result->getErrorMessage();
        std::vector<std::string> values;
        while (result->hasNext()) {
            values.push_back(result->getNext()->getValue(0)->getValue<std::string>());
        }
        return values;
    };
    ASSERT_TRUE(conn->query("CALL auto_checkpoint=false;")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE NODE TABLE P(id INT64 PRIMARY KEY, s STRING);")->isSuccess());
    // A string over 12 bytes is not inlined, so reading it back allocates overflow memory.
    ASSERT_TRUE(
        conn->query("CREATE (:P {id: 1, s: 'a string longer than twelve bytes'});")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE (:P {id: 2, s: 'short'});")->isSuccess());
    ASSERT_TRUE(conn->query("CHECKPOINT;")->isSuccess());
    auto reader = std::make_unique<main::Connection>(database.get());
    ASSERT_TRUE(reader->query("BEGIN TRANSACTION READ ONLY;")->isSuccess());
    ASSERT_TRUE(conn->query("MATCH (p:P) SET p.s = 'new';")->isSuccess());
    {
        auto checkpoint = conn->query("CHECKPOINT;");
        ASSERT_TRUE(checkpoint->isSuccess()) << checkpoint->getErrorMessage();
    }
    EXPECT_EQ(strings(*reader),
        std::vector<std::string>({"a string longer than twelve bytes", "short"}));
    ASSERT_TRUE(reader->query("COMMIT;")->isSuccess());
    reader.reset();
    EXPECT_EQ(strings(*conn), std::vector<std::string>({"new", "new"}));
    createDBAndConn();
    EXPECT_EQ(strings(*conn), std::vector<std::string>({"new", "new"}));
}

TEST_F(MVCCRetentionTest, NoWriteCheckpointReclaimsRetention) {
    if (inMemMode) {
        GTEST_SKIP();
    }
    ASSERT_TRUE(conn->query("CALL auto_checkpoint=false;")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE NODE TABLE P(id INT64 PRIMARY KEY, v INT64);")->isSuccess());
    ASSERT_TRUE(conn->query("UNWIND range(1, 5) AS i CREATE (:P {id: i, v: 0});")->isSuccess());
    ASSERT_TRUE(conn->query("CHECKPOINT;")->isSuccess());
    auto tableHasRetainedHorizon = [&]() {
        auto* entry = database->getCatalog()
                          ->getTableCatalogEntry(&transaction::DUMMY_CHECKPOINT_TRANSACTION, "P")
                          ->ptrCast<catalog::NodeTableCatalogEntry>();
        return database->getStorageManager()
            ->getTable(entry->getTableID())
            ->cast<storage::NodeTable>()
            .hasRetainedHorizon();
    };
    EXPECT_FALSE(tableHasRetainedHorizon());
    auto reader = std::make_unique<main::Connection>(database.get());
    ASSERT_TRUE(reader->query("BEGIN TRANSACTION READ ONLY;")->isSuccess());
    ASSERT_TRUE(conn->query("MATCH (p:P {id: 2}) SET p.v = 20;")->isSuccess());
    ASSERT_TRUE(conn->query("CHECKPOINT;")->isSuccess());
    EXPECT_TRUE(tableHasRetainedHorizon());
    ASSERT_TRUE(reader->query("COMMIT;")->isSuccess());
    reader.reset();
    // No further writes: the next checkpoint must still reclaim the retained state.
    ASSERT_TRUE(conn->query("CHECKPOINT;")->isSuccess());
    EXPECT_FALSE(tableHasRetainedHorizon());
    auto res = conn->query("MATCH (p:P) RETURN p.id, p.v ORDER BY p.id;");
    ASSERT_TRUE(res->isSuccess()) << res->getErrorMessage();
    std::vector<std::pair<int64_t, int64_t>> rows;
    while (res->hasNext()) {
        auto row = res->getNext();
        rows.emplace_back(row->getValue(0)->getValue<int64_t>(),
            row->getValue(1)->getValue<int64_t>());
    }
    const std::vector<std::pair<int64_t, int64_t>> expectedRows = {{1, 0}, {2, 20}, {3, 0}, {4, 0},
        {5, 0}};
    EXPECT_EQ(rows, expectedRows);
}

TEST_F(MVCCRetentionTest, UpdateRetentionPlanClassifiesChains) {
    auto* mm = getMemoryManager(*database);
    UpdateInfo updateInfo;
    ValueVector values{LogicalType::INT64()};
    values.setState(std::make_shared<DataChunkState>(DEFAULT_VECTOR_CAPACITY));
    setIntValue(values, 100);
    Transaction firstWrite{*conn->getClientContext(), TransactionType::WRITE,
        Transaction::START_TRANSACTION_ID, 0};
    auto& firstNode = updateInfo.update(*mm, &firstWrite, 0, 3, values);
    updateInfo.commit(0, &firstNode, 5);
    setIntValue(values, 200);
    Transaction secondWrite{*conn->getClientContext(), TransactionType::WRITE,
        Transaction::START_TRANSACTION_ID + 1, 6};
    auto& secondNode = updateInfo.update(*mm, &secondWrite, 0, 3, values);
    updateInfo.commit(0, &secondNode, 12);

    const auto horizonPlan = updateInfo.planRetention(10);
    ASSERT_EQ(horizonPlan.size(), 1u);
    EXPECT_EQ(horizonPlan[0].kept.size(), 1u);
    EXPECT_EQ(horizonPlan[0].kept[0]->version, 12u);
    ASSERT_EQ(horizonPlan[0].below.size(), 1u);
    EXPECT_EQ(horizonPlan[0].below[0]->version, 5u);
    EXPECT_TRUE(horizonPlan[0].keptRows.test(3));
    EXPECT_TRUE(horizonPlan[0].belowRows.test(3));
    EXPECT_TRUE(UpdateInfo::plansHaveKeptNodes(horizonPlan));

    const auto pastPlan = updateInfo.planRetention(20);
    ASSERT_EQ(pastPlan.size(), 1u);
    EXPECT_TRUE(pastPlan[0].kept.empty());
    EXPECT_FALSE(UpdateInfo::plansHaveKeptNodes(pastPlan));
}

TEST_F(MVCCRetentionTest, DropKeepsNewestBelowHorizonNode) {
    auto* mm = getMemoryManager(*database);
    UpdateInfo updateInfo;
    ValueVector values{LogicalType::INT64()};
    values.setState(std::make_shared<DataChunkState>(DEFAULT_VECTOR_CAPACITY));
    setIntValue(values, 100);
    Transaction firstWrite{*conn->getClientContext(), TransactionType::WRITE,
        Transaction::START_TRANSACTION_ID, 0};
    auto& firstNode = updateInfo.update(*mm, &firstWrite, 0, 3, values);
    updateInfo.commit(0, &firstNode, 5);
    setIntValue(values, 200);
    Transaction secondWrite{*conn->getClientContext(), TransactionType::WRITE,
        Transaction::START_TRANSACTION_ID + 1, 6};
    auto& secondNode = updateInfo.update(*mm, &secondWrite, 0, 3, values);
    updateInfo.commit(0, &secondNode, 12);

    updateInfo.dropUnretainedNodes(updateInfo.planRetention(10), true);
    // A reader between the horizon and the newest commit still observes the older value.
    const Transaction midReader{TransactionType::READ_ONLY, 50, 7};
    std::vector<transaction_t> observed;
    updateInfo.iterateVectorInfo(&midReader, 0,
        [&](const VectorUpdateInfo& node) { observed.push_back(node.version); });
    ASSERT_EQ(observed.size(), 1u);
    EXPECT_EQ(observed[0], 5u);
}

TEST_F(MVCCRetentionTest, SyntheticBaseNodeSplicesBelowKeptNodes) {
    auto* mm = getMemoryManager(*database);
    UpdateInfo updateInfo;
    ValueVector values{LogicalType::INT64()};
    values.setState(std::make_shared<DataChunkState>(DEFAULT_VECTOR_CAPACITY));
    setIntValue(values, 200);
    Transaction write{*conn->getClientContext(), TransactionType::WRITE,
        Transaction::START_TRANSACTION_ID, 0};
    auto& node = updateInfo.update(*mm, &write, 0, 3, values);
    updateInfo.commit(0, &node, 12);

    updateInfo.dropUnretainedNodes(updateInfo.planRetention(10), true);
    auto& base = updateInfo.insertRetainedBaseNode(*mm, LogicalType::INT64(), 0, 10);
    EXPECT_EQ(base.version, 10u);
    // The synthetic node must not shadow the newer update it preserves the base for.
    const Transaction freshReader{TransactionType::READ_ONLY, 50, 30};
    std::vector<transaction_t> observed;
    updateInfo.iterateVectorInfo(&freshReader, 0,
        [&](const VectorUpdateInfo& info) { observed.push_back(info.version); });
    ASSERT_EQ(observed.size(), 2u);
    EXPECT_EQ(observed[0], 12u);
    EXPECT_EQ(observed[1], 10u);
}

// A row created after the last checkpoint lives in an in-memory chunked group, and its update
// chain is moved onto the persistent group's chain when a pinned checkpoint merges the two. The
// node below the horizon used to be prepended to that chain, above the newer node the same
// checkpoint had just kept for the persistent rows, so every later transaction read the older
// value and the next checkpoint wrote it to disk (RiaGraphDev#292).
TEST_F(MVCCRetentionTest, CommittedSetOfNewRowSurvivesPinnedCheckpoint) {
    if (inMemMode) {
        GTEST_SKIP();
    }
    const auto value = [](main::Connection& connection, int64_t id) -> int64_t {
        auto result = connection.query(std::format("MATCH (p:P {{id: {}}}) RETURN p.v;", id));
        EXPECT_TRUE(result->isSuccess()) << result->getErrorMessage();
        if (!result->isSuccess() || !result->hasNext()) {
            return -1;
        }
        return result->getNext()->getValue(0)->getValue<int64_t>();
    };
    const auto run = [](main::Connection& connection, const std::string& query) {
        auto result = connection.query(query);
        ASSERT_TRUE(result->isSuccess()) << query << "\n" << result->getErrorMessage();
    };
    run(*conn, "CALL auto_checkpoint=false;");
    run(*conn, "CREATE NODE TABLE P(id INT64 PRIMARY KEY, v INT64);");
    run(*conn, "UNWIND range(1, 10) AS i CREATE (:P {id: i, v: i % 10});");
    run(*conn, "CHECKPOINT;");
    run(*conn, "CREATE (:P {id: 112, v: 8});");
    run(*conn, "MATCH (p:P {id: 112}) SET p.v = 9;");
    // An empty commit moves the next start timestamp past the SET, so the SET is below the
    // reader's horizon instead of exactly on it.
    run(*conn, "BEGIN TRANSACTION;");
    run(*conn, "COMMIT;");
    auto reader = std::make_unique<main::Connection>(database.get());
    run(*reader, "BEGIN TRANSACTION READ ONLY;");
    EXPECT_EQ(value(*reader, 112), 9);
    run(*conn, "BEGIN TRANSACTION;");
    run(*conn, "MATCH (p:P {id: 4}) SET p.v = 2;");
    run(*conn, "MATCH (p:P {id: 112}) SET p.v = 4;");
    run(*conn, "COMMIT;");
    run(*conn, "CHECKPOINT;");
    // The reader keeps its snapshot, every later transaction reads the committed values.
    EXPECT_EQ(value(*reader, 112), 9);
    EXPECT_EQ(value(*reader, 4), 4);
    EXPECT_EQ(value(*conn, 112), 4);
    EXPECT_EQ(value(*conn, 4), 2);
    run(*reader, "COMMIT;");
    reader.reset();
    run(*conn, "CHECKPOINT;");
    EXPECT_EQ(value(*conn, 112), 4);
    createDBAndConn();
    EXPECT_EQ(value(*conn, 112), 4);
    EXPECT_EQ(value(*conn, 4), 2);
}

TEST_F(MVCCRetentionTest, StagedNodeLandsInVersionOrder) {
    auto* mm = getMemoryManager(*database);
    UpdateInfo updateInfo;
    ValueVector values{LogicalType::INT64()};
    values.setState(std::make_shared<DataChunkState>(DEFAULT_VECTOR_CAPACITY));
    setIntValue(values, 200);
    Transaction write{*conn->getClientContext(), TransactionType::WRITE,
        Transaction::START_TRANSACTION_ID, 0};
    auto& node = updateInfo.update(*mm, &write, 0, 3, values);
    updateInfo.commit(0, &node, 12);
    updateInfo.insertRetainedBaseNode(*mm, LogicalType::INT64(), 0, 10);

    // What the transplant of an in-memory group stages: an older value of another row (version
    // 5, below the horizon 10), then the same row's newer value into the existing node 12.
    auto older = ColumnChunkFactory::createColumnChunkData(*mm, LogicalType::INT64(), false,
        DEFAULT_VECTOR_CAPACITY, ResidencyState::IN_MEMORY);
    setIntValue(values, 9);
    older->write(&values, 0, 0);
    auto newer = ColumnChunkFactory::createColumnChunkData(*mm, LogicalType::INT64(), false,
        DEFAULT_VECTOR_CAPACITY, ResidencyState::IN_MEMORY);
    setIntValue(values, 4);
    newer->write(&values, 0, 0);
    EXPECT_TRUE(updateInfo.stageRetainedRow(*mm, LogicalType::INT64(), 0, 5, 7, *older, 0));
    EXPECT_TRUE(updateInfo.stageRetainedRow(*mm, LogicalType::INT64(), 0, 12, 7, *newer, 0));
    // A node between two existing ones, and one above all of them.
    EXPECT_TRUE(updateInfo.stageRetainedRow(*mm, LogicalType::INT64(), 0, 11, 8, *older, 0));
    EXPECT_TRUE(updateInfo.stageRetainedRow(*mm, LogicalType::INT64(), 0, 14, 8, *newer, 0));

    const Transaction freshReader{TransactionType::READ_ONLY, 50, 30};
    std::vector<transaction_t> observed;
    updateInfo.iterateVectorInfo(&freshReader, 0,
        [&](const VectorUpdateInfo& info) { observed.push_back(info.version); });
    EXPECT_EQ(observed, std::vector<transaction_t>({14, 12, 11, 10, 5}));
    ValueVector output{LogicalType::INT64()};
    output.setState(std::make_shared<DataChunkState>(DEFAULT_VECTOR_CAPACITY));
    updateInfo.lookup(&freshReader, 7, output, 0);
    EXPECT_EQ(output.getValue<int64_t>(0), 4);
    const Transaction parkedReader{TransactionType::READ_ONLY, 51, 10};
    updateInfo.lookup(&parkedReader, 7, output, 0);
    EXPECT_EQ(output.getValue<int64_t>(0), 9);
}

// Two commits below the reader's horizon update different rows of one vector, and the row of
// the older one is updated again after the reader began. Retention kept only the newest node
// below the horizon, so the reader lost the older commit's value and read the one committed
// after it began. Both the persistent chain (checkpoint first) and the transplant of an
// in-memory group (no checkpoint first) took that shortcut.
class MVCCRetentionBelowHorizonTest : public MVCCRetentionTest,
                                      public ::testing::WithParamInterface<bool> {};

TEST_P(MVCCRetentionBelowHorizonTest, ReaderKeepsEveryCommitBelowItsHorizon) {
    if (inMemMode) {
        GTEST_SKIP();
    }
    const auto run = [](main::Connection& connection, const std::string& query) {
        auto result = connection.query(query);
        ASSERT_TRUE(result->isSuccess()) << query << "\n" << result->getErrorMessage();
    };
    const auto values = [](main::Connection& connection) {
        auto result = connection.query("MATCH (p:P) RETURN p.v ORDER BY p.id;");
        EXPECT_TRUE(result->isSuccess()) << result->getErrorMessage();
        std::vector<int64_t> out;
        while (result->isSuccess() && result->hasNext()) {
            out.push_back(result->getNext()->getValue(0)->getValue<int64_t>());
        }
        return out;
    };
    run(*conn, "CALL auto_checkpoint=false;");
    run(*conn, "CREATE NODE TABLE P(id INT64 PRIMARY KEY, v INT64);");
    run(*conn, "UNWIND range(1, 4) AS i CREATE (:P {id: i, v: 0});");
    if (GetParam()) {
        run(*conn, "CHECKPOINT;");
    }
    run(*conn, "MATCH (p:P {id: 1}) SET p.v = 10;");
    run(*conn, "MATCH (p:P {id: 2}) SET p.v = 20;");
    run(*conn, "MATCH (p:P {id: 3}) SET p.v = 30;");
    // An empty commit puts all three updates below the reader's horizon.
    run(*conn, "BEGIN TRANSACTION;");
    run(*conn, "COMMIT;");
    auto reader = std::make_unique<main::Connection>(database.get());
    run(*reader, "BEGIN TRANSACTION READ ONLY;");
    run(*conn, "MATCH (p:P) WHERE p.id <= 2 SET p.v = p.v + 1;");
    run(*conn, "CHECKPOINT;");
    EXPECT_EQ(values(*reader), std::vector<int64_t>({10, 20, 30, 0}));
    EXPECT_EQ(values(*conn), std::vector<int64_t>({11, 21, 30, 0}));
    // A second pinned checkpoint plans the already retained chain again.
    run(*conn, "MATCH (p:P {id: 3}) SET p.v = 31;");
    run(*conn, "CHECKPOINT;");
    EXPECT_EQ(values(*reader), std::vector<int64_t>({10, 20, 30, 0}));
    EXPECT_EQ(values(*conn), std::vector<int64_t>({11, 21, 31, 0}));
    run(*reader, "COMMIT;");
    reader.reset();
    createDBAndConn();
    EXPECT_EQ(values(*conn), std::vector<int64_t>({11, 21, 31, 0}));
}

INSTANTIATE_TEST_SUITE_P(MVCCRetention, MVCCRetentionBelowHorizonTest, ::testing::Bool(),
    [](const ::testing::TestParamInfo<bool>& info) {
        return info.param ? std::string("PersistentGroup") : std::string("InMemoryGroup");
    });

TEST_F(MVCCRetentionTest, DropKeepsEveryBelowHorizonNodeOfAKeptVector) {
    auto* mm = getMemoryManager(*database);
    UpdateInfo updateInfo;
    ValueVector values{LogicalType::INT64()};
    values.setState(std::make_shared<DataChunkState>(DEFAULT_VECTOR_CAPACITY));
    const auto commitUpdate = [&](transaction_t offset, sel_t row, int64_t value,
                                  transaction_t commitTS) {
        setIntValue(values, value);
        Transaction write{*conn->getClientContext(), TransactionType::WRITE,
            Transaction::START_TRANSACTION_ID + offset, commitTS - 1};
        auto& node = updateInfo.update(*mm, &write, 0, row, values);
        updateInfo.commit(0, &node, commitTS);
    };
    commitUpdate(0, 3, 100, 5);  // row 3, below the horizon
    commitUpdate(1, 4, 200, 6);  // another row, below the horizon and newer
    commitUpdate(2, 3, 300, 12); // row 3 again, after the horizon

    const auto plans = updateInfo.planRetention(10);
    ASSERT_EQ(plans.size(), 1u);
    ASSERT_EQ(plans[0].below.size(), 2u);
    EXPECT_EQ(plans[0].below[0]->version, 6u);
    EXPECT_EQ(plans[0].below[1]->version, 5u);
    updateInfo.dropUnretainedNodes(plans, true);
    // The reader the horizon retains still finds row 3 as the older commit left it.
    const Transaction parkedReader{TransactionType::READ_ONLY, 50, 10};
    ValueVector output{LogicalType::INT64()};
    output.setState(std::make_shared<DataChunkState>(DEFAULT_VECTOR_CAPACITY));
    output.setValue<int64_t>(0, -1);
    updateInfo.lookup(&parkedReader, 3, output, 0);
    EXPECT_EQ(output.getValue<int64_t>(0), 100);
}

// A row created and deleted after a reader began never existed for that reader. The pinned
// checkpoint kept the delete stamp of such a row but not its insert stamp, so afterwards the
// row read as always inserted and deleted after the reader began, and the reader's scan
// returned it (RiaGraphDev#293). One transaction or two, in-memory group or persistent one.
class MVCCRetentionGhostRowTest
    : public MVCCRetentionTest,
      public ::testing::WithParamInterface<std::tuple<bool /* checkpoint first */,
          bool /* create and delete in one transaction */>> {};

TEST_P(MVCCRetentionGhostRowTest, RowCreatedAndDeletedAfterReaderStaysInvisible) {
    if (inMemMode) {
        GTEST_SKIP();
    }
    const auto [checkpointFirst, oneTransaction] = GetParam();
    const auto run = [](main::Connection& connection, const std::string& query) {
        auto result = connection.query(query);
        ASSERT_TRUE(result->isSuccess()) << query << "\n" << result->getErrorMessage();
    };
    const auto ids = [](main::Connection& connection, const std::string& query) {
        auto result = connection.query(query);
        EXPECT_TRUE(result->isSuccess()) << query << "\n" << result->getErrorMessage();
        std::vector<int64_t> out;
        while (result->isSuccess() && result->hasNext()) {
            out.push_back(result->getNext()->getValue(0)->getValue<int64_t>());
        }
        return out;
    };
    const std::string scan = "MATCH (p:P) RETURN p.id ORDER BY p.id;";
    run(*conn, "CALL auto_checkpoint=false;");
    run(*conn, "CREATE NODE TABLE P(id INT64 PRIMARY KEY, v INT64);");
    run(*conn, "UNWIND range(1, 5) AS i CREATE (:P {id: i, v: 0});");
    if (checkpointFirst) {
        run(*conn, "CHECKPOINT;");
    }
    auto reader = std::make_unique<main::Connection>(database.get());
    run(*reader, "BEGIN TRANSACTION READ ONLY;");
    if (oneTransaction) {
        run(*conn, "BEGIN TRANSACTION;");
    }
    run(*conn, "CREATE (:P {id: 105, v: 0});");
    run(*conn, "MATCH (p:P {id: 105}) DELETE p;");
    if (oneTransaction) {
        run(*conn, "COMMIT;");
    }
    // The two boundary rows: one the reader must keep, one it must never see.
    run(*conn, "MATCH (p:P {id: 3}) DELETE p;");
    run(*conn, "CREATE (:P {id: 106, v: 0});");
    const std::vector<int64_t> readerRows = {1, 2, 3, 4, 5};
    const std::vector<int64_t> committedRows = {1, 2, 4, 5, 106};
    EXPECT_EQ(ids(*reader, scan), readerRows);
    run(*conn, "CHECKPOINT;");
    EXPECT_EQ(ids(*reader, scan), readerRows);
    EXPECT_EQ(ids(*reader, "MATCH (p:P) RETURN count(*);"), std::vector<int64_t>({5}));
    // The reader's index lookup and its scan agree.
    EXPECT_TRUE(ids(*reader, "MATCH (p:P {id: 105}) RETURN p.id;").empty());
    EXPECT_EQ(ids(*reader, "MATCH (p:P {id: 3}) RETURN p.id;"), std::vector<int64_t>({3}));
    EXPECT_EQ(ids(*conn, scan), committedRows);
    // A second pinned checkpoint rebuilds the version info from the retained stamps.
    run(*conn, "CREATE (:P {id: 107, v: 0});");
    run(*conn, "MATCH (p:P {id: 107}) DELETE p;");
    run(*conn, "CHECKPOINT;");
    EXPECT_EQ(ids(*reader, scan), readerRows);
    EXPECT_EQ(ids(*conn, scan), committedRows);
    run(*reader, "COMMIT;");
    reader.reset();
    run(*conn, "CHECKPOINT;");
    EXPECT_EQ(ids(*conn, scan), committedRows);
    createDBAndConn();
    EXPECT_EQ(ids(*conn, scan), committedRows);
}

INSTANTIATE_TEST_SUITE_P(MVCCRetention, MVCCRetentionGhostRowTest,
    ::testing::Combine(::testing::Bool(), ::testing::Bool()),
    [](const ::testing::TestParamInfo<std::tuple<bool, bool>>& info) {
        return std::string(std::get<0>(info.param) ? "PersistentGroup" : "InMemoryGroup") +
               (std::get<1>(info.param) ? "OneTransaction" : "TwoTransactions");
    });

// The position of a chain in UpdateInfo is the index of the vector it updates. Dropping the empty
// shells in front of a retained chain moved that chain to an earlier vector, so its update landed
// on the row 2048 or more rows before its own (RiaGraphDev#338).
TEST_F(MVCCRetentionTest, DropKeepsEveryChainAtItsVector) {
    auto* mm = getMemoryManager(*database);
    UpdateInfo updateInfo;
    ValueVector values{LogicalType::INT64()};
    values.setState(std::make_shared<DataChunkState>(DEFAULT_VECTOR_CAPACITY));
    const auto commitUpdate = [&](transaction_t offset, idx_t vectorIdx, sel_t row, int64_t value,
                                  transaction_t commitTS) {
        setIntValue(values, value);
        Transaction write{*conn->getClientContext(), TransactionType::WRITE,
            Transaction::START_TRANSACTION_ID + offset, commitTS - 1};
        auto& node = updateInfo.update(*mm, &write, vectorIdx, row, values);
        updateInfo.commit(vectorIdx, &node, commitTS);
    };
    commitUpdate(0, 0, 5, 50, 12); // vector 0, kept
    commitUpdate(1, 2, 5, 77, 13); // vector 2, kept; vector 1 is an empty shell between them
    commitUpdate(2, 3, 5, 88, 4);  // vector 3, below the horizon: dropped
    updateInfo.dropUnretainedNodes(updateInfo.planRetention(10), true /* exclusive */);
    EXPECT_EQ(updateInfo.getNumVectors(), 3u);
    const Transaction reader{TransactionType::READ_ONLY, 50, 30};
    const auto valueAt = [&](row_idx_t row) {
        ValueVector output{LogicalType::INT64()};
        output.setState(std::make_shared<DataChunkState>(DEFAULT_VECTOR_CAPACITY));
        output.setValue<int64_t>(0, -1);
        updateInfo.lookup(&reader, row, output, 0);
        return output.getValue<int64_t>(0);
    };
    EXPECT_EQ(valueAt(5), 50);
    EXPECT_EQ(valueAt(DEFAULT_VECTOR_CAPACITY + 5), -1);
    EXPECT_EQ(valueAt(2 * DEFAULT_VECTOR_CAPACITY + 5), 77);
    EXPECT_EQ(valueAt(3 * DEFAULT_VECTOR_CAPACITY + 5), -1);
    // Once every chain is below the horizon nothing is left, not even a shell.
    updateInfo.dropUnretainedNodes(updateInfo.planRetention(20), true /* exclusive */);
    EXPECT_FALSE(updateInfo.isSet());
}

// A CHECKPOINT with a read-only transaction open wrote a committed update of a row past the
// first vector of a node group to the row 2048 * k earlier, for every later transaction and on
// disk (RiaGraphDev#338). Rows updated per transaction; each set is a separate database.
class MVCCRetentionUpdateRowTest
    : public MVCCRetentionTest,
      public ::testing::WithParamInterface<std::vector<std::vector<int64_t>>> {
protected:
    static void run(main::Connection& connection, const std::string& query) {
        auto result = connection.query(query);
        ASSERT_TRUE(result->isSuccess()) << query << "\n" << result->getErrorMessage();
    }
    static std::vector<std::string> rows(main::Connection& connection, const std::string& query) {
        auto result = connection.query(query);
        EXPECT_TRUE(result->isSuccess()) << query << "\n" << result->getErrorMessage();
        std::vector<std::string> out;
        while (result->isSuccess() && result->hasNext()) {
            auto row = result->getNext();
            std::string line;
            for (auto i = 0u; i < row->len(); i++) {
                line += (i == 0 ? "" : "|") + row->getValue(i)->toString();
            }
            out.push_back(std::move(line));
        }
        return out;
    }
};

TEST_P(MVCCRetentionUpdateRowTest, UpdateStaysOnItsRow) {
    if (inMemMode) {
        GTEST_SKIP();
    }
    // Every row that differs from its initial value: v = id % 10, s = 's' + id, n NULL iff id
    // is even. The SET changes all three columns, a nullable one from and to NULL.
    const std::string changed =
        "MATCH (t:T) WHERE t.v <> t.id % 10 OR t.s <> 's' + cast(t.id, 'STRING') OR "
        "(t.n IS NULL) <> (t.id % 2 = 0) RETURN t.id, t.v, t.s, t.n ORDER BY t.id;";
    std::vector<int64_t> ids;
    for (const auto& transaction : GetParam()) {
        ids.insert(ids.end(), transaction.begin(), transaction.end());
    }
    std::sort(ids.begin(), ids.end());
    std::vector<std::string> expected;
    for (const auto id : ids) {
        expected.push_back(std::format("{}|77|x{}-a-string-longer-than-twelve|{}", id, id,
            id % 2 == 0 ? "77" : ""));
    }
    run(*conn, "CALL auto_checkpoint=false;");
    run(*conn, "CREATE NODE TABLE T(id INT64, v INT64, s STRING, n INT64, PRIMARY KEY (id));");
    run(*conn, "UNWIND range(1, 5000) AS i CREATE (:T {id: i, v: i % 10, s: 's' + cast(i, "
               "'STRING'), n: CASE WHEN i % 2 = 0 THEN NULL ELSE i END});");
    run(*conn, "CHECKPOINT;");
    auto older = std::make_unique<main::Connection>(database.get());
    run(*older, "BEGIN TRANSACTION READ ONLY;");
    for (const auto& transaction : GetParam()) {
        run(*conn, "BEGIN TRANSACTION;");
        for (const auto id : transaction) {
            run(*conn, std::format("MATCH (t:T {{id: {}}}) SET t.v = 77, t.s = 'x' + "
                                   "cast(t.id, 'STRING') + '-a-string-longer-than-twelve', t.n = "
                                   "CASE WHEN t.n IS NULL THEN 77 ELSE NULL END;",
                           id));
        }
        run(*conn, "COMMIT;");
    }
    auto newer = std::make_unique<main::Connection>(database.get());
    run(*newer, "BEGIN TRANSACTION READ ONLY;");
    for (auto i = 0; i < 2; i++) {
        // The second CHECKPOINT plans the chains the first one retained.
        run(*conn, "CHECKPOINT;");
        EXPECT_TRUE(rows(*older, changed).empty());
        EXPECT_EQ(rows(*newer, changed), expected);
        EXPECT_EQ(rows(*conn, changed), expected);
    }
    run(*older, "COMMIT;");
    run(*newer, "COMMIT;");
    older.reset();
    newer.reset();
    EXPECT_EQ(rows(*conn, changed), expected);
    run(*conn, "CHECKPOINT;");
    EXPECT_EQ(rows(*conn, changed), expected);
    createDBAndConn();
    EXPECT_EQ(rows(*conn, changed), expected);
}

INSTANTIATE_TEST_SUITE_P(MVCCRetention, MVCCRetentionUpdateRowTest,
    ::testing::Values(
        // The first vector, as before the fix: its first row and its last.
        std::vector<std::vector<int64_t>>{{1}}, std::vector<std::vector<int64_t>>{{2048}},
        // The first row of the second vector, a row inside it, the first row of the third.
        std::vector<std::vector<int64_t>>{{2049}}, std::vector<std::vector<int64_t>>{{2994}},
        std::vector<std::vector<int64_t>>{{4097}},
        // Several vectors in one transaction, and an untouched vector between two updated ones.
        std::vector<std::vector<int64_t>>{{1, 2049, 4097, 4500}},
        std::vector<std::vector<int64_t>>{{3, 4100}},
        // Several transactions, one per vector.
        std::vector<std::vector<int64_t>>{{4097}, {2049}, {5}}),
    [](const ::testing::TestParamInfo<std::vector<std::vector<int64_t>>>& info) {
        std::string name;
        for (const auto& transaction : info.param) {
            name += name.empty() ? "" : "_then_";
            for (auto i = 0u; i < transaction.size(); i++) {
                name += (i == 0 ? "" : "and") + std::to_string(transaction[i]);
            }
        }
        return name;
    });

// The same in the second node group, whose rows start at NODE_GROUP_SIZE.
TEST_F(MVCCRetentionTest, UpdateInSecondNodeGroupStaysOnItsRow) {
    if (inMemMode) {
        GTEST_SKIP();
    }
    const auto run = [](main::Connection& connection, const std::string& query) {
        auto result = connection.query(query);
        ASSERT_TRUE(result->isSuccess()) << query << "\n" << result->getErrorMessage();
    };
    const auto ids = [](main::Connection& connection) {
        auto result = connection.query("MATCH (t:T) WHERE t.v = 77 RETURN t.id ORDER BY t.id;");
        EXPECT_TRUE(result->isSuccess()) << result->getErrorMessage();
        std::vector<int64_t> out;
        while (result->isSuccess() && result->hasNext()) {
            out.push_back(result->getNext()->getValue(0)->getValue<int64_t>());
        }
        return out;
    };
    // Ids start at 0, so an id is its node offset.
    const int64_t target = StorageConfig::NODE_GROUP_SIZE + DEFAULT_VECTOR_CAPACITY + 1;
    run(*conn, "CALL auto_checkpoint=false;");
    run(*conn, "CREATE NODE TABLE T(id INT64, v INT64, PRIMARY KEY (id));");
    run(*conn, std::format("UNWIND range(0, {}) AS i CREATE (:T {{id: i, v: i % 10}});",
                   StorageConfig::NODE_GROUP_SIZE + 3000));
    run(*conn, "CHECKPOINT;");
    auto reader = std::make_unique<main::Connection>(database.get());
    run(*reader, "BEGIN TRANSACTION READ ONLY;");
    run(*conn, std::format("MATCH (t:T {{id: {}}}) SET t.v = 77;", target));
    run(*conn, "CHECKPOINT;");
    EXPECT_TRUE(ids(*reader).empty());
    EXPECT_EQ(ids(*conn), std::vector<int64_t>{target});
    run(*reader, "COMMIT;");
    reader.reset();
    run(*conn, "CHECKPOINT;");
    createDBAndConn();
    EXPECT_EQ(ids(*conn), std::vector<int64_t>{target});
}

} // namespace testing
} // namespace riag
