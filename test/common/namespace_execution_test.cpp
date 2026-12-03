#include <algorithm>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "catalog/catalog.h"
#include "catalog/catalog_entry/index_catalog_entry.h"
#include "catalog/catalog_entry/table_catalog_entry.h"
#include "catalog/namespace_catalog.h"
#include "gtest/gtest.h"
#include "main/connection.h"
#include "main/database.h"
#include "main/query_result.h"
#include "main/query_result/arrow_query_result.h"
#include "processor/result/flat_tuple.h"
#include "transaction/transaction.h"
#include <latch>

using namespace riag::main;

namespace {
class NamespaceExecutionTest : public ::testing::Test {
protected:
    void SetUp() override {
        SystemConfig config;
        config.bufferPoolSize = 64 * 1024 * 1024;
        config.maxNumThreads = 2;
        database = std::make_unique<Database>("", config);
        connection = std::make_unique<Connection>(database.get());
        run("CREATE NAMESPACE red");
        run("CREATE NAMESPACE blue");
        run("CREATE NODE TABLE P(id INT64 PRIMARY KEY, name STRING)");
        run("CREATE REL TABLE R(FROM P TO P)");
    }
    void run(const std::string& query) {
        auto result = connection->query(query);
        ASSERT_TRUE(result->isSuccess()) << query << "\n" << result->getErrorMessage();
    }
    std::string scalar(const std::string& query) {
        auto result = connection->query(query);
        if (!result->isSuccess()) {
            ADD_FAILURE() << query << "\n" << result->getErrorMessage();
            return "<error>";
        }
        if (!result->hasNext()) {
            ADD_FAILURE() << query << " returned no row";
            return "<empty>";
        }
        return result->getNext()->getValue(0)->toString();
    }
    void fails(const std::string& query, const std::string& text = "") {
        auto result = connection->query(query);
        EXPECT_FALSE(result->isSuccess()) << query;
        if (!text.empty()) {
            EXPECT_NE(result->getErrorMessage().find(text), std::string::npos)
                << query << "\n"
                << result->getErrorMessage();
        }
    }
    void nodes() {
        run("CREATE (:P {id:0, name:'global'}), (:P {id:1, name:'red'} IN red), (:P {id:2, "
            "name:'blue'} IN blue)");
    }
    std::unique_ptr<Database> database;
    std::unique_ptr<Connection> connection;
};

TEST_F(NamespaceExecutionTest, UnrestrictedAndInlineIntersection) {
    nodes();
    EXPECT_EQ(scalar("MATCH (n:P) RETURN count(*)"), "3");
    EXPECT_EQ(scalar("MATCH (n:P IN red) RETURN n.name"), "red");
    EXPECT_EQ(scalar("MATCH (n:P IN GLOBAL) RETURN n.id"), "0");
    run("USE NAMESPACE red");
    EXPECT_EQ(scalar("MATCH (n:P) RETURN count(*)"), "1");
    EXPECT_EQ(scalar("MATCH (n:P IN blue) RETURN count(*)"), "0");
    EXPECT_EQ(scalar("MATCH (n:P IN blue) IN ALL NAMESPACES RETURN n.id"), "2");
    run("USE NAMESPACE ALL NAMESPACES");
    EXPECT_EQ(scalar("MATCH (n:P) RETURN count(*)"), "3");
}

TEST_F(NamespaceExecutionTest, IndependentRelationshipAndEndpointScopes) {
    nodes();
    run("MATCH (a:P {id:1}), (b:P {id:2}) CREATE (a)-[:R IN GLOBAL]->(b)");
    EXPECT_EQ(scalar("MATCH (a:P IN red)-[r:R IN GLOBAL]->(b:P IN blue) RETURN count(*)"), "1");
    EXPECT_EQ(scalar("MATCH (a:P)-[r:R]->(b:P) IN red, blue RETURN count(*)"), "0");
    EXPECT_EQ(scalar("MATCH (b:P IN blue)<-[r:R IN GLOBAL]-(a:P IN red) RETURN count(*)"), "1");
    EXPECT_EQ(scalar("MATCH (a:P IN red)-[r:R IN red]->(b:P IN blue) RETURN count(*)"), "0");
}

TEST_F(NamespaceExecutionTest, NamedRelationshipSurvivesCommitAndProjectsNamespace) {
    nodes();
    run("MATCH (a:P {id:1}), (b:P {id:2}) CREATE (a)-[:R IN red]->(b)");
    EXPECT_EQ(scalar("MATCH ()-[r:R IN red]->() RETURN namespace(r)"), "red");
    EXPECT_EQ(scalar("MATCH ()-[r:R IN blue]->() RETURN count(*)"), "0");
    run("MATCH ()-[r:R IN red]->() SET r IN blue");
    EXPECT_EQ(scalar("MATCH ()-[r:R IN blue]->() RETURN namespace(r)"), "blue");
}

TEST_F(NamespaceExecutionTest, NamespaceProjectionAndNull) {
    nodes();
    EXPECT_EQ(scalar("MATCH (n:P {id:1}) RETURN namespace(n)"), "red");
    auto result = connection->query("MATCH (n:P {id:0}) RETURN namespace(n)");
    ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
    ASSERT_TRUE(result->hasNext());
    EXPECT_TRUE(result->getNext()->getValue(0)->isNull());
    result = connection->query("RETURN namespace(NULL)");
    ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
    EXPECT_TRUE(result->getNext()->getValue(0)->isNull());
}

TEST_F(NamespaceExecutionTest, CreationProjectionAndSessionDefault) {
    EXPECT_EQ(scalar("CREATE (n:P {id:1} IN red) RETURN namespace(n)"), "red");
    run("USE NAMESPACE blue");
    EXPECT_EQ(scalar("CREATE (n:P {id:2}) RETURN namespace(n)"), "blue");
    run("USE NAMESPACE red, blue");
    fails("CREATE (:P {id:3})");
    run("CREATE (:P {id:3} IN GLOBAL)");
    EXPECT_EQ(scalar("MATCH (n:P IN GLOBAL) IN ALL NAMESPACES RETURN count(*)"), "1");
}

TEST_F(NamespaceExecutionTest, EarlierWritesRemainVisibleToLaterMatchInTheSameQuery) {
    EXPECT_EQ(scalar("CREATE (:P {id:1} IN red) WITH 1 AS seed MATCH (n:P IN red) RETURN count(*)"),
        "1");
    run("CREATE NODE TABLE T(id INT64 PRIMARY KEY)");
    EXPECT_EQ(scalar("CREATE (:T {id:1} IN red) WITH 1 AS seed MATCH (n:T) RETURN namespace(n)"),
        "red");
}

TEST_F(NamespaceExecutionTest, CachedPlansObserveUncommittedPromotionAndRollback) {
    run("CREATE (:P {id:0})");
    auto prepared = connection->prepare("MATCH (n:P {id:$id}) RETURN namespace(n)");
    ASSERT_TRUE(prepared->isSuccess()) << prepared->getErrorMessage();
    run("BEGIN TRANSACTION");
    run("CREATE (:P {id:1} IN red)");
    auto result =
        connection->execute(prepared.get(), std::make_pair(std::string("id"), int64_t{1}));
    ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
    EXPECT_EQ(result->getNext()->getValue(0)->toString(), "red");
    run("ROLLBACK");
    result = connection->execute(prepared.get(), std::make_pair(std::string("id"), int64_t{0}));
    ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
    EXPECT_TRUE(result->getNext()->getValue(0)->isNull());
}

TEST_F(NamespaceExecutionTest, TransactionControlRemainsAvailableAfterDroppingSelectedNamespace) {
    run("USE NAMESPACE red");
    run("BEGIN TRANSACTION");
    run("DROP NAMESPACE red");
    run("COMMIT");
    run("USE NAMESPACE ALL NAMESPACES");
    EXPECT_EQ(scalar("CALL show_namespaces() RETURN count(*)"), "2");
}

TEST_F(NamespaceExecutionTest, MovesPreserveIdentityAndRelationships) {
    nodes();
    run("MATCH (a:P {id:1}), (b:P {id:2}) CREATE (a)-[:R IN red]->(b)");
    const auto id = scalar("MATCH (n:P {id:1}) RETURN id(n)");
    EXPECT_EQ(scalar("MATCH (n:P {id:1}) SET n IN blue RETURN namespace(n)"), "blue");
    EXPECT_EQ(scalar("MATCH (n:P {id:1}) RETURN id(n)"), id);
    EXPECT_EQ(scalar("MATCH (a:P IN blue)-[r:R IN red]->(b:P IN blue) RETURN count(*)"), "1");
}

TEST_F(NamespaceExecutionTest, GlobalPrimaryKeyStaysGlobal) {
    run("CREATE (:P {id:1} IN red)");
    fails("CREATE (:P {id:1} IN blue)");
    EXPECT_EQ(scalar("MATCH (n:P) RETURN count(*)"), "1");
}

TEST_F(NamespaceExecutionTest, LocalPrimaryKeysUseSeparateDomains) {
    run("CREATE NODE TABLE L(id INT64 LOCAL PRIMARY KEY, name STRING)");
    run("CREATE (:L {id:1, name:'r'} IN red), (:L {id:1, name:'b'} IN blue), (:L {id:1, "
        "name:'g'})");
    EXPECT_EQ(scalar("MATCH (n:L {id:1} IN red) RETURN n.name"), "r");
    EXPECT_EQ(scalar("MATCH (n:L {id:1} IN blue) RETURN n.name"), "b");
    EXPECT_EQ(scalar("MATCH (n:L {id:1}) RETURN count(*)"), "3");
    EXPECT_EQ(scalar("MATCH (n:L) RETURN count(DISTINCT n.id)"), "1");
    fails("CREATE (:L {id:1} IN red)");
    fails("MATCH (n:L IN red) SET n IN blue");
    EXPECT_EQ(scalar("MATCH (n:L IN red) RETURN count(*)"), "1");
}

TEST_F(NamespaceExecutionTest, LocalMoveAndRollback) {
    run("CREATE NODE TABLE L(id INT64 LOCAL PRIMARY KEY)");
    run("CREATE (:L {id:1} IN red)");
    run("BEGIN TRANSACTION");
    run("MATCH (n:L IN red) SET n IN blue");
    EXPECT_EQ(scalar("MATCH (n:L {id:1} IN blue) RETURN count(*)"), "1");
    run("ROLLBACK");
    EXPECT_EQ(scalar("MATCH (n:L {id:1} IN red) RETURN count(*)"), "1");
    EXPECT_EQ(scalar("MATCH (n:L {id:1} IN blue) RETURN count(*)"), "0");
    run("MATCH (n:L IN red) SET n IN blue");
    EXPECT_EQ(scalar("MATCH (n:L {id:1} IN blue) RETURN count(*)"), "1");
}

TEST_F(NamespaceExecutionTest, DefinitionAndDataRollback) {
    run("BEGIN TRANSACTION");
    run("CREATE NAMESPACE temporary");
    run("CREATE (:P {id:8} IN temporary)");
    EXPECT_EQ(scalar("MATCH (n:P IN temporary) RETURN count(*)"), "1");
    run("ROLLBACK");
    EXPECT_EQ(scalar("MATCH (n:P) RETURN count(*)"), "0");
    fails("USE NAMESPACE temporary");
    run("BEGIN TRANSACTION");
    fails("USE NAMESPACE red");
}

TEST_F(NamespaceExecutionTest, NumericMetadataLookupSurvivesRepeatedRollbackAndPolicyReplacement) {
    run("CREATE (:P {id:0})");
    for (auto attempt = 0; attempt < 3; ++attempt) {
        run("BEGIN TRANSACTION");
        run("MATCH (n:P) SET n IN red");
        run("ALTER TABLE P SET NAMESPACES red");
        EXPECT_EQ(scalar("MATCH (n:P IN red) RETURN count(*)"), "1");
        run("ROLLBACK");
        EXPECT_EQ(scalar("MATCH (n:P IN GLOBAL) RETURN count(*)"), "1");
        EXPECT_EQ(scalar("MATCH (n:P IN red) RETURN count(*)"), "0");
    }
    run("MATCH (n:P) SET n IN blue");
    EXPECT_EQ(scalar("MATCH (n:P IN blue) RETURN namespace(n)"), "blue");
    run("BEGIN TRANSACTION");
    run("ALTER TABLE P SET NAMESPACES blue");
    run("ROLLBACK");
    run("CREATE (:P {id:1} IN red)");
    EXPECT_EQ(scalar("MATCH (n:P) RETURN count(*)"), "2");
}

TEST_F(NamespaceExecutionTest, TablePoliciesAreRestrictiveAndDynamicAllIsDefault) {
    run("CREATE NODE TABLE T IN red, blue (id INT64 PRIMARY KEY)");
    fails("CREATE (:T {id:0})");
    run("CREATE (:T {id:1} IN red)");
    fails("ALTER TABLE T REMOVE FROM NAMESPACE red");
    run("ALTER TABLE T ADD TO NAMESPACE GLOBAL");
    run("CREATE (:T {id:0})");
    run("MATCH (n:T IN red) DELETE n");
    run("ALTER TABLE T REMOVE FROM NAMESPACE red");
    run("CREATE NAMESPACE future");
    run("CREATE (:P {id:9} IN future)");
    fails("CREATE (:T {id:9} IN future)");
}

// ADD on an ALL policy is a no-op once its names resolve; REMOVE from ALL still fails
// (namespace.md section 4.3, RiaGraphDev#94).
TEST_F(NamespaceExecutionTest, AddingToAnAllPolicyIsANoOp) {
    run("CREATE NODE TABLE T IN ALL NAMESPACES (id INT64 GLOBAL PRIMARY KEY)");
    run("ALTER TABLE T ADD TO NAMESPACE red");
    run("ALTER TABLE T ADD TO NAMESPACE GLOBAL, blue");
    fails("ALTER TABLE T ADD TO NAMESPACE nope", "nope");
    fails("ALTER TABLE T REMOVE FROM NAMESPACE red", "SET NAMESPACES");
    run("CREATE NAMESPACE later");
    run("CREATE (:T {id:1} IN later), (:T {id:2})");
    EXPECT_EQ(scalar("MATCH (n:T) RETURN count(*)"), "2");
}

TEST_F(NamespaceExecutionTest, RestrictiveDropAndDeletionCleanup) {
    nodes();
    fails("DROP NAMESPACE red");
    run("MATCH (n:P IN red) DELETE n");
    run("DROP NAMESPACE red");
    fails("MATCH (n:P IN red) RETURN n");
    run("CREATE NAMESPACE red");
    EXPECT_EQ(scalar("MATCH (n:P IN red) RETURN count(*)"), "0");
    run("CREATE NODE TABLE T IN red (id INT64 PRIMARY KEY)");
    fails("DROP NAMESPACE red");
    run("DROP TABLE T");
    run("DROP NAMESPACE red");
}

TEST_F(NamespaceExecutionTest, DetachDeleteChecksHiddenIncidentElementsAndAliases) {
    nodes();
    run("MATCH (a:P {id:1}), (b:P {id:2}) CREATE (a)-[:R IN red]->(b)");
    fails("MATCH (n:P) IN red WITH n AS x DETACH DELETE x");
    EXPECT_EQ(scalar("MATCH (n:P) RETURN count(*)"), "3");
    EXPECT_EQ(scalar("MATCH ()-[r:R]->() RETURN count(*)"), "1");
    run("MATCH (n:P IN red) IN ALL NAMESPACES DETACH DELETE n");
    EXPECT_EQ(scalar("MATCH (n:P) RETURN count(*)"), "2");
    EXPECT_EQ(scalar("MATCH ()-[r:R]->() RETURN count(*)"), "0");
    run("DROP NAMESPACE red");
}

TEST_F(NamespaceExecutionTest, CachedPlansRefreshOnPromotionAndSessionChanges) {
    run("CREATE (:P {id:0})");
    auto prepared = connection->prepare("MATCH (n:P IN GLOBAL) RETURN count(*)");
    ASSERT_TRUE(prepared->isSuccess());
    EXPECT_EQ(connection->execute(prepared.get())->getNext()->getValue(0)->toString(), "1");
    run("CREATE (:P {id:1} IN red)");
    EXPECT_EQ(connection->execute(prepared.get())->getNext()->getValue(0)->toString(), "1");
    auto all = connection->prepare("MATCH (n:P) RETURN count(*)");
    ASSERT_TRUE(all->isSuccess());
    run("USE NAMESPACE red");
    EXPECT_EQ(connection->execute(all.get())->getNext()->getValue(0)->toString(), "1");
    run("USE NAMESPACE ALL NAMESPACES");
    EXPECT_EQ(connection->execute(all.get())->getNext()->getValue(0)->toString(), "2");
}

TEST_F(NamespaceExecutionTest, BoundWriteNamespaceIsAssertion) {
    nodes();
    fails("MATCH (a:P {id:1}), (b:P {id:2}) CREATE (a IN blue)-[:R]->(b)");
    EXPECT_EQ(scalar("MATCH ()-[r:R]->() RETURN count(*)"), "0");
    run("MATCH (a:P {id:1}), (b:P {id:2}) CREATE (a IN red)-[:R IN red]->(b IN blue)");
    EXPECT_EQ(scalar("MATCH ()-[r:R IN red]->() RETURN count(*)"), "1");
}

TEST_F(NamespaceExecutionTest, RecursiveScopesIncludeIntermediateNodes) {
    nodes();
    run("MATCH (a:P {id:1}), (b:P {id:2}), (c:P {id:0}) CREATE (a)-[:R IN red]->(b)-[:R IN "
        "red]->(c)");
    EXPECT_EQ(scalar("MATCH (a:P {id:1})-[:R*2..2 IN red]->(b:P {id:0}) RETURN count(*)"), "1");
    EXPECT_EQ(scalar("MATCH (a:P {id:1})-[:R*2..2 IN red]->(b:P) IN red, GLOBAL RETURN count(*)"),
        "0");
    EXPECT_EQ(scalar("MATCH (a:P {id:1})-[r:R*0..0 IN blue]->(b:P {id:1}) IN red RETURN count(*)"),
        "1");
}

TEST_F(NamespaceExecutionTest, MergeMatchesOnlyTargetNamespace) {
    run("CREATE NODE TABLE L(id INT64 LOCAL PRIMARY KEY)");
    run("MERGE (:L {id:1} IN red)");
    run("MERGE (:L {id:1} IN blue)");
    run("MERGE (:L {id:1} IN red)");
    EXPECT_EQ(scalar("MATCH (n:L) RETURN count(*)"), "2");
}

TEST_F(NamespaceExecutionTest, LocalKeysRollbackInsertAndMoveThenReuse) {
    run("CREATE NODE TABLE L(id INT64 LOCAL PRIMARY KEY)");
    run("CREATE (:L {id:1} IN red)");
    run("BEGIN TRANSACTION");
    run("CREATE (:L {id:2} IN blue)");
    run("MATCH (n:L IN red) SET n IN blue");
    run("ROLLBACK");
    run("CREATE (:L {id:2} IN red)");
    run("CREATE (:L {id:1} IN blue)");
    EXPECT_EQ(scalar("MATCH (n:L {id:1}) RETURN count(*)"), "2");
    EXPECT_EQ(scalar("MATCH (n:L {id:2} IN blue) RETURN count(*)"), "0");
    run("MATCH (n:L {id:1} IN red) DELETE n");
    run("CREATE (:L {id:1} IN red)");
    EXPECT_EQ(scalar("MATCH (n:L {id:1} IN red) RETURN count(*)"), "1");
}

TEST_F(NamespaceExecutionTest, MergeMovesAndPropertyUpdates) {
    run("MERGE (n:P {id:1} IN red) ON CREATE SET n.name='created', n IN blue");
    EXPECT_EQ(scalar("MATCH (n:P IN blue) RETURN n.name"), "created");
    run("MERGE (n:P {id:1} IN blue) ON MATCH SET n.name='matched', n IN red");
    EXPECT_EQ(scalar("MATCH (n:P IN red) RETURN n.name"), "matched");
    run("CREATE NODE TABLE L(id INT64 LOCAL PRIMARY KEY)");
    run("UNWIND [1,1,1] AS i MERGE (n:L {id:i} IN red)");
    EXPECT_EQ(scalar("MATCH (n:L IN red) RETURN count(*)"), "1");
}

TEST_F(NamespaceExecutionTest, MembershipSnapshotSurvivesConcurrentMove) {
    nodes();
    Connection reader(database.get());
    ASSERT_TRUE(reader.query("BEGIN TRANSACTION READ ONLY")->isSuccess());
    auto before = reader.query("MATCH (n:P IN red) RETURN count(*)");
    ASSERT_TRUE(before->isSuccess()) << before->getErrorMessage();
    EXPECT_EQ(before->getNext()->getValue(0)->toString(), "1");
    run("MATCH (n:P IN red) SET n IN blue");
    auto after = reader.query("MATCH (n:P IN red) RETURN count(*)");
    ASSERT_TRUE(after->isSuccess()) << after->getErrorMessage();
    EXPECT_EQ(after->getNext()->getValue(0)->toString(), "1");
    ASSERT_TRUE(reader.query("COMMIT")->isSuccess());
    EXPECT_EQ(scalar("MATCH (n:P IN red) RETURN count(*)"), "0");
}

TEST_F(NamespaceExecutionTest, OldSnapshotRetainsNamespaceIdentityAfterDropAndRecreate) {
    run("CREATE (:P {id:1} IN red)");
    Connection reader(database.get());
    ASSERT_TRUE(reader.query("BEGIN TRANSACTION READ ONLY")->isSuccess());
    run("MATCH (n:P {id:1}) DELETE n");
    run("DROP NAMESPACE red");
    run("CREATE NAMESPACE red");
    run("CREATE (:P {id:2} IN red)");
    auto result = reader.query("MATCH (n:P IN red) RETURN n.id, namespace(n)");
    ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
    ASSERT_TRUE(result->hasNext());
    auto tuple = result->getNext();
    EXPECT_EQ(tuple->getValue(0)->toString(), "1");
    EXPECT_EQ(tuple->getValue(1)->toString(), "red");
    ASSERT_TRUE(reader.query("COMMIT")->isSuccess());
    EXPECT_EQ(scalar("MATCH (n:P IN red) RETURN n.id"), "2");
}

TEST_F(NamespaceExecutionTest, NamespaceScansCrossVectorAndMembershipGroupBoundaries) {
    run("UNWIND range(0,4999) AS i CREATE (:P {id:i} IN red)");
    run("UNWIND range(5000,9999) AS i CREATE (:P {id:i} IN blue)");
    EXPECT_EQ(scalar("MATCH (n:P IN red) RETURN count(*)"), "5000");
    EXPECT_EQ(scalar("MATCH (n:P IN red, blue) RETURN count(*)"), "10000");
    EXPECT_EQ(scalar("MATCH (n:P IN red) RETURN sum(n.id)"), "12497500");
    run("MATCH (n:P IN red) WHERE n.id%2=0 SET n IN blue");
    EXPECT_EQ(scalar("MATCH (n:P IN red) RETURN count(*)"), "2500");
    EXPECT_EQ(scalar("MATCH (n:P IN blue) RETURN count(*)"), "7500");
    run("MATCH (n:P IN red) DELETE n");
    EXPECT_EQ(scalar("MATCH (n:P IN red) RETURN count(*)"), "0");
    run("DROP NAMESPACE red");
}

TEST_F(NamespaceExecutionTest, ScopedVectorScansIncludeUncommittedRowsAndObserveMoves) {
    nodes();
    run("BEGIN TRANSACTION");
    run("CREATE (:P {id:3} IN red), (:P {id:4} IN blue)");
    EXPECT_EQ(scalar("MATCH (n:P IN red) RETURN count(*)"), "2");
    EXPECT_EQ(scalar("MATCH (n:P IN blue) RETURN count(*)"), "2");
    run("MATCH (n:P {id:3}) SET n IN blue");
    EXPECT_EQ(scalar("MATCH (n:P IN red) RETURN count(*)"), "1");
    EXPECT_EQ(scalar("MATCH (n:P IN blue) RETURN count(*)"), "3");
    run("ROLLBACK");
    EXPECT_EQ(scalar("MATCH (n:P IN blue) RETURN count(*)"), "1");
}

TEST_F(NamespaceExecutionTest, WarmMembershipOffsetsObserveMovesRollbackAndOldSnapshots) {
    run("UNWIND range(0,4095) AS i CREATE (:P {id:i} IN red)");
    EXPECT_EQ(scalar("MATCH (n:P IN red) RETURN sum(n.id)"), "8386560");
    Connection reader(database.get());
    ASSERT_TRUE(reader.query("BEGIN TRANSACTION READ ONLY")->isSuccess());
    auto oldCount = reader.query("MATCH (n:P IN red) RETURN count(*)");
    ASSERT_TRUE(oldCount->isSuccess()) << oldCount->getErrorMessage();
    EXPECT_EQ(oldCount->getNext()->getValue(0)->toString(), "4096");
    run("BEGIN TRANSACTION");
    run("MATCH (n:P IN red) WHERE n.id%2=0 SET n IN blue");
    EXPECT_EQ(scalar("MATCH (n:P IN red) RETURN count(*)"), "2048");
    EXPECT_EQ(scalar("MATCH (n:P IN blue) RETURN count(*)"), "2048");
    run("ROLLBACK");
    EXPECT_EQ(scalar("MATCH (n:P IN red) RETURN count(*)"), "4096");
    run("MATCH (n:P IN red) WHERE n.id%2=0 SET n IN blue");
    EXPECT_EQ(scalar("MATCH (n:P IN red) RETURN sum(n.id)"), "4194304");
    auto snapshot = reader.query("MATCH (n:P IN red) RETURN count(*)");
    ASSERT_TRUE(snapshot->isSuccess()) << snapshot->getErrorMessage();
    EXPECT_EQ(snapshot->getNext()->getValue(0)->toString(), "4096");
    ASSERT_TRUE(reader.query("COMMIT")->isSuccess());
    run("MATCH (n:P IN blue) SET n IN red");
    EXPECT_EQ(scalar("MATCH (n:P IN red) RETURN sum(n.id)"), "8386560");
    EXPECT_EQ(scalar("MATCH (n:P IN blue) RETURN count(*)"), "0");
}

TEST_F(NamespaceExecutionTest, MembershipVersionsAreReclaimedAfterSnapshotRelease) {
    run("CREATE (:P {id:1} IN red)");
    auto* catalog = riag::catalog::Catalog::Get(*connection->getClientContext());
    const auto* latest = &riag::transaction::DUMMY_CHECKPOINT_TRANSACTION;
    const auto tableID = catalog->getTableCatalogEntry(latest, "P")->getTableID();
    const auto depth = [&]() {
        uint64_t count = 1;
        const riag::catalog::CatalogEntry* entry =
            catalog->getNamespaces()->getGroup(latest, tableID, 0);
        while (entry->hasPrev()) {
            entry = entry->getPrev();
            ++count;
        }
        return count;
    };
    for (uint64_t i = 0; i < 40; ++i) {
        run(std::string("MATCH (n:P) SET n IN ") + (i % 2 ? "red" : "blue"));
        EXPECT_LE(depth(), 2);
    }
    EXPECT_EQ(catalog->getNamespaces()->getGroup(&riag::transaction::DUMMY_TRANSACTION, tableID, 0),
        nullptr);
    Connection reader(database.get());
    ASSERT_TRUE(reader.query("BEGIN TRANSACTION READ ONLY")->isSuccess());
    ASSERT_TRUE(reader.query("MATCH (n:P IN red) RETURN count(*)")->isSuccess());
    for (uint64_t i = 0; i < 40; ++i) {
        run(std::string("MATCH (n:P) SET n IN ") + (i % 2 ? "red" : "blue"));
    }
    EXPECT_GE(depth(), 40);
    auto snapshot = reader.query("MATCH (n:P IN red) RETURN count(*)");
    ASSERT_TRUE(snapshot->isSuccess()) << snapshot->getErrorMessage();
    EXPECT_EQ(snapshot->getNext()->getValue(0)->toString(), "1");
    ASSERT_TRUE(reader.query("COMMIT")->isSuccess());
    run("MATCH (n:P) SET n IN blue");
    EXPECT_LE(depth(), 2);
    run("BEGIN TRANSACTION");
    run("MATCH (n:P) SET n IN red");
    run("ROLLBACK");
    EXPECT_EQ(scalar("MATCH (n:P IN blue) RETURN count(*)"), "1");
}

TEST_F(NamespaceExecutionTest, GlobalScanMasksIncludeGapsUnionsSnapshotsAndLocalRows) {
    run("UNWIND range(0,4999) AS i CREATE (:P {id:i})");
    run("MATCH (n:P) WHERE n.id>=1024 AND n.id<2048 SET n IN red");
    run("MATCH (n:P) WHERE n.id>=3072 AND n.id<4096 SET n IN blue");
    EXPECT_EQ(scalar("MATCH (n:P IN GLOBAL) RETURN count(*)"), "2952");
    EXPECT_EQ(scalar("MATCH (n:P IN GLOBAL) RETURN sum(n.id)"), "7255644");
    EXPECT_EQ(scalar("MATCH (n:P IN GLOBAL, red) RETURN count(*)"), "3976");
    EXPECT_EQ(scalar("MATCH (n:P IN GLOBAL, red) RETURN sum(n.id)"), "8827996");
    Connection reader(database.get());
    ASSERT_TRUE(reader.query("BEGIN TRANSACTION READ ONLY")->isSuccess());
    run("MATCH (n:P) WHERE n.id<128 SET n IN red");
    EXPECT_EQ(scalar("MATCH (n:P IN GLOBAL) RETURN count(*)"), "2824");
    auto old = reader.query("MATCH (n:P IN GLOBAL) RETURN count(*)");
    ASSERT_TRUE(old->isSuccess()) << old->getErrorMessage();
    EXPECT_EQ(old->getNext()->getValue(0)->toString(), "2952");
    ASSERT_TRUE(reader.query("COMMIT")->isSuccess());
    run("BEGIN TRANSACTION");
    run("CREATE (:P {id:5000}), (:P {id:5001} IN red)");
    EXPECT_EQ(scalar("MATCH (n:P IN GLOBAL) RETURN count(*)"), "2825");
    run("MATCH (n:P {id:5000}) SET n IN blue");
    EXPECT_EQ(scalar("MATCH (n:P IN GLOBAL) RETURN count(*)"), "2824");
    run("ROLLBACK");
    run("MATCH (n:P IN red) SET n IN GLOBAL");
    EXPECT_EQ(scalar("MATCH (n:P IN GLOBAL) RETURN count(*)"), "3976");
    EXPECT_EQ(scalar("MATCH (n:P IN GLOBAL), (m:P IN GLOBAL) "
                     "WHERE n.id=m.id AND m.id=4999 RETURN n.id"),
        "4999");
}

TEST_F(NamespaceExecutionTest, ConcurrentMembershipPublicationKeepsPinnedReaderConsistent) {
    nodes();
    Connection reader(database.get());
    ASSERT_TRUE(reader.query("BEGIN TRANSACTION READ ONLY")->isSuccess());
    std::atomic<bool> stop{false};
    std::atomic<uint64_t> reads{0};
    std::latch ready{1};
    std::string error;
    std::thread worker([&]() {
        const auto readOnce = [&]() {
            auto result = reader.query("MATCH (n:P IN red) RETURN count(*)");
            if (!result->isSuccess()) {
                error = result->getErrorMessage();
                return false;
            }
            if (result->getNext()->getValue(0)->toString() != "1") {
                error = "Pinned membership snapshot changed during publication.";
                return false;
            }
            reads.fetch_add(1, std::memory_order_relaxed);
            return true;
        };
        const auto initial = readOnce();
        ready.count_down();
        if (!initial) {
            return;
        }
        while (!stop.load(std::memory_order_relaxed) && readOnce()) {}
    });
    ready.wait();
    for (uint64_t i = 0; i < 80; ++i) {
        run(std::string("MATCH (n:P {id:1}) SET n IN ") + (i % 2 ? "red" : "blue"));
    }
    stop.store(true, std::memory_order_relaxed);
    worker.join();
    EXPECT_TRUE(error.empty()) << error;
    EXPECT_GT(reads.load(std::memory_order_relaxed), 0);
    ASSERT_TRUE(reader.query("COMMIT")->isSuccess());
    EXPECT_EQ(scalar("MATCH (n:P IN red) RETURN count(*)"), "1");
}

TEST_F(NamespaceExecutionTest, DenseGlobalMaskPreservesDeletedRowsAndFilteredInputs) {
    run("UNWIND range(0,4095) AS i CREATE (:P {id:i})");
    run("MATCH (n:P {id:4095}) SET n IN red");
    run("MATCH (n:P {id:1000}) DELETE n");
    EXPECT_EQ(scalar("MATCH (n:P IN GLOBAL) RETURN count(*)"), "4094");
    EXPECT_EQ(scalar("MATCH (n:P IN GLOBAL) RETURN sum(n.id)"), "8381465");
    EXPECT_EQ(scalar("MATCH (n:P IN GLOBAL, red) RETURN count(*)"), "4095");
    EXPECT_EQ(scalar("MATCH (n:P IN GLOBAL), (m:P IN GLOBAL) "
                     "WHERE n.id=m.id AND m.id IN [0,1000,2048] RETURN sum(n.id)"),
        "2048");
}

TEST_F(NamespaceExecutionTest, SingletonLocalStringKeyPlansRebindToMultipleNamespaces) {
    run("CREATE NODE TABLE L(id STRING LOCAL PRIMARY KEY, value INT64)");
    run("CREATE (:L {id:'same',value:10} IN red), (:L {id:'same',value:20} IN blue), "
        "(:L {id:'same',value:30})");
    EXPECT_EQ(scalar("MATCH (n:L {id:'missing'} IN red) RETURN count(*)"), "0");
    EXPECT_EQ(scalar("MATCH (n:L {id:'same'} IN GLOBAL) RETURN n.value"), "30");
    run("USE NAMESPACE red");
    auto prepared = connection->prepare("MATCH (n:L {id:$id}) RETURN sum(n.value)");
    ASSERT_TRUE(prepared->isSuccess()) << prepared->getErrorMessage();
    const auto check = [&](const std::string& expected) {
        auto result = connection->execute(prepared.get(),
            std::make_pair(std::string("id"), std::string("same")));
        ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
        EXPECT_EQ(result->getNext()->getValue(0)->toString(), expected);
    };
    check("10");
    run("USE NAMESPACE blue");
    check("20");
    run("USE NAMESPACE red, blue");
    check("30");
    run("USE NAMESPACE ALL NAMESPACES");
    check("60");
}

TEST_F(NamespaceExecutionTest, DiagnosticsDescribeImplicitAndMaterializedMembership) {
    EXPECT_EQ(scalar("CALL show_namespaces() RETURN count(*)"), "3");
    EXPECT_EQ(scalar("CALL namespace_info('P') RETURN membership_storage"), "IMPLICIT_GLOBAL");
    nodes();
    EXPECT_EQ(scalar("CALL namespace_info('P') RETURN membership_storage"), "MVCC_GROUPS");
    EXPECT_EQ(scalar("CALL namespace_info('P') RETURN element_counts"),
        "GLOBAL=1, `red`=1, `blue`=1");
    EXPECT_EQ(scalar("CALL namespace_info('P') RETURN primary_key_scope"), "GLOBAL");
    run("MATCH (n:P IN red) SET n IN blue");
    EXPECT_EQ(scalar("CALL namespace_info('P') RETURN element_counts"),
        "GLOBAL=1, `red`=0, `blue`=2");
    run("MATCH (n:P {id:2} IN blue) DELETE n");
    EXPECT_EQ(scalar("CALL namespace_info('P') RETURN element_counts"),
        "GLOBAL=1, `red`=0, `blue`=1");
    run("CREATE NODE TABLE L(id INT64 LOCAL PRIMARY KEY)");
    EXPECT_EQ(scalar("CALL namespace_info('L') RETURN primary_key_scope"), "LOCAL");
}

TEST_F(NamespaceExecutionTest, OptionalSubqueryAndGeneralNodeValuesRespectScopes) {
    nodes();
    EXPECT_EQ(scalar("MATCH (n:P IN red) RETURN namespace(CASE WHEN true THEN n ELSE n END)"),
        "red");
    EXPECT_EQ(scalar("MATCH (n:P IN red) WITH [n] AS xs UNWIND xs AS x RETURN namespace(x)"),
        "red");
    EXPECT_EQ(scalar("MATCH (a:P IN red) OPTIONAL MATCH (a)-[r:R IN blue]->(b:P) RETURN count(r)"),
        "0");
    EXPECT_EQ(scalar("MATCH (n:P) IN red WHERE EXISTS { MATCH (n:P IN blue) } RETURN count(*)"),
        "0");
    run("USE NAMESPACE red");
    EXPECT_EQ(scalar("MATCH (n:P IN blue) IN ALL NAMESPACES RETURN count(*)"), "1");
    EXPECT_EQ(scalar("MATCH (n:P) RETURN count(*)"), "1");
}

TEST_F(NamespaceExecutionTest, ShortestAndWeightedPathsFilterBeforeChoosingPaths) {
    run("CREATE REL TABLE S(FROM P TO P, cost INT64)");
    run("CREATE (:P {id:1} IN red), (:P {id:2} IN blue), (:P {id:3} IN red), (:P {id:4} IN red)");
    run("MATCH (a:P {id:1}), (b:P {id:2}), (c:P {id:3}), (d:P {id:4}) "
        "CREATE (a)-[:S {cost:1} IN blue]->(d), (a)-[:S {cost:1} IN red]->(b), "
        "(b)-[:S {cost:1} IN red]->(d), (a)-[:S {cost:3} IN red]->(c), (c)-[:S {cost:3} IN "
        "red]->(d)");
    EXPECT_EQ(
        scalar(
            "MATCH (a:P {id:1})-[r:S* SHORTEST 1..4 IN red]->(b:P {id:4}) IN red RETURN length(r)"),
        "2");
    EXPECT_EQ(scalar("MATCH (a:P {id:1})-[r:S* WSHORTEST(cost) 1..4 IN red]->(b:P {id:4}) IN red "
                     "RETURN CAST(cost(r) AS INT64)"),
        "6");
    EXPECT_EQ(scalar("MATCH (a:P {id:1})-[r:S* ALL SHORTEST 1..4 IN red]->(b:P {id:4}) IN red "
                     "RETURN count(*)"),
        "1");
}

TEST_F(NamespaceExecutionTest, LocalStringKeyRangeAndSnapshotLookups) {
    run("CREATE NODE TABLE L(key STRING LOCAL PRIMARY KEY)");
    run("CREATE (:L {key:'a'} IN red), (:L {key:'a'} IN blue), (:L {key:'b'} IN red)");
    EXPECT_EQ(scalar("MATCH (n:L) WHERE n.key >= 'a' AND n.key <= 'b' RETURN count(*)"), "3");
    EXPECT_EQ(scalar("MATCH (n:L IN red) WHERE n.key >= 'a' AND n.key <= 'b' RETURN count(*)"),
        "2");
    Connection reader(database.get());
    ASSERT_TRUE(reader.query("BEGIN TRANSACTION READ ONLY")->isSuccess());
    run("MATCH (n:L {key:'b'} IN red) SET n IN blue");
    auto result = reader.query("MATCH (n:L {key:'b'} IN red) RETURN count(*)");
    ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
    EXPECT_EQ(result->getNext()->getValue(0)->toString(), "1");
    ASSERT_TRUE(reader.query("COMMIT")->isSuccess());
    EXPECT_EQ(scalar("MATCH (n:L {key:'b'} IN blue) RETURN count(*)"), "1");
}

TEST_F(NamespaceExecutionTest, PreparedWritesUseCurrentSessionAndGraphSwitchResetsSelection) {
    auto prepared = connection->prepare("CREATE (n:P {id:$id}) RETURN namespace(n)");
    ASSERT_TRUE(prepared->isSuccess()) << prepared->getErrorMessage();
    run("USE NAMESPACE red");
    auto result =
        connection->execute(prepared.get(), std::make_pair(std::string("id"), int64_t{1}));
    ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
    EXPECT_EQ(result->getNext()->getValue(0)->toString(), "red");
    run("USE NAMESPACE blue");
    result = connection->execute(prepared.get(), std::make_pair(std::string("id"), int64_t{2}));
    ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
    EXPECT_EQ(result->getNext()->getValue(0)->toString(), "blue");
    run("CREATE GRAPH other");
    run("USE GRAPH other");
    run("CREATE NODE TABLE Q(id INT64 PRIMARY KEY)");
    EXPECT_EQ(scalar("CREATE (n:Q {id:1}) RETURN count(*)"), "1");
    run("USE GRAPH main");
    EXPECT_EQ(scalar("MATCH (n:P) RETURN count(*)"), "2");
}

TEST_F(NamespaceExecutionTest, DroppingSelectedGraphResetsScopeBeforeNextStatement) {
    nodes();
    run("CREATE GRAPH alpha");
    run("USE GRAPH alpha");
    run("CREATE NAMESPACE tenant");
    run("CREATE NODE TABLE P(id INT64 LOCAL PRIMARY KEY)");
    run("CREATE (:P {id:1} IN tenant)");
    run("USE NAMESPACE tenant");
    run("DROP GRAPH alpha");
    EXPECT_EQ(scalar("RETURN 1"), "1");
    EXPECT_EQ(scalar("MATCH (n:P) RETURN count(*)"), "3");
    run("CREATE (:P {id:3})");
    EXPECT_EQ(scalar("MATCH (n:P IN GLOBAL) RETURN count(*)"), "2");
}

TEST_F(NamespaceExecutionTest, CtasUsesSessionTargetAndRejectsAmbiguity) {
    nodes();
    run("USE NAMESPACE red");
    run("CREATE NODE TABLE T AS MATCH (n:P) RETURN n.id AS id, n.name AS name");
    EXPECT_EQ(scalar("MATCH (n:T) RETURN namespace(n)"), "red");
    run("USE NAMESPACE blue");
    EXPECT_EQ(scalar("MATCH (n:T) RETURN count(*)"), "0");
    run("USE NAMESPACE red, blue");
    fails("CREATE NODE TABLE U AS MATCH (n:P) RETURN n.id AS id");
}

TEST_F(NamespaceExecutionTest, ArrowAndCsrResultsEnforceScopesAndBlindProjectionRejectsThem) {
    nodes();
    run("MATCH (a:P {id:1}), (b:P {id:2}) CREATE (a)-[:R IN GLOBAL]->(b)");
    auto result = connection->queryAsArrow(
        "MATCH (a:P IN red)-[r:R IN GLOBAL]->(b:P IN blue) RETURN a.rowid, r.rowid, b.rowid", 2);
    ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
    auto* arrow = dynamic_cast<ArrowQueryResult*>(result.get());
    ASSERT_NE(arrow, nullptr);
    if (arrow->hasCSRMetadata()) {
        EXPECT_EQ(arrow->getCSRMetadata().indices.size(), 1);
    } else {
        EXPECT_EQ(result->getNumTuples(), 1);
    }
    run("USE NAMESPACE red, blue");
    result =
        connection->queryAsArrow("MATCH (a:P)-[r:R]->(b:P) RETURN a.rowid, r.rowid, b.rowid", 2);
    ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
    EXPECT_EQ(result->getNumTuples(), 0);
    fails("CALL PROJECT_GRAPH('scoped', ['P'], ['R'])", "namespace");
}

TEST_F(NamespaceExecutionTest, AddedRelationshipConnectionsInheritNamespacePolicy) {
    run("CREATE NODE TABLE Q(id INT64 PRIMARY KEY)");
    run("CREATE REL TABLE S IN red (FROM P TO P)");
    run("ALTER TABLE S ADD FROM P TO Q");
    run("CREATE (:P {id:1} IN blue), (:Q {id:2} IN blue)");
    fails("MATCH (a:P), (b:Q) CREATE (a)-[:S IN blue]->(b)");
    run("MATCH (a:P), (b:Q) CREATE (a)-[:S IN red]->(b)");
    EXPECT_EQ(scalar("MATCH ()-[r:S IN red]->() RETURN count(*)"), "1");
    run("ALTER TABLE S DROP FROM P TO Q");
    run("DROP TABLE S");
    run("DROP NAMESPACE red");
}

// ALTER NAMESPACE ... RENAME TO (namespace.md, section 4.1) changes only the definition's name.
// The ID, and everything keyed by it, stays: memberships, table policies, LOCAL key domains and
// session selections. Statement text is resolved by name again when its plan is rebound.
TEST_F(NamespaceExecutionTest, RenameKeepsIdentityMembersPoliciesAndLocalKeys) {
    run("CREATE NODE TABLE L IN GLOBAL, red, blue (id INT64 LOCAL PRIMARY KEY, name STRING)");
    run("CREATE REL TABLE E IN red (FROM L TO L)");
    run("CREATE (:L {id:1, name:'r'} IN red), (:L {id:1, name:'b'} IN blue), (:L {id:1})");
    run("MATCH (a:L IN red), (b:L IN blue) CREATE (a)-[:E IN red]->(b)");
    const auto id = scalar("CALL show_namespaces() WHERE name = 'red' RETURN id");
    run("ALTER NAMESPACE red RENAME TO crimson");
    EXPECT_EQ(scalar("CALL show_namespaces() WHERE name = 'crimson' RETURN id"), id);
    EXPECT_EQ(scalar("CALL show_namespaces() RETURN count(*)"), "3");
    EXPECT_EQ(scalar("MATCH (n:L {name:'r'}) RETURN namespace(n)"), "crimson");
    EXPECT_EQ(scalar("MATCH ()-[e:E]->() RETURN namespace(e)"), "crimson");
    EXPECT_EQ(scalar("MATCH (n:L IN crimson) RETURN n.name"), "r");
    EXPECT_EQ(scalar("MATCH (a:L IN crimson)-[e:E IN crimson]->(b:L IN blue) RETURN b.name"), "b");
    fails("MATCH (n:L IN red) RETURN n", "Namespace red does not exist.");
    fails("USE NAMESPACE red", "Namespace red does not exist.");
    EXPECT_EQ(scalar("MATCH (n:L) WHERE namespace(n) = 'red' RETURN count(*)"), "0");
    // The table policies name the namespace by ID, so they follow the rename.
    EXPECT_EQ(scalar("CALL namespace_info('L') RETURN allowed_namespaces"),
        "GLOBAL, `crimson`, `blue`");
    EXPECT_EQ(scalar("CALL namespace_info('E') RETURN allowed_namespaces"), "`crimson`");
    EXPECT_EQ(scalar("CALL namespace_info('L') RETURN element_counts"),
        "GLOBAL=1, `crimson`=1, `blue`=1");
    // The LOCAL key domain is the renamed namespace's: id 1 is taken there, free elsewhere.
    fails("CREATE (:L {id:1} IN crimson)");
    run("CREATE (:L {id:2, name:'r2'} IN crimson)");
    EXPECT_EQ(scalar("MATCH (n:L {id:1} IN crimson) RETURN n.name"), "r");
    EXPECT_EQ(scalar("MATCH (n:L {id:2}) RETURN namespace(n)"), "crimson");
    // Dropping stays restrictive: members and the finite policy still reference the ID.
    fails("DROP NAMESPACE crimson", "is referenced by a table policy");
    run("USE NAMESPACE crimson");
    EXPECT_EQ(scalar("MATCH (n:L) RETURN count(*)"), "2");
}

// DROP NAMESPACE reports the same reason whatever order the catalog entries iterate in: the table
// policy before the graph elements, and the elements alone where no policy names the namespace
// (RiaGraphDev#227). Each namespace below has one policy and one membership entry naming it, so
// the old first-hit check reported the policy only where the policy happened to hash first.
TEST_F(NamespaceExecutionTest, DropNamespaceBlockingReasonIsOrderIndependent) {
    for (auto i = 0; i < 8; ++i) {
        const auto suffix = std::to_string(i);
        run("CREATE NAMESPACE ns" + suffix);
        run("CREATE NODE TABLE T" + suffix + " IN ns" + suffix + " (id INT64 PRIMARY KEY)");
        run("CREATE (:T" + suffix + " {id:1} IN ns" + suffix + ")");
    }
    for (auto i = 0; i < 8; ++i) {
        fails("DROP NAMESPACE ns" + std::to_string(i), "is referenced by a table policy");
    }
    // P has an unrestricted policy: only its elements keep red alive.
    run("CREATE (:P {id:1} IN red)");
    fails("DROP NAMESPACE red", "still contains graph elements");
    run("MATCH (n:P) DELETE n");
    run("DROP NAMESPACE red");
}

TEST_F(NamespaceExecutionTest, RenameErrors) {
    fails("ALTER NAMESPACE missing RENAME TO other", "Namespace missing does not exist.");
    fails("ALTER NAMESPACE red RENAME TO blue", "Namespace blue already exists.");
    // The current name is taken. Names are case-sensitive (#324), so another casing is free.
    fails("ALTER NAMESPACE red RENAME TO red", "Namespace red already exists.");
    fails("ALTER NAMESPACE RED RENAME TO other", "Namespace RED does not exist.");
    // Only the keyword GLOBAL, in any casing, is the implicit namespace; quoted it is a name.
    for (const auto* global : {"GLOBAL", "global", "Global"}) {
        fails(std::string("ALTER NAMESPACE ") + global + " RENAME TO other",
            "GLOBAL is the implicit namespace and cannot be used as a named namespace.");
        fails(std::string("ALTER NAMESPACE red RENAME TO ") + global,
            "GLOBAL is the implicit namespace and cannot be used as a named namespace.");
    }
    // ALTER TABLE ... RENAME TO has no IF EXISTS; neither has this.
    fails("ALTER NAMESPACE IF EXISTS red RENAME TO other", "Parser exception");
    fails("ALTER NAMESPACE red RENAME TO other, more", "Parser exception");
    EXPECT_EQ(scalar("CALL show_namespaces() WHERE name = 'red' RETURN count(*)"), "1");
    EXPECT_EQ(scalar("CALL show_namespaces() RETURN count(*)"), "3");
    fails("ALTER NAMESPACE `GLOBAL` RENAME TO other", "Namespace GLOBAL does not exist.");
    // Quoting keeps spaces and case as written; the name then matches only that spelling.
    run("ALTER NAMESPACE red RENAME TO `Team Red`");
    run("CREATE (:P {id:1} IN `Team Red`)");
    EXPECT_EQ(scalar("MATCH (n:P) RETURN namespace(n)"), "Team Red");
    EXPECT_EQ(scalar("MATCH (n:P IN `Team Red`) RETURN count(*)"), "1");
    fails("MATCH (n:P IN `team red`) RETURN count(*)", "Namespace team red does not exist.");
    run("BEGIN TRANSACTION READ ONLY");
    fails("ALTER NAMESPACE `Team Red` RENAME TO red");
    connection->query("ROLLBACK");
    EXPECT_EQ(scalar("MATCH (n:P) RETURN namespace(n)"), "Team Red");
}

TEST_F(NamespaceExecutionTest, RenameRollsBackAndIsVisibleInsideItsTransaction) {
    nodes();
    run("USE NAMESPACE red");
    run("BEGIN TRANSACTION");
    run("ALTER NAMESPACE red RENAME TO crimson");
    EXPECT_EQ(scalar("MATCH (n:P) RETURN namespace(n)"), "crimson");
    EXPECT_EQ(scalar("MATCH (n:P IN crimson) RETURN count(*)"), "1");
    EXPECT_EQ(scalar("CALL show_namespaces() WHERE name = 'red' RETURN count(*)"), "0");
    run("ROLLBACK");
    EXPECT_EQ(scalar("MATCH (n:P) RETURN namespace(n)"), "red");
    EXPECT_EQ(scalar("MATCH (n:P IN red) RETURN n.name"), "red");
    fails("MATCH (n:P IN crimson) RETURN n", "Namespace crimson does not exist.");
    EXPECT_EQ(scalar("CALL show_namespaces() RETURN count(*)"), "3");
    // A failing statement aborts the explicit transaction, and the rename with it.
    run("BEGIN TRANSACTION");
    run("ALTER NAMESPACE red RENAME TO crimson");
    fails("MATCH (n:P IN red) RETURN n", "Namespace red does not exist.");
    fails("COMMIT");
    EXPECT_EQ(scalar("MATCH (n:P) RETURN namespace(n)"), "red");
    // Renames compose within a transaction: the identity always ends on one name.
    run("BEGIN TRANSACTION");
    run("ALTER NAMESPACE red RENAME TO crimson");
    run("ALTER NAMESPACE crimson RENAME TO scarlet");
    run("COMMIT");
    EXPECT_EQ(scalar("MATCH (n:P) RETURN namespace(n)"), "scarlet");
    run("ALTER NAMESPACE scarlet RENAME TO red");
    EXPECT_EQ(scalar("MATCH (n:P) RETURN namespace(n)"), "red");
    EXPECT_EQ(scalar("CALL show_namespaces() RETURN count(*)"), "3");
    // Rolling back DDL on a name the identity held earlier leaves the identity's name alone.
    run("ALTER NAMESPACE red RENAME TO crimson");
    for (const auto* ddl : {"CREATE NAMESPACE red", "CREATE NAMESPACE scarlet",
             "ALTER NAMESPACE crimson RENAME TO red", "ALTER NAMESPACE crimson RENAME TO rose",
             "ALTER NAMESPACE blue RENAME TO red"}) {
        run("BEGIN TRANSACTION");
        run(ddl);
        run("ROLLBACK");
        EXPECT_EQ(scalar("MATCH (n:P) RETURN namespace(n)"), "crimson") << ddl;
        EXPECT_EQ(scalar("MATCH (n:P IN crimson) RETURN count(*)"), "1") << ddl;
        EXPECT_EQ(scalar("CALL show_namespaces() RETURN count(*)"), "3") << ddl;
    }
    run("USE NAMESPACE ALL NAMESPACES");
    EXPECT_EQ(scalar("MATCH (n:P {id:2}) RETURN namespace(n)"), "blue");
}

TEST_F(NamespaceExecutionTest, RenameRebindsPreparedStatementsByName) {
    nodes();
    auto byName = connection->prepare("MATCH (n:P) IN red RETURN count(*)");
    ASSERT_TRUE(byName->isSuccess()) << byName->getErrorMessage();
    auto projection = connection->prepare("MATCH (n:P {id:1}) RETURN namespace(n)");
    ASSERT_TRUE(projection->isSuccess()) << projection->getErrorMessage();
    auto filter = connection->prepare("MATCH (n:P) WHERE namespace(n) = 'red' RETURN count(*)");
    ASSERT_TRUE(filter->isSuccess()) << filter->getErrorMessage();
    auto value = [&](PreparedStatement* statement) -> std::string {
        auto result = connection->execute(statement);
        EXPECT_TRUE(result->isSuccess()) << result->getErrorMessage();
        return result->isSuccess() ? result->getNext()->getValue(0)->toString() : "<error>";
    };
    EXPECT_EQ(value(byName.get()), "1");
    EXPECT_EQ(value(projection.get()), "red");
    EXPECT_EQ(value(filter.get()), "1");
    run("ALTER NAMESPACE red RENAME TO crimson");
    // The old name no longer resolves when the plan is rebound; the statement does not
    // silently follow the identity it was first bound to.
    auto stale = connection->execute(byName.get());
    EXPECT_FALSE(stale->isSuccess());
    EXPECT_NE(stale->getErrorMessage().find("Namespace red does not exist."), std::string::npos)
        << stale->getErrorMessage();
    EXPECT_EQ(value(projection.get()), "crimson");
    EXPECT_EQ(value(filter.get()), "0");
    // A new namespace with the old name is a new identity, without the renamed members.
    run("CREATE NAMESPACE red");
    EXPECT_EQ(value(byName.get()), "0");
    run("CREATE (:P {id:5} IN red)");
    EXPECT_EQ(value(byName.get()), "1");
    EXPECT_EQ(value(filter.get()), "1");
    EXPECT_EQ(scalar("MATCH (n:P IN crimson) RETURN n.id"), "1");
    // An uncommitted rename in the connection's own transaction refreshes the binding too.
    run("BEGIN TRANSACTION");
    run("ALTER NAMESPACE red RENAME TO rose");
    stale = connection->execute(byName.get());
    EXPECT_FALSE(stale->isSuccess());
    connection->query("ROLLBACK");
    EXPECT_EQ(value(byName.get()), "1");
}

TEST_F(NamespaceExecutionTest, RenameKeepsSessionSelectionsAndOtherConnectionsSeeNewName) {
    nodes();
    Connection other(database.get());
    ASSERT_TRUE(other.query("USE NAMESPACE red")->isSuccess());
    run("USE NAMESPACE red");
    auto prepared = connection->prepare("MATCH (n:P) RETURN n.name, namespace(n)");
    ASSERT_TRUE(prepared->isSuccess()) << prepared->getErrorMessage();
    run("ALTER NAMESPACE red RENAME TO crimson");
    // A selection is an identity, not a name: it follows the renamed namespace.
    auto result = connection->execute(prepared.get());
    ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
    auto tuple = result->getNext();
    EXPECT_EQ(tuple->getValue(0)->toString(), "red");
    EXPECT_EQ(tuple->getValue(1)->toString(), "crimson");
    EXPECT_FALSE(result->hasNext());
    result = other.query("MATCH (n:P) RETURN namespace(n)");
    ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
    EXPECT_EQ(result->getNext()->getValue(0)->toString(), "crimson");
    EXPECT_FALSE(result->hasNext());
    // Creating with the session default still targets the selected identity.
    result = other.query("CREATE (n:P {id:7}) RETURN namespace(n)");
    ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
    EXPECT_EQ(result->getNext()->getValue(0)->toString(), "crimson");
    // A namespace created under the old name afterwards is not the selected one.
    run("CREATE NAMESPACE red");
    result = other.query("MATCH (n:P) RETURN count(*)");
    ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
    EXPECT_EQ(result->getNext()->getValue(0)->toString(), "2");
}

TEST_F(NamespaceExecutionTest, OldSnapshotsKeepTheNameTheyStartedWith) {
    nodes();
    Connection reader(database.get());
    ASSERT_TRUE(reader.query("BEGIN TRANSACTION READ ONLY")->isSuccess());
    auto read = [&](const std::string& query) -> std::string {
        auto result = reader.query(query);
        EXPECT_TRUE(result->isSuccess()) << query << "\n" << result->getErrorMessage();
        return result->isSuccess() && result->hasNext() ?
                   result->getNext()->getValue(0)->toString() :
                   "<error>";
    };
    EXPECT_EQ(read("MATCH (n:P {id:1}) RETURN namespace(n)"), "red");
    run("BEGIN TRANSACTION");
    run("ALTER NAMESPACE red RENAME TO crimson");
    // Neither the uncommitted rename nor its commit changes the reader's snapshot.
    EXPECT_EQ(read("MATCH (n:P {id:1}) RETURN namespace(n)"), "red");
    Connection autoReader(database.get());
    auto result = autoReader.query("MATCH (n:P IN red) RETURN namespace(n)");
    ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
    EXPECT_EQ(result->getNext()->getValue(0)->toString(), "red");
    run("COMMIT");
    EXPECT_EQ(read("MATCH (n:P {id:1}) RETURN namespace(n)"), "red");
    EXPECT_EQ(read("MATCH (n:P IN red) RETURN n.name"), "red");
    EXPECT_EQ(read("CALL show_namespaces() WHERE name = 'red' RETURN count(*)"), "1");
    auto missing = reader.query("MATCH (n:P IN crimson) RETURN n");
    EXPECT_FALSE(missing->isSuccess());
    reader.query("ROLLBACK");
    EXPECT_EQ(read("MATCH (n:P {id:1}) RETURN namespace(n)"), "crimson");
    result = autoReader.query("MATCH (n:P IN crimson) RETURN namespace(n)");
    ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
    EXPECT_EQ(result->getNext()->getValue(0)->toString(), "crimson");
}

TEST_F(NamespaceExecutionTest, RenameReusesFreedNamesWithoutMergingIdentities) {
    nodes();
    const auto redID = scalar("CALL show_namespaces() WHERE name = 'red' RETURN id");
    run("CREATE NAMESPACE old");
    const auto oldID = scalar("CALL show_namespaces() WHERE name = 'old' RETURN id");
    run("DROP NAMESPACE old");
    // A dropped namespace's name is free: red takes it and keeps its own identity.
    run("ALTER NAMESPACE red RENAME TO old");
    EXPECT_EQ(scalar("CALL show_namespaces() WHERE name = 'old' RETURN id"), redID);
    EXPECT_NE(redID, oldID);
    EXPECT_EQ(scalar("MATCH (n:P IN old) RETURN n.name"), "red");
    // The freed name red is then a new namespace with a fresh ID and no members.
    run("CREATE NAMESPACE red");
    const auto newRedID = scalar("CALL show_namespaces() WHERE name = 'red' RETURN id");
    EXPECT_GT(std::stoull(newRedID), std::stoull(oldID));
    EXPECT_EQ(scalar("MATCH (n:P IN red) RETURN count(*)"), "0");
    run("CREATE (:P {id:9, name:'new red'} IN red)");
    EXPECT_EQ(scalar("MATCH (n:P IN red) RETURN n.name"), "new red");
    EXPECT_EQ(scalar("MATCH (n:P IN old) RETURN n.name"), "red");
    EXPECT_EQ(scalar("MATCH (n:P) RETURN count(*)"), "4");
    // Swapping two names, as a publication swaps generations, goes through a free name.
    run("BEGIN TRANSACTION");
    run("ALTER NAMESPACE red RENAME TO swap");
    run("ALTER NAMESPACE old RENAME TO red");
    run("ALTER NAMESPACE swap RENAME TO old");
    run("COMMIT");
    EXPECT_EQ(scalar("MATCH (n:P IN red) RETURN n.name"), "red");
    EXPECT_EQ(scalar("MATCH (n:P IN old) RETURN n.name"), "new red");
    EXPECT_EQ(scalar("CALL show_namespaces() WHERE name = 'red' RETURN id"), redID);
    EXPECT_EQ(scalar("CALL show_namespaces() WHERE name = 'old' RETURN id"), newRedID);
}

TEST_F(NamespaceExecutionTest, RenameInAGraphCatalogStaysInThatCatalog) {
    run("CREATE GRAPH alpha");
    run("USE GRAPH alpha");
    run("CREATE NAMESPACE red");
    run("CREATE NODE TABLE Q(id INT64 LOCAL PRIMARY KEY)");
    run("CREATE (:Q {id:1} IN red)");
    run("ALTER NAMESPACE red RENAME TO crimson");
    EXPECT_EQ(scalar("MATCH (n:Q) RETURN namespace(n)"), "crimson");
    run("USE GRAPH main");
    // The main catalog's red is another identity and keeps its name.
    EXPECT_EQ(scalar("CALL show_namespaces() WHERE name = 'red' RETURN count(*)"), "1");
    EXPECT_EQ(scalar("CALL show_namespaces() WHERE name = 'crimson' RETURN count(*)"), "0");
}

class NamespaceMultiWriteTest : public NamespaceExecutionTest {
protected:
    void SetUp() override {
        SystemConfig config;
        config.bufferPoolSize = 64 * 1024 * 1024;
        config.maxNumThreads = 2;
        config.enableMultiWrites = true;
        database = std::make_unique<Database>("", config);
        connection = std::make_unique<Connection>(database.get());
        run("CREATE NAMESPACE red");
        run("CREATE NODE TABLE P(id INT64 PRIMARY KEY)");
    }
};

TEST_F(NamespaceMultiWriteTest, NamespaceSchemaChangesConflictWithOtherWriters) {
    Connection other(database.get());
    run("BEGIN TRANSACTION");
    run("CREATE (:P {id:1} IN red)");
    auto drop = other.query("DROP NAMESPACE red");
    EXPECT_FALSE(drop->isSuccess());
    run("COMMIT");
    EXPECT_EQ(scalar("MATCH (n:P IN red) RETURN count(*)"), "1");
    run("BEGIN TRANSACTION");
    run("CREATE NAMESPACE blue");
    auto write = other.query("CREATE (:P {id:2})");
    EXPECT_FALSE(write->isSuccess());
    run("ROLLBACK");
    write = other.query("CREATE (:P {id:2})");
    EXPECT_TRUE(write->isSuccess()) << write->getErrorMessage();
}

TEST_F(NamespaceMultiWriteTest, StaleNamespaceDdlSnapshotCannotDropCommittedMembership) {
    run("BEGIN TRANSACTION");
    Connection other(database.get());
    auto write = other.query("CREATE (:P {id:1} IN red)");
    ASSERT_TRUE(write->isSuccess()) << write->getErrorMessage();
    fails("DROP NAMESPACE red");
    EXPECT_EQ(scalar("MATCH (n:P IN red) RETURN count(*)"), "1");
}

class NamespacePersistenceTest : public NamespaceExecutionTest {
protected:
    void SetUp() override {
        // The directory is named after the test, not the clock: where death tests re-execute the
        // binary (always on Windows), the child runs SetUp() again and must reach the directory
        // the parent reopens after EXPECT_EXIT (RiaGraphDev#227). The child's cleanup only
        // removes what the parent's SetUp() created and has closed again by then.
        const auto* testInfo = ::testing::UnitTest::GetInstance()->current_test_info();
        directory =
            std::filesystem::temp_directory_path() /
            (std::string("riag_namespace_") + testInfo->test_suite_name() + "." + testInfo->name());
        std::filesystem::remove_all(directory);
        std::filesystem::create_directories(directory);
        open();
    }
    void TearDown() override {
        connection.reset();
        database.reset();
        std::filesystem::remove_all(directory);
    }
    void open() {
        SystemConfig config;
        config.bufferPoolSize = 64 * 1024 * 1024;
        config.maxNumThreads = 2;
        config.autoCheckpoint = false;
        config.forceCheckpointOnClose = false;
        database = std::make_unique<Database>((directory / "database").string(), config);
        connection = std::make_unique<Connection>(database.get());
    }
    void reopen() {
        connection.reset();
        database.reset();
        open();
    }
    std::filesystem::path directory;
};

TEST_F(NamespacePersistenceTest, CheckpointReopenPreservesLocalKeysAndCrossNamespaceEdges) {
    run("CREATE NAMESPACE red");
    run("CREATE NAMESPACE blue");
    run("CREATE NODE TABLE L IN red, blue (id INT64 LOCAL PRIMARY KEY)");
    run("CREATE REL TABLE R(FROM L TO L)");
    run("CREATE (:L {id:1} IN red), (:L {id:1} IN blue)");
    run("MATCH (a:L IN red), (b:L IN blue) CREATE (a)-[:R IN red]->(b)");
    run("CHECKPOINT");
    reopen();
    EXPECT_EQ(scalar("MATCH (n:L {id:1}) RETURN count(*)"), "2");
    EXPECT_EQ(scalar("MATCH (a:L IN red)-[r:R IN red]->(b:L IN blue) RETURN count(*)"), "1");
    fails("CREATE (:L {id:1} IN red)");
    run("MATCH ()-[r:R]->() SET r IN blue");
    run("CHECKPOINT");
    reopen();
    EXPECT_EQ(scalar("MATCH ()-[r:R IN blue]->() RETURN count(*)"), "1");
}

TEST_F(NamespacePersistenceTest, SelectedGraphNamespaceCatalogAndLocalIndexesReopen) {
    run("CREATE GRAPH alpha");
    run("USE GRAPH alpha");
    run("CREATE NAMESPACE red");
    run("CREATE NAMESPACE blue");
    run("CREATE NODE TABLE P(id INT64 LOCAL PRIMARY KEY)");
    run("CREATE (:P {id:1} IN red), (:P {id:1} IN blue)");
    run("USE NAMESPACE red");
    run("CHECKPOINT");
    run("USE GRAPH main");
    reopen();
    run("USE GRAPH alpha");
    EXPECT_EQ(scalar("MATCH (n:P {id:1}) RETURN count(*)"), "2");
    EXPECT_EQ(scalar("MATCH (n:P {id:1} IN blue) RETURN namespace(n)"), "blue");
    run("USE NAMESPACE red");
    EXPECT_EQ(scalar("MATCH (n:P) RETURN count(*)"), "1");
    run("USE GRAPH main");
    EXPECT_EQ(scalar("CALL show_namespaces() RETURN count(*)"), "1");
}

TEST_F(NamespacePersistenceTest, UniformRunAndSparseGroupsSurviveWalAndCheckpoint) {
    run("CREATE NAMESPACE red");
    run("CREATE NAMESPACE blue");
    run("CREATE NODE TABLE P(id INT64 PRIMARY KEY)");
    run("UNWIND range(0,2047) AS i CREATE (:P {id:i} IN red)");
    run("UNWIND range(2048,3071) AS i CREATE (:P {id:i})");
    run("CREATE (:P {id:3072} IN blue)");
    run("MATCH (n:P {id:1025}) SET n IN blue");
    // First group is uniform red; second uses runs; fourth is sparse blue.
    for (auto checkpoint = 0; checkpoint < 2; ++checkpoint) {
        if (checkpoint) {
            run("CHECKPOINT");
        }
        reopen();
        EXPECT_EQ(scalar("MATCH (n:P IN red) RETURN count(*)"), "2047");
        EXPECT_EQ(scalar("MATCH (n:P IN blue) RETURN count(*)"), "2");
        EXPECT_EQ(scalar("MATCH (n:P IN GLOBAL) RETURN count(*)"), "1024");
        EXPECT_EQ(scalar("MATCH (n:P {id:1025}) RETURN namespace(n)"), "blue");
    }
}

TEST_F(NamespacePersistenceTest, PreparedGlobalPlanRefreshesOnFirstNamespaceUse) {
    run("CREATE NODE TABLE P(id INT64 PRIMARY KEY)");
    run("CREATE (:P {id:0})");
    auto prepared = connection->prepare("MATCH (n:P {id:$id}) RETURN namespace(n)");
    ASSERT_TRUE(prepared->isSuccess()) << prepared->getErrorMessage();
    auto result =
        connection->execute(prepared.get(), std::make_pair(std::string("id"), int64_t{0}));
    ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
    EXPECT_TRUE(result->getNext()->getValue(0)->isNull());
    run("CREATE NAMESPACE red");
    run("CREATE (:P {id:1} IN red)");
    result = connection->execute(prepared.get(), std::make_pair(std::string("id"), int64_t{1}));
    ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
    EXPECT_EQ(result->getNext()->getValue(0)->toString(), "red");
}

TEST_F(NamespacePersistenceTest, PlansBoundInOldSnapshotRefreshAfterSnapshotEnds) {
    run("CREATE NODE TABLE P(id INT64 PRIMARY KEY)");
    run("CREATE (:P {id:0})");
    Connection reader(database.get());
    ASSERT_TRUE(reader.query("BEGIN TRANSACTION READ ONLY")->isSuccess());
    run("CREATE NAMESPACE red");
    run("CREATE (:P {id:1} IN red)");
    auto prepared = reader.prepare("MATCH (n:P {id:$id}) RETURN namespace(n)");
    ASSERT_TRUE(prepared->isSuccess()) << prepared->getErrorMessage();
    auto result = reader.execute(prepared.get(), std::make_pair(std::string("id"), int64_t{0}));
    ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
    EXPECT_TRUE(result->getNext()->getValue(0)->isNull());
    ASSERT_TRUE(reader.query("COMMIT")->isSuccess());
    result = reader.execute(prepared.get(), std::make_pair(std::string("id"), int64_t{1}));
    ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
    EXPECT_EQ(result->getNext()->getValue(0)->toString(), "red");
}

TEST_F(NamespacePersistenceTest, CopyUsesNamespaceAndLocalKeyDomains) {
    run("CREATE NAMESPACE red");
    run("CREATE NAMESPACE blue");
    run("CREATE NODE TABLE L(id INT64 LOCAL PRIMARY KEY)");
    run("CREATE REL TABLE R(FROM L TO L, value INT64)");
    const auto nodesFile = directory / "nodes.csv";
    const auto edgesFile = directory / "edges.csv";
    {
        std::ofstream file(nodesFile);
        file << "id\n1\n2\n";
    }
    {
        std::ofstream file(edgesFile);
        file << "from,to,value\n1,2,7\n";
    }
    run("COPY L IN red FROM '" + nodesFile.generic_string() + "' (HEADER=true)");
    run("COPY L IN blue FROM '" + nodesFile.generic_string() + "' (HEADER=true)");
    run("COPY R IN blue FROM '" + edgesFile.generic_string() + "' (HEADER=true)");
    EXPECT_EQ(scalar("MATCH (n:L {id:1}) RETURN count(*)"), "2");
    EXPECT_EQ(scalar("MATCH (a:L IN blue)-[r:R IN blue]->(b:L IN blue) RETURN r.value"), "7");
    EXPECT_EQ(scalar("MATCH (a:L IN red)-[r:R]->(b:L) RETURN count(*)"), "0");
    run("CHECKPOINT");
    reopen();
    EXPECT_EQ(scalar("MATCH (a:L IN blue)-[r:R IN blue]->(b:L IN blue) RETURN r.value"), "7");
}

TEST_F(NamespacePersistenceTest, NamedCopyRejectsExtensionIndexesBeforeWriting) {
    run("CREATE NAMESPACE red");
    run("CREATE NODE TABLE P(id INT64 PRIMARY KEY)");
    const auto filePath = directory / "nodes.csv";
    {
        std::ofstream file(filePath);
        file << "id\n1\n";
    }
    run("BEGIN TRANSACTION");
    auto& context = *connection->getClientContext();
    auto* catalog = riag::catalog::Catalog::Get(context);
    auto* transaction = riag::transaction::Transaction::Get(context);
    const auto tableID = catalog->getTableCatalogEntry(transaction, "P")->getTableID();
    // Exercise the catalog boundary without downloading/loading an extension.
    catalog->createIndex(transaction,
        std::make_unique<riag::catalog::IndexCatalogEntry>("VECTOR", tableID, "extension_index",
            std::vector<riag::common::property_id_t>{0},
            std::make_unique<riag::catalog::BuiltinIndexAuxInfo>()));
    auto prepared =
        connection->prepare("COPY P IN red FROM '" + filePath.generic_string() + "' (HEADER=true)");
    ASSERT_FALSE(prepared->isSuccess());
    EXPECT_NE(prepared->getErrorMessage().find("Named namespace COPY is not supported"),
        std::string::npos)
        << prepared->getErrorMessage();
    // A preparation error rolls back the manual transaction and its mock metadata.
    EXPECT_EQ(scalar("MATCH (n:P) RETURN count(*)"), "0");
}

TEST_F(NamespacePersistenceTest, FailedLocalCopyRollsBackMembershipAndIndexEntries) {
    run("CREATE NAMESPACE red");
    run("CREATE NAMESPACE blue");
    run("CREATE NODE TABLE L(id STRING LOCAL PRIMARY KEY)");
    run("CREATE (:L {id:'existing'} IN red), (:L {id:'new'} IN blue)");
    const auto filePath = directory / "duplicate.csv";
    {
        std::ofstream file(filePath);
        file << "id\nnew\nnew\n";
    }
    fails("COPY L IN red FROM '" + filePath.generic_string() + "' (HEADER=true)");
    EXPECT_EQ(scalar("MATCH (n:L) RETURN count(*)"), "2");
    EXPECT_EQ(scalar("MATCH (n:L {id:'existing'} IN red) RETURN count(*)"), "1");
    EXPECT_EQ(scalar("MATCH (n:L {id:'new'} IN blue) RETURN count(*)"), "1");
    run("CREATE (:L {id:'new'} IN red)");
    EXPECT_EQ(scalar("MATCH (n:L {id:'new'}) RETURN count(*)"), "2");
    run("CHECKPOINT");
    reopen();
    EXPECT_EQ(scalar("MATCH (n:L {id:'new'}) RETURN count(*)"), "2");
}

TEST_F(NamespacePersistenceTest, LogicalExportImportPreservesMembershipAndPolicies) {
    run("CREATE NAMESPACE red");
    run("CREATE NAMESPACE blue");
    run("CREATE NODE TABLE L IN red, blue (id INT64 LOCAL PRIMARY KEY, name STRING)");
    run("CREATE REL TABLE R(FROM L TO L, value INT64)");
    run("CREATE (:L {id:1, name:'r'} IN red), (:L {id:1, name:'b'} IN blue)");
    run("MATCH (a:L IN red), (b:L IN blue) CREATE (a)-[:R {value:7} IN GLOBAL]->(b)");
    for (const auto* format : {"csv", "parquet"}) {
        const auto exportPath = directory / (std::string("export_") + format);
        const auto relocatedPath = directory / (std::string("relocated export ") + format);
        run("EXPORT DATABASE '" + exportPath.generic_string() + "' (FORMAT='" + format + "')");
        std::filesystem::rename(exportPath, relocatedPath);
        connection.reset();
        database.reset();
        SystemConfig config;
        config.bufferPoolSize = 64 * 1024 * 1024;
        database = std::make_unique<Database>(
            (directory / (std::string("imported_") + format)).string(), config);
        connection = std::make_unique<Connection>(database.get());
        run("IMPORT DATABASE '" + relocatedPath.generic_string() + "'");
        EXPECT_EQ(scalar("MATCH (n:L {id:1}) RETURN count(*)"), "2");
        EXPECT_EQ(scalar("MATCH (a:L IN red)-[r:R IN GLOBAL]->(b:L IN blue) RETURN r.value"), "7");
        fails("CREATE (:L {id:2})");
        fails("CREATE (:L {id:1} IN red)");
    }
}

TEST_F(NamespacePersistenceTest, RelationshipCopyAndPendingCreatesKeepIndependentMemberships) {
    run("CREATE NAMESPACE red");
    run("CREATE NAMESPACE blue");
    run("CREATE NODE TABLE L(id INT64 LOCAL PRIMARY KEY)");
    run("CREATE REL TABLE R(FROM L TO L)");
    run("CREATE (:L {id:1} IN red), (:L {id:2} IN red), (:L {id:1} IN blue), (:L {id:2} IN blue)");
    const auto filePath = directory / "edges.csv";
    {
        std::ofstream file(filePath);
        file << "from,to\n1,2\n";
    }
    run("BEGIN TRANSACTION");
    run("MATCH (a:L {id:1} IN red), (b:L {id:2} IN red) CREATE (a)-[:R IN red]->(b)");
    run("COPY R IN blue FROM '" + filePath.generic_string() + "' (HEADER=true)");
    EXPECT_EQ(scalar("MATCH ()-[r:R IN red]->() RETURN count(*)"), "1");
    run("COMMIT");
    EXPECT_EQ(scalar("MATCH (a:L IN red)-[r:R IN red]->(b:L IN red) RETURN count(*)"), "1");
    EXPECT_EQ(scalar("MATCH (a:L IN blue)-[r:R IN blue]->(b:L IN blue) RETURN count(*)"), "1");
    run("CHECKPOINT");
    reopen();
    EXPECT_EQ(scalar("MATCH (a:L IN red)-[r:R IN red]->(b:L IN red) RETURN count(*)"), "1");
    EXPECT_EQ(scalar("MATCH (a:L IN blue)-[r:R IN blue]->(b:L IN blue) RETURN count(*)"), "1");
}

TEST_F(NamespaceMultiWriteTest, RenameRequiresTheOnlyActiveWriter) {
    Connection other(database.get());
    run("BEGIN TRANSACTION");
    run("CREATE (:P {id:1} IN red)");
    auto rename = other.query("ALTER NAMESPACE red RENAME TO crimson");
    EXPECT_FALSE(rename->isSuccess());
    run("COMMIT");
    rename = other.query("ALTER NAMESPACE red RENAME TO crimson");
    ASSERT_TRUE(rename->isSuccess()) << rename->getErrorMessage();
    EXPECT_EQ(scalar("MATCH (n:P) RETURN namespace(n)"), "crimson");
}

TEST_F(NamespacePersistenceTest, RenameSurvivesWalReplayAndCheckpoint) {
    run("CREATE NAMESPACE red");
    run("CREATE NAMESPACE blue");
    run("CREATE NODE TABLE L IN red, blue (id INT64 LOCAL PRIMARY KEY)");
    run("CREATE REL TABLE E(FROM L TO L)");
    run("CREATE (:L {id:1} IN red), (:L {id:1} IN blue)");
    run("MATCH (a:L IN red), (b:L IN blue) CREATE (a)-[:E IN red]->(b)");
    const auto redID = scalar("CALL show_namespaces() WHERE name = 'red' RETURN id");
    run("ALTER NAMESPACE red RENAME TO crimson");
    run("CREATE NAMESPACE red");
    const auto newRedID = scalar("CALL show_namespaces() WHERE name = 'red' RETURN id");
    auto check = [&]() {
        EXPECT_EQ(scalar("CALL show_namespaces() WHERE name = 'crimson' RETURN id"), redID);
        EXPECT_EQ(scalar("CALL show_namespaces() WHERE name = 'red' RETURN id"), newRedID);
        EXPECT_EQ(scalar("MATCH (n:L IN crimson) RETURN count(*)"), "1");
        EXPECT_EQ(scalar("MATCH (n:L IN red) RETURN count(*)"), "0");
        EXPECT_EQ(scalar("MATCH (a:L)-[e:E]->(b:L) RETURN namespace(a) + '/' + namespace(e) + "
                         "'/' + namespace(b)"),
            "crimson/crimson/blue");
        EXPECT_EQ(scalar("CALL namespace_info('L') RETURN allowed_namespaces"),
            "`crimson`, `blue`");
        fails("CREATE (:L {id:1} IN crimson)");
    };
    check();
    // forceCheckpointOnClose is off: reopening replays the rename from the WAL.
    reopen();
    check();
    run("CHECKPOINT");
    reopen();
    check();
    // A rename only in the WAL after a checkpoint, and one rolled back.
    run("ALTER NAMESPACE crimson RENAME TO scarlet");
    run("BEGIN TRANSACTION");
    run("ALTER NAMESPACE blue RENAME TO navy");
    run("ROLLBACK");
    reopen();
    EXPECT_EQ(scalar("CALL show_namespaces() WHERE name = 'scarlet' RETURN id"), redID);
    EXPECT_EQ(scalar("MATCH (a:L IN scarlet)-[e:E IN scarlet]->(b:L IN blue) RETURN count(*)"),
        "1");
    fails("MATCH (n:L IN navy) RETURN n", "Namespace navy does not exist.");
    // Identity allocation continues above every ID, renamed or not.
    run("CREATE NAMESPACE green");
    EXPECT_GT(std::stoull(scalar("CALL show_namespaces() WHERE name = 'green' RETURN id")),
        std::stoull(newRedID));
}

TEST_F(NamespacePersistenceTest, RenameInAGraphCatalogReopens) {
    run("CREATE GRAPH alpha");
    run("USE GRAPH alpha");
    run("CREATE NAMESPACE red");
    run("CREATE NODE TABLE P(id INT64 LOCAL PRIMARY KEY)");
    run("CREATE (:P {id:1} IN red), (:P {id:1})");
    run("ALTER NAMESPACE red RENAME TO crimson");
    run("USE GRAPH main");
    for (auto checkpoint = 0; checkpoint < 2; ++checkpoint) {
        if (checkpoint) {
            run("USE GRAPH alpha");
            run("CHECKPOINT");
            run("USE GRAPH main");
        }
        reopen();
        run("USE GRAPH alpha");
        EXPECT_EQ(scalar("MATCH (n:P {id:1} IN crimson) RETURN namespace(n)"), "crimson");
        fails("MATCH (n:P IN red) RETURN n", "Namespace red does not exist.");
        EXPECT_EQ(scalar("MATCH (n:P {id:1}) RETURN count(*)"), "2");
        run("USE GRAPH main");
    }
}

TEST_F(NamespacePersistenceTest, RenameIsRejectedInAReadOnlyDatabase) {
    run("CREATE NAMESPACE red");
    run("CHECKPOINT");
    connection.reset();
    database.reset();
    SystemConfig config;
    config.bufferPoolSize = 64 * 1024 * 1024;
    config.readOnly = true;
    database = std::make_unique<Database>((directory / "database").string(), config);
    connection = std::make_unique<Connection>(database.get());
    fails("ALTER NAMESPACE red RENAME TO crimson");
    EXPECT_EQ(scalar("CALL show_namespaces() WHERE name = 'red' RETURN count(*)"), "1");
}

// The rename changes one catalog entry. Its WAL footprint is the same whether the namespace
// has no members or many: no membership group, table policy, row, column or index is written,
// and the data file is untouched.
TEST_F(NamespacePersistenceTest, RenameCostIsIndependentOfMemberCount) {
    constexpr auto members = 100000;
    run("CREATE NAMESPACE big");
    run("CREATE NAMESPACE nil");
    run("CREATE NAMESPACE pad");
    run("CREATE NODE TABLE L IN GLOBAL, big, nil (id INT64 LOCAL PRIMARY KEY, v INT64)");
    run("CREATE REL TABLE E IN big (FROM L TO L)");
    // Pairs of member nodes joined by a member edge, without a MATCH: members / 2 edges.
    for (auto start = 1; start <= members / 2; start += 10000) {
        const auto end = std::min(start + 9999, members / 2);
        run("UNWIND range(" + std::to_string(start) + ", " + std::to_string(end) +
            ") AS i CREATE (:L {id:i, v:i} IN big)-[:E IN big]->(:L {id:i + " +
            std::to_string(members / 2) + ", v:i + " + std::to_string(members / 2) + "} IN big)");
    }
    run("CHECKPOINT");
    const auto walPath = directory / "database.wal";
    const auto dataPath = directory / "database";
    auto size = [](const std::filesystem::path& path) -> uintmax_t {
        return std::filesystem::exists(path) ? std::filesystem::file_size(path) : 0;
    };
    const auto dataSize = size(dataPath);
    auto walGrowth = [&](const std::string& query, double& milliseconds) {
        const auto before = size(walPath);
        const auto start = std::chrono::steady_clock::now();
        run(query);
        milliseconds =
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start)
                .count();
        return size(walPath) - before;
    };
    double emptyTime = 0;
    double membersTime = 0;
    // The first record after a checkpoint also writes the WAL header.
    walGrowth("ALTER NAMESPACE pad RENAME TO wad", emptyTime);
    // Equal name lengths, so both catalog entries serialize to the same number of bytes.
    const auto emptyGrowth = walGrowth("ALTER NAMESPACE nil RENAME TO zip", emptyTime);
    const auto membersGrowth = walGrowth("ALTER NAMESPACE big RENAME TO top", membersTime);
    EXPECT_GT(emptyGrowth, 0u);
    EXPECT_EQ(membersGrowth, emptyGrowth);
    EXPECT_LT(membersGrowth, 4096u);
    EXPECT_EQ(size(dataPath), dataSize);
    std::cout << "[ RENAME   ] WAL bytes: empty=" << emptyGrowth << " members=" << membersGrowth
              << "; ms: empty=" << emptyTime << " members=" << membersTime << std::endl;
    EXPECT_EQ(scalar("MATCH (n:L IN top) RETURN count(*)"), std::to_string(members));
    EXPECT_EQ(scalar("MATCH (:L IN top)-[e:E IN top]->(:L IN top) RETURN count(*)"),
        std::to_string(members / 2));
    EXPECT_EQ(scalar("MATCH (n:L {id:" + std::to_string(members) + "} IN top) RETURN n.v"),
        std::to_string(members));
    fails("CREATE (:L {id:1} IN top)");
    reopen();
    EXPECT_EQ(scalar("MATCH (n:L IN top) RETURN count(*)"), std::to_string(members));
    EXPECT_EQ(scalar("MATCH (n:L {id:1}) RETURN namespace(n)"), "top");
}

#if GTEST_HAS_DEATH_TEST
TEST_F(NamespacePersistenceTest, CommittedWalRecoversWithoutCheckpoint) {
    connection.reset();
    database.reset();
    const auto path = (directory / "wal_database").string();
    EXPECT_EXIT(([&]() {
        SystemConfig config;
        config.bufferPoolSize = 64 * 1024 * 1024;
        config.maxNumThreads = 2;
        config.autoCheckpoint = false;
        config.forceCheckpointOnClose = false;
        Database childDatabase(path, config);
        Connection child(&childDatabase);
        for (const auto* statement :
            {"CREATE NAMESPACE red", "CREATE NAMESPACE blue",
                "CREATE NODE TABLE L(id INT64 LOCAL PRIMARY KEY)",
                "CREATE REL TABLE R(FROM L TO L)", "CREATE (:L {id:1} IN red), (:L {id:1} IN blue)",
                "MATCH (a:L IN red), (b:L IN blue) CREATE (a)-[:R IN red]->(b)",
                "MATCH ()-[r:R]->() SET r IN blue"}) {
            auto result = child.query(statement);
            if (!result->isSuccess()) {
                std::cerr << result->getErrorMessage();
                std::_Exit(2);
            }
        }
        std::_Exit(0);
    }()),
        ::testing::ExitedWithCode(0), "");
    SystemConfig config;
    config.bufferPoolSize = 64 * 1024 * 1024;
    config.throwOnWalReplayFailure = true;
    database = std::make_unique<Database>(path, config);
    connection = std::make_unique<Connection>(database.get());
    EXPECT_EQ(scalar("MATCH (n:L {id:1}) RETURN count(*)"), "2");
    EXPECT_EQ(scalar("MATCH (a:L IN red)-[r:R IN blue]->(b:L IN blue) RETURN count(*)"), "1");
    fails("CREATE (:L {id:1} IN red)");
}

TEST_F(NamespacePersistenceTest, RenameRecoversFromWalAfterCrash) {
    connection.reset();
    database.reset();
    const auto path = (directory / "wal_rename_database").string();
    EXPECT_EXIT(([&]() {
        SystemConfig config;
        config.bufferPoolSize = 64 * 1024 * 1024;
        config.maxNumThreads = 2;
        config.autoCheckpoint = false;
        config.forceCheckpointOnClose = false;
        Database childDatabase(path, config);
        Connection child(&childDatabase);
        for (const auto* statement : {"CREATE NAMESPACE red", "CREATE NAMESPACE gone",
                 "CREATE NODE TABLE L IN red (id INT64 LOCAL PRIMARY KEY)",
                 "CREATE (:L {id:1} IN red)", "CHECKPOINT", "DROP NAMESPACE gone",
                 "ALTER NAMESPACE red RENAME TO gone", "CREATE NAMESPACE red",
                 "ALTER TABLE L ADD TO NAMESPACE red", "CREATE (:L {id:1} IN red)",
                 "BEGIN TRANSACTION", "ALTER NAMESPACE red RENAME TO pending"}) {
            auto result = child.query(statement);
            if (!result->isSuccess()) {
                std::cerr << statement << ": " << result->getErrorMessage();
                std::_Exit(2);
            }
        }
        // Exit without committing the last rename, closing, or checkpointing.
        std::_Exit(0);
    }()),
        ::testing::ExitedWithCode(0), "");
    SystemConfig config;
    config.bufferPoolSize = 64 * 1024 * 1024;
    config.throwOnWalReplayFailure = true;
    database = std::make_unique<Database>(path, config);
    connection = std::make_unique<Connection>(database.get());
    EXPECT_EQ(scalar("CALL show_namespaces() RETURN count(*)"), "3");
    fails("MATCH (n:L IN pending) RETURN n", "Namespace pending does not exist.");
    EXPECT_EQ(scalar("MATCH (n:L {id:1} IN gone) RETURN count(*)"), "1");
    EXPECT_EQ(scalar("MATCH (n:L {id:1} IN red) RETURN count(*)"), "1");
    EXPECT_EQ(scalar("MATCH (n:L {id:1}) RETURN count(*)"), "2");
    // The recovered table policy keeps both identities under their current names.
    EXPECT_EQ(scalar("CALL namespace_info('L') RETURN allowed_namespaces"), "`gone`, `red`");
    fails("CREATE (:L {id:1} IN gone)");
}
#endif

#ifndef __SINGLE_THREADED__
// Namespaces are optional, so DDL on another connection must not make reads fail, whether they
// name a namespace or not. A plan bound before an ALTER commits is rebound by the engine when the
// statement starts, not handed back to the caller as a retry error. That holds for ad-hoc queries,
// which bind in the transaction they run in, and for prepared statements, whose plan is rebound in
// it: either way the rebound plan is current, however often the ALTERs land.
TEST_F(NamespaceExecutionTest, ReadsRebindWhileAnotherConnectionAltersTheTable) {
    run("CREATE (:P {id:1} IN red), (:P {id:2} IN blue), (:P {id:3})");
    std::atomic<bool> stop{false};
    std::atomic<bool> failed{false};
    std::atomic<uint64_t> reads{0};
    std::atomic<uint64_t> running{0};
    std::mutex failureMtx;
    std::string failure;
    auto reader = [&](std::string query, std::string expected, bool prepare) {
        Connection readConnection(database.get());
        auto prepared = prepare ? readConnection.prepare(query) : nullptr;
        for (auto first = true; !stop.load(); first = false) {
            auto result =
                prepare ? readConnection.execute(prepared.get()) : readConnection.query(query);
            std::string error;
            if (!result->isSuccess()) {
                error = query + ": " + result->getErrorMessage();
            } else if (auto value = result->getNext()->getValue(0)->toString(); value != expected) {
                error = query + ": read " + value;
            }
            if (!error.empty()) {
                std::lock_guard guard(failureMtx);
                failure = failure.empty() ? error : failure;
                failed = true;
                return;
            }
            reads++;
            if (first) {
                running++;
            }
        }
    };
    std::vector<std::thread> readers;
    for (auto prepare : {false, true}) {
        readers.emplace_back(reader, "MATCH (n:P) RETURN count(*)", "3", prepare);
        readers.emplace_back(reader, "MATCH (n:P IN red) RETURN count(*)", "1", prepare);
    }
    // The ALTERs start once every reader has finished a read, so they overlap the reads however
    // the threads are scheduled; on a loaded machine the writer could otherwise run all of them
    // before a reader starts.
    while (running.load() < readers.size() && !failed.load()) {
        std::this_thread::yield();
    }
    for (auto round = 0; round < 50 && !failed.load(); round++) {
        run("ALTER TABLE P ADD q" + std::to_string(round) + " INT64");
    }
    stop = true;
    for (auto& thread : readers) {
        thread.join();
    }
    EXPECT_GE(reads.load(), readers.size());
    std::lock_guard guard(failureMtx);
    EXPECT_TRUE(failure.empty()) << failure;
}
#endif

// namespace(x) = $p and namespace(x) IN $list (#198) are planned like an inline selector: the
// node scan reads only the namespaces the parameter names, and the filter compares numeric IDs.
// The names arrive with each execution, so one prepared plan must serve every value.
class NamespaceParameterPredicateTest : public NamespaceExecutionTest {
protected:
    void SetUp() override {
        NamespaceExecutionTest::SetUp();
        run("CREATE NAMESPACE `Mixed Case`");
        run("CREATE (:P {id:0, name:'g'}), (:P {id:1, name:'r1'} IN red), "
            "(:P {id:2, name:'r2'} IN red), (:P {id:3, name:'b'} IN blue), "
            "(:P {id:4, name:'m'} IN `Mixed Case`)");
        run("MATCH (a:P {id:1}), (b:P {id:3}) CREATE (a)-[:R IN blue]->(b)");
        run("MATCH (a:P {id:2}), (b:P {id:0}) CREATE (a)-[:R IN red]->(b)");
        run("MATCH (a:P {id:0}), (b:P {id:1}) CREATE (a)-[:R]->(b)");
    }
    static std::unique_ptr<riag::common::Value> names(std::vector<const char*> values) {
        std::vector<std::unique_ptr<riag::common::Value>> children;
        for (const auto* value : values) {
            children.push_back(
                value ? std::make_unique<riag::common::Value>(std::string(value)) :
                        std::make_unique<riag::common::Value>(riag::common::Value::createNullValue(
                            riag::common::LogicalType::STRING())));
        }
        return std::make_unique<riag::common::Value>(
            riag::common::LogicalType::LIST(riag::common::LogicalType::STRING()),
            std::move(children));
    }
    static std::unique_ptr<riag::common::Value> name(const char* value) {
        return value ? std::make_unique<riag::common::Value>(std::string(value)) :
                       std::make_unique<riag::common::Value>(riag::common::Value::createNullValue(
                           riag::common::LogicalType::STRING()));
    }
    // All rows, columns joined by '|', rows by ',' in result order.
    std::string rows(PreparedStatement* statement, std::unique_ptr<riag::common::Value> value) {
        std::unordered_map<std::string, std::unique_ptr<riag::common::Value>> parameters;
        parameters.emplace("p", std::move(value));
        auto result = connection->executeWithParams(statement, std::move(parameters));
        if (!result->isSuccess()) {
            ADD_FAILURE() << result->getErrorMessage();
            return "<error>";
        }
        std::string text;
        while (result->hasNext()) {
            auto row = result->getNext();
            text += text.empty() ? "" : ",";
            for (auto i = 0u; i < row->len(); ++i) {
                text += (i ? "|" : "") + row->getValue(i)->toString();
            }
        }
        return text;
    }
    std::unique_ptr<PreparedStatement> prepare(const std::string& query) {
        auto statement = connection->prepare(query);
        EXPECT_TRUE(statement->isSuccess()) << query << "\n" << statement->getErrorMessage();
        return statement;
    }
    // A recursive pattern's WHERE does not bind a parameter of unknown type, before #198 as
    // after, so these statements are prepared with a first value.
    std::unique_ptr<PreparedStatement> prepare(const std::string& query,
        std::unique_ptr<riag::common::Value> first) {
        std::unordered_map<std::string, std::unique_ptr<riag::common::Value>> parameters;
        parameters.emplace("p", std::move(first));
        auto statement = connection->prepareWithParams(query, std::move(parameters));
        EXPECT_TRUE(statement->isSuccess()) << query << "\n" << statement->getErrorMessage();
        return statement;
    }
};

TEST_F(NamespaceParameterPredicateTest, OnePlanServesEveryName) {
    auto statement = prepare("MATCH (n:P) WHERE namespace(n) = $p RETURN n.name ORDER BY n.name");
    EXPECT_EQ(rows(statement.get(), name("red")), "r1,r2");
    EXPECT_EQ(rows(statement.get(), name("blue")), "b");
    EXPECT_EQ(rows(statement.get(), name("Mixed Case")), "m");
    // Namespace names are compared exactly, as the string comparison compares them; an unknown
    // name selects nothing here, where a selector would report it.
    EXPECT_EQ(rows(statement.get(), name("RED")), "");
    EXPECT_EQ(rows(statement.get(), name("mixed case")), "");
    // Global elements have no namespace name: namespace(n) is NULL and never equal.
    EXPECT_EQ(rows(statement.get(), name("GLOBAL")), "");
    EXPECT_EQ(rows(statement.get(), name("nope")), "");
    EXPECT_EQ(rows(statement.get(), name("")), "");
    EXPECT_EQ(rows(statement.get(), name(nullptr)), "");
    EXPECT_EQ(rows(statement.get(), name("red")), "r1,r2");
    auto reversed = prepare("MATCH (n:P) WHERE $p = namespace(n) RETURN n.name ORDER BY n.name");
    EXPECT_EQ(rows(reversed.get(), name("blue")), "b");
    EXPECT_EQ(rows(reversed.get(), name("red")), "r1,r2");
}

TEST_F(NamespaceParameterPredicateTest, ListsWithDuplicatesNullsAndUnknownNames) {
    auto statement = prepare("MATCH (n:P) WHERE namespace(n) IN $p RETURN n.name ORDER BY n.name");
    EXPECT_EQ(rows(statement.get(), names({"red", "blue"})), "b,r1,r2");
    EXPECT_EQ(rows(statement.get(), names({"red", "red"})), "r1,r2");
    EXPECT_EQ(rows(statement.get(), names({"nope", "blue", nullptr})), "b");
    EXPECT_EQ(rows(statement.get(), names({})), "");
    EXPECT_EQ(rows(statement.get(), names({nullptr})), "");
    EXPECT_EQ(rows(statement.get(),
                  std::make_unique<riag::common::Value>(riag::common::Value::createNullValue(
                      riag::common::LogicalType::LIST(riag::common::LogicalType::STRING())))),
        "");
    EXPECT_EQ(rows(statement.get(), names({"Mixed Case", "RED"})), "m");
}

TEST_F(NamespaceParameterPredicateTest, ScanPrunesByTheParameterAndKeepsTheFilter) {
    auto explain = prepare("EXPLAIN MATCH (n:P) WHERE namespace(n) = $p RETURN count(*)");
    const auto plan = rows(explain.get(), name("red"));
    EXPECT_NE(plan.find("namespace names: $p"), std::string::npos) << plan;
    EXPECT_NE(plan.find("NAMESPACE_MATCH(n._ID)"), std::string::npos) << plan;
    // OR does not restrict the scan: global row 0 qualifies through the other disjunct.
    auto disjunction = prepare("EXPLAIN MATCH (n:P) WHERE namespace(n) = $p OR n.id = 0 RETURN "
                               "count(*)");
    EXPECT_EQ(rows(disjunction.get(), name("red")).find("namespace names"), std::string::npos);
    auto either = prepare("MATCH (n:P) WHERE namespace(n) = $p OR n.id = 0 RETURN n.name ORDER BY "
                          "n.name");
    EXPECT_EQ(rows(either.get(), name("red")), "g,r1,r2");
    EXPECT_EQ(rows(either.get(), name("nope")), "g");
    // An inline selector and the parameter intersect.
    auto both = prepare("MATCH (n:P IN red, `Mixed Case`) WHERE namespace(n) IN $p AND n.id > 1 "
                        "RETURN n.name ORDER BY n.name");
    EXPECT_EQ(rows(both.get(), names({"red", "blue", "Mixed Case"})), "m,r2");
    EXPECT_EQ(rows(both.get(), names({"blue"})), "");
    // A projected namespace() without its element in scope keeps the plain comparison.
    auto projected = prepare("MATCH (n:P) WITH namespace(n) AS ns WHERE ns = $p RETURN count(*)");
    EXPECT_EQ(rows(projected.get(), name("red")), "2");
    // Outside a filter, NULL stays NULL.
    auto value = prepare("MATCH (n:P) RETURN n.id, namespace(n) = $p ORDER BY n.id");
    EXPECT_EQ(rows(value.get(), name("red")), "0|,1|True,2|True,3|False,4|False");
}

TEST_F(NamespaceParameterPredicateTest, RelationshipsAndVariableLengthPaths) {
    auto edges =
        prepare("MATCH (a:P)-[r:R]->(b:P) WHERE namespace(r) = $p RETURN a.id, b.id ORDER BY a.id");
    EXPECT_EQ(rows(edges.get(), name("blue")), "1|3");
    EXPECT_EQ(rows(edges.get(), name("red")), "2|0");
    EXPECT_EQ(rows(edges.get(), name(nullptr)), "");
    auto endpoints = prepare("MATCH (a:P)<-[r:R]-(b:P) WHERE namespace(b) IN $p RETURN a.id, b.id "
                             "ORDER BY b.id");
    EXPECT_EQ(rows(endpoints.get(), names({"red"})), "3|1,0|2");
    auto paths = prepare("MATCH (a:P)-[r:R*1..3 (e, m | WHERE namespace(e) IN $p)]->(b:P) RETURN "
                         "a.id, b.id ORDER BY a.id, b.id",
        names({"blue"}));
    EXPECT_EQ(rows(paths.get(), names({"red", "blue"})), "1|3,2|0");
    EXPECT_EQ(rows(paths.get(), names({"red"})), "2|0");
    auto viaNodes = prepare("MATCH (a:P)-[r:R*1..3 (e, m | WHERE namespace(m) = $p)]->(b:P) "
                            "RETURN a.id, b.id ORDER BY a.id, b.id",
        name("blue"));
    // The predicate restricts the intermediate nodes: 0->1->3 passes red node 1, 2->0->1 fails.
    EXPECT_EQ(rows(viaNodes.get(), name("red")), "0|1,0|3,1|3,2|0");
}

TEST_F(NamespaceParameterPredicateTest, NamesResolveInTheExecutingTransaction) {
    auto statement = prepare("MATCH (n:P) WHERE namespace(n) IN $p RETURN n.name ORDER BY n.name");
    run("BEGIN TRANSACTION");
    run("CREATE NAMESPACE tx");
    run("CREATE (:P {id:5, name:'t'} IN tx)");
    run("MATCH (n:P {id:1}) SET n IN tx");
    EXPECT_EQ(rows(statement.get(), names({"tx", "red"})), "r1,r2,t");
    EXPECT_EQ(rows(statement.get(), names({"tx"})), "r1,t");
    run("ROLLBACK");
    EXPECT_EQ(rows(statement.get(), names({"tx", "red"})), "r1,r2");
}

TEST_F(NamespaceParameterPredicateTest, OptimizerOffGivesTheSameRows) {
    const std::vector<std::string> queries{
        "MATCH (n:P) WHERE namespace(n) IN $p RETURN n.id ORDER BY n.id",
        "MATCH (n) WHERE namespace(n) IN $p AND n.id < 4 RETURN n.id ORDER BY n.id",
        "MATCH (a:P)-[r:R]-(b:P) WHERE namespace(a) IN $p AND namespace(r) IN $p RETURN a.id, "
        "b.id ORDER BY a.id, b.id",
        "MATCH (n:P) WHERE NOT namespace(n) IN $p RETURN n.id ORDER BY n.id",
    };
    const std::vector<std::vector<const char*>> values{{"red"}, {"blue", "red"}, {}, {nullptr},
        {"RED", "Mixed Case"}};
    for (const auto& query : queries) {
        auto pruned = prepare(query);
        std::vector<std::string> expected;
        run("CALL enable_plan_optimizer=false");
        auto plain = prepare(query);
        for (const auto& value : values) {
            expected.push_back(rows(plain.get(), names(value)));
        }
        run("CALL enable_plan_optimizer=true");
        for (auto i = 0u; i < values.size(); ++i) {
            EXPECT_EQ(rows(pruned.get(), names(values[i])), expected[i]) << query << " #" << i;
        }
    }
}

// A parameter is accepted wherever a namespace identifier or list is (#197): read selectors
// `IN $p` inline and after the pattern, write targets, `SET x IN $p`, CREATE/DROP NAMESPACE $p.
// Its names are identifiers, validated as written ones are at bind time but when the value
// arrives, so an unknown name is an error; read selectors resolve per execution, so one plan
// serves every value.
class NamespaceParameterSelectorTest : public NamespaceParameterPredicateTest {
protected:
    using Parameters = std::unordered_map<std::string, std::unique_ptr<riag::common::Value>>;
    static Parameters with(std::unique_ptr<riag::common::Value> p, int64_t id = -1) {
        Parameters parameters;
        parameters.emplace("p", std::move(p));
        if (id >= 0) {
            parameters.emplace("id", std::make_unique<riag::common::Value>(id));
        }
        return parameters;
    }
    // The error message of an execution that must fail.
    std::string error(PreparedStatement* statement, Parameters parameters) {
        auto result = connection->executeWithParams(statement, std::move(parameters));
        EXPECT_FALSE(result->isSuccess()) << statement->getErrorMessage();
        return result->isSuccess() ? "<success>" : result->getErrorMessage();
    }
    std::string error(PreparedStatement* statement, std::unique_ptr<riag::common::Value> value) {
        return error(statement, with(std::move(value)));
    }
    void ok(PreparedStatement* statement, Parameters parameters) {
        auto result = connection->executeWithParams(statement, std::move(parameters));
        EXPECT_TRUE(result->isSuccess()) << result->getErrorMessage();
    }
    std::string membership(int64_t id) {
        return scalar("MATCH (n:P {id:" + std::to_string(id) + "}) RETURN namespace(n)");
    }
    static std::unique_ptr<riag::common::Value> number(int64_t value) {
        return std::make_unique<riag::common::Value>(value);
    }
    static std::string join(QueryResult& result) {
        std::string text;
        while (result.hasNext()) {
            auto row = result.getNext();
            text += text.empty() ? "" : ",";
            for (auto i = 0u; i < row->len(); ++i) {
                text += (i ? "|" : "") + row->getValue(i)->toString();
            }
        }
        return text;
    }
    // All rows of a query without parameters, formatted as rows() formats them.
    std::string table(const std::string& query) {
        auto result = connection->query(query);
        EXPECT_TRUE(result->isSuccess()) << query << "\n" << result->getErrorMessage();
        return result->isSuccess() ? join(*result) : "<error>";
    }
    std::string table(PreparedStatement* statement, Parameters parameters) {
        auto result = connection->executeWithParams(statement, std::move(parameters));
        EXPECT_TRUE(result->isSuccess()) << result->getErrorMessage();
        return result->isSuccess() ? join(*result) : "<error>";
    }
};

TEST_F(NamespaceParameterSelectorTest, InlineReadSelectorServesEveryValue) {
    // Prepared without a value: the first execution binds with it.
    auto statement = prepare("MATCH (n:P IN $p) RETURN n.name ORDER BY n.name");
    EXPECT_EQ(rows(statement.get(), name("red")), "r1,r2");
    EXPECT_EQ(rows(statement.get(), name("blue")), "b");
    // Names match exactly, as a written selector matches them (#324); an unknown one is an error.
    fails("MATCH (n:P IN RED) RETURN count(*)", "Namespace RED does not exist.");
    EXPECT_EQ(rows(statement.get(), name("Mixed Case")), "m");
    EXPECT_NE(error(statement.get(), name("RED")).find("Namespace RED does not exist."),
        std::string::npos);
    EXPECT_NE(error(statement.get(), name("mixed case")).find("does not exist"), std::string::npos);
    // A value has no keyword form: the exact text GLOBAL is the global namespace, any other
    // casing a name.
    EXPECT_EQ(rows(statement.get(), name("GLOBAL")), "g");
    EXPECT_NE(error(statement.get(), name("global")).find("Namespace global does not exist."),
        std::string::npos);
    // A list where a list is allowed; duplicates collapse.
    EXPECT_EQ(rows(statement.get(), names({"red", "GLOBAL", "red"})), "g,r1,r2");
    EXPECT_EQ(rows(statement.get(), names({"Mixed Case", "blue"})), "b,m");
    EXPECT_EQ(rows(statement.get(), name("red")), "r1,r2");
}

TEST_F(NamespaceParameterSelectorTest, InvalidValuesAreErrorsWhateverTheData) {
    auto statement = prepare("MATCH (n:P IN $p) RETURN n.name ORDER BY n.name");
    EXPECT_NE(error(statement.get(), name("nope")).find("Namespace nope does not exist."),
        std::string::npos);
    EXPECT_NE(error(statement.get(), names({"red", "nope"})).find("Namespace nope does not exist."),
        std::string::npos);
    EXPECT_NE(error(statement.get(), name(nullptr)).find("is NULL. Use 'GLOBAL'"),
        std::string::npos);
    EXPECT_NE(error(statement.get(), names({"red", nullptr})).find("is NULL"), std::string::npos);
    EXPECT_NE(error(statement.get(), names({})).find("must not be empty"), std::string::npos);
    EXPECT_NE(error(statement.get(), name("")).find("empty namespace name"), std::string::npos);
    EXPECT_NE(error(statement.get(), number(1)).find("must be a STRING or STRING[], not INT64"),
        std::string::npos);
    EXPECT_EQ(rows(statement.get(), name("red")), "r1,r2");
    // No row reaches the predicate, and the name is still checked, as a written name is.
    auto none = prepare("MATCH (a:P)-[r:R IN $p]->(b:P) WHERE a.id = 99 RETURN count(*)");
    EXPECT_NE(error(none.get(), name("nope")).find("does not exist"), std::string::npos);
    run("CREATE NODE TABLE Empty(id INT64 PRIMARY KEY)");
    auto empty = prepare("MATCH (e:Empty) IN $p RETURN count(*)");
    EXPECT_NE(error(empty.get(), names({"nope"})).find("does not exist"), std::string::npos);
    EXPECT_EQ(rows(empty.get(), names({"red"})), "0");
}

TEST_F(NamespaceParameterSelectorTest, OuterSelectorReplacesTheSessionSelection) {
    auto statement = prepare("MATCH (a:P)-[r:R]->(b:P) IN $p RETURN a.id, b.id ORDER BY a.id");
    EXPECT_EQ(rows(statement.get(), names({"red", "blue"})), "1|3");
    EXPECT_EQ(rows(statement.get(), names({"red", "blue", "GLOBAL"})), "0|1,1|3,2|0");
    EXPECT_EQ(rows(statement.get(), name("red")), "");
    // Each value gives what the written selector gives.
    const std::vector<std::pair<std::string, std::vector<const char*>>> written{
        {"red, blue", {"red", "blue"}}, {"GLOBAL, red", {"GLOBAL", "red"}},
        {"GLOBAL, `Mixed Case`, blue", {"GLOBAL", "Mixed Case", "blue"}}};
    for (const auto& [text, list] : written) {
        EXPECT_EQ(rows(statement.get(), names(list)),
            table("MATCH (a:P)-[r:R]->(b:P) IN " + text + " RETURN a.id, b.id ORDER BY a.id"))
            << text;
    }
    // Inline selectors intersect the parameter base.
    auto inlined = prepare("MATCH (n:P IN red, blue) IN $p RETURN n.name ORDER BY n.name");
    EXPECT_EQ(rows(inlined.get(), names({"blue", "GLOBAL"})), "b");
    EXPECT_EQ(rows(inlined.get(), names({"GLOBAL"})), "");
    auto both = prepare("MATCH (n:P IN $p) IN red, `Mixed Case` RETURN n.name ORDER BY n.name");
    EXPECT_EQ(rows(both.get(), names({"red", "blue"})), "r1,r2");
    run("USE NAMESPACE blue");
    // An inline selector narrows the session selection; an outer one replaces it.
    auto narrow = prepare("MATCH (n:P IN $p) RETURN count(*)");
    EXPECT_EQ(rows(narrow.get(), name("red")), "0");
    auto replace = prepare("MATCH (n:P) IN $p RETURN count(*)");
    EXPECT_EQ(rows(replace.get(), name("red")), "2");
    run("USE NAMESPACE ALL NAMESPACES");
}

TEST_F(NamespaceParameterSelectorTest, ScansArePrunedAsForWrittenNames) {
    auto inlined = prepare("EXPLAIN MATCH (n:P IN $p) RETURN count(*)");
    auto plan = rows(inlined.get(), name("red"));
    EXPECT_NE(plan.find("namespace names: $p"), std::string::npos) << plan;
    EXPECT_NE(plan.find("NAMESPACE_MATCH(n._ID)"), std::string::npos) << plan;
    auto outer = prepare("EXPLAIN MATCH (n:P) IN $p RETURN count(*)");
    plan = rows(outer.get(), names({"red"}));
    EXPECT_NE(plan.find("namespace names: $p"), std::string::npos) << plan;
    // The optimizer only prunes: without it the rows are the same.
    const std::vector<std::string> queries{
        "MATCH (n:P IN $p) RETURN n.id ORDER BY n.id",
        "MATCH (n) IN $p RETURN n.id ORDER BY n.id",
        "MATCH (a:P)-[r:R IN $p]-(b:P) RETURN a.id, b.id ORDER BY a.id, b.id",
        "MATCH (a:P)-[r:R]->(b:P) IN $p RETURN a.id, b.id ORDER BY a.id, b.id",
        "OPTIONAL MATCH (n:P IN $p) WHERE n.id > 1 RETURN n.id ORDER BY n.id",
        "MATCH (a:P) WHERE EXISTS { MATCH (a)-[:R]->(:P IN $p) } RETURN a.id ORDER BY a.id",
    };
    const std::vector<std::vector<const char*>> values{{"red"}, {"blue", "red"}, {"GLOBAL"},
        {"red", "Mixed Case"}};
    for (const auto& query : queries) {
        auto pruned = prepare(query);
        std::vector<std::string> expected;
        run("CALL enable_plan_optimizer=false");
        auto plain = prepare(query);
        for (const auto& value : values) {
            expected.push_back(rows(plain.get(), names(value)));
        }
        run("CALL enable_plan_optimizer=true");
        for (auto i = 0u; i < values.size(); ++i) {
            EXPECT_EQ(rows(pruned.get(), names(values[i])), expected[i]) << query << " #" << i;
        }
    }
}

TEST_F(NamespaceParameterSelectorTest, VariableLengthPaths) {
    // Unlike a WHERE parameter in a recursive pattern, a selector parameter prepares without
    // a value.
    auto edges =
        prepare("MATCH (a:P)-[r:R*1..3 IN $p]->(b:P) RETURN a.id, b.id ORDER BY a.id, b.id");
    EXPECT_EQ(rows(edges.get(), name("blue")), "1|3");
    EXPECT_EQ(rows(edges.get(), names({"GLOBAL", "blue"})), "0|1,0|3,1|3");
    EXPECT_EQ(rows(edges.get(), name("red")), "2|0");
    // An outer base also restricts the intermediate nodes: 2->0->1 passes the global node 0.
    auto outer =
        prepare("MATCH (a:P)-[r:R*1..3]->(b:P) IN $p RETURN a.id, b.id ORDER BY a.id, b.id");
    EXPECT_EQ(rows(outer.get(), names({"red", "blue"})), "1|3");
    EXPECT_EQ(rows(outer.get(), names({"red", "blue", "GLOBAL"})),
        table("MATCH (a:P)-[r:R*1..3]->(b:P) RETURN a.id, b.id ORDER BY a.id, b.id"));
}

TEST_F(NamespaceParameterSelectorTest, NamesResolveInTheExecutingTransaction) {
    auto statement = prepare("MATCH (n:P IN $p) RETURN n.name ORDER BY n.name");
    EXPECT_NE(error(statement.get(), name("tx")).find("does not exist"), std::string::npos);
    run("BEGIN TRANSACTION");
    run("CREATE NAMESPACE tx");
    run("CREATE (:P {id:5, name:'t'} IN tx)");
    EXPECT_EQ(rows(statement.get(), names({"tx", "red"})), "r1,r2,t");
    run("ROLLBACK");
    EXPECT_NE(error(statement.get(), name("tx")).find("does not exist"), std::string::npos);
    // A dropped name is an error on the next execution, as for a statement naming it.
    run("CREATE NAMESPACE gone");
    EXPECT_EQ(rows(statement.get(), name("gone")), "");
    run("DROP NAMESPACE gone");
    EXPECT_NE(error(statement.get(), name("gone")).find("does not exist"), std::string::npos);
}

TEST_F(NamespaceParameterSelectorTest, WriteTargets) {
    auto create = prepare("CREATE (:P {id: $id, name: 'w'} IN $p)");
    ok(create.get(), with(name("red"), 10));
    ok(create.get(), with(name("GLOBAL"), 11));
    ok(create.get(), with(name("blue"), 12));
    EXPECT_EQ(membership(10), "red");
    EXPECT_EQ(membership(11), "");
    EXPECT_EQ(membership(12), "blue");
    // Names match exactly (#324), and only the exact text GLOBAL is the implicit namespace.
    EXPECT_NE(error(create.get(), with(name("BLUE"), 14)).find("Namespace BLUE does not exist."),
        std::string::npos);
    EXPECT_NE(error(create.get(), with(name("global"), 14)).find("Namespace global does not"),
        std::string::npos);
    auto outer = prepare("CREATE (:P {id: $id, name: 'o'}) IN $p");
    ok(outer.get(), with(name("blue"), 13));
    EXPECT_EQ(membership(13), "blue");
    // A write target names one namespace: a list is rejected even with one element.
    EXPECT_NE(error(create.get(), with(names({"red"}), 14)).find("must be a STRING, not"),
        std::string::npos);
    EXPECT_NE(error(create.get(), with(name("nope"), 14)).find("Namespace nope does not exist."),
        std::string::npos);
    EXPECT_NE(error(create.get(), with(name(nullptr), 14)).find("is NULL"), std::string::npos);
    EXPECT_EQ(scalar("MATCH (n:P {id:14}) RETURN count(*)"), "0");
    // Table policies apply to the value as to a written target.
    run("CREATE NODE TABLE Q IN red (id INT64 PRIMARY KEY)");
    auto policy = prepare("CREATE (:Q {id: $id} IN $p)");
    EXPECT_NE(error(policy.get(), with(name("blue"), 1)).find("not allowed for table Q"),
        std::string::npos);
    ok(policy.get(), with(name("red"), 1));
    // A bound element's selector asserts its membership.
    auto assertion = prepare("MATCH (a:P {id: $id}) CREATE (a IN $p)-[:R]->(:P {id: 30})");
    EXPECT_NE(error(assertion.get(), with(name("blue"), 1)).find("asserted namespace"),
        std::string::npos);
    ok(assertion.get(), with(name("red"), 1));
}

TEST_F(NamespaceParameterSelectorTest, MergeTargets) {
    auto merge = prepare(
        "MERGE (n:P {id: $id} IN $p) ON CREATE SET n.name = 'new' RETURN n.name, namespace(n)");
    auto result = [&](const char* target, int64_t id) {
        return table(merge.get(), with(name(target), id));
    };
    EXPECT_EQ(result("red", 1), "r1|red");
    EXPECT_EQ(result("blue", 20), "new|blue");
    EXPECT_EQ(result("blue", 20), "new|blue");
    EXPECT_EQ(membership(20), "blue");
    // The global key 1 exists in red: MERGE does not adopt it into another target.
    EXPECT_FALSE(connection->executeWithParams(merge.get(), with(name("blue"), 1))->isSuccess());
    EXPECT_EQ(membership(1), "red");
}

TEST_F(NamespaceParameterSelectorTest, Moves) {
    auto move = prepare("MATCH (n:P {id: $id}) SET n IN $p RETURN namespace(n)");
    ok(move.get(), with(name("blue"), 1));
    EXPECT_EQ(membership(1), "blue");
    ok(move.get(), with(name("GLOBAL"), 1));
    EXPECT_EQ(membership(1), "");
    EXPECT_NE(error(move.get(), with(name("Red"), 1)).find("Namespace Red does not exist."),
        std::string::npos);
    ok(move.get(), with(name("red"), 1));
    EXPECT_EQ(membership(1), "red");
    EXPECT_NE(error(move.get(), with(name("nope"), 1)).find("does not exist"), std::string::npos);
    EXPECT_NE(error(move.get(), with(names({"blue"}), 1)).find("must be a STRING"),
        std::string::npos);
    EXPECT_EQ(membership(1), "red");
    // MERGE matches in its target (global by default), so name the member's namespace.
    auto merged = prepare("MERGE (n:P {id: $id} IN blue) ON MATCH SET n IN $p");
    ok(merged.get(), with(name("blue"), 3));
    ok(merged.get(), with(name("Mixed Case"), 3));
    EXPECT_EQ(membership(3), "Mixed Case");
    // A move's destination policy is checked as for a written one.
    run("CREATE NODE TABLE Q IN red, blue (id INT64 PRIMARY KEY)");
    run("CREATE (:Q {id: 1} IN red)");
    auto policy = prepare("MATCH (q:Q) SET q IN $p");
    EXPECT_NE(error(policy.get(), name("GLOBAL")).find("not allowed for table Q"),
        std::string::npos);
    ok(policy.get(), with(name("blue")));
    EXPECT_EQ(scalar("MATCH (q:Q) RETURN namespace(q)"), "blue");
}

TEST_F(NamespaceParameterSelectorTest, DetachDeleteUsesTheParameterBase) {
    // DETACH DELETE removes the incident edges inside the binding MATCH's base scope; with
    // `IN $p` that scope is the parameter's value of each execution.
    run("MATCH (a:P {id:1}), (b:P {id:2}) CREATE (a)-[:R IN GLOBAL]->(b)");
    auto remove = prepare("MATCH (n:P {id: $id}) IN $p DETACH DELETE n");
    EXPECT_NE(error(remove.get(), with(names({"red"}), 1)).find("outside its MATCH namespace"),
        std::string::npos);
    fails("MATCH (n:P {id: 1}) IN red DETACH DELETE n", "outside its MATCH namespace");
    EXPECT_NE(error(remove.get(), with(names({"red", "blue"}), 1)).find("outside its MATCH"),
        std::string::npos);
    ok(remove.get(), with(names({"red", "blue", "GLOBAL"}), 1));
    EXPECT_EQ(scalar("MATCH (n:P {id:1}) RETURN count(*)"), "0");
}

TEST_F(NamespaceParameterSelectorTest, CreateAndDropNamespace) {
    auto create = prepare("CREATE NAMESPACE $p");
    ok(create.get(), with(name("n1")));
    ok(create.get(), with(name("n2")));
    EXPECT_NE(error(create.get(), name("n1")).find("already exists"), std::string::npos);
    // Names are case-sensitive (#324): N1 is another namespace. Only the exact text GLOBAL
    // stands for the implicit namespace; `global` is an ordinary name.
    ok(create.get(), with(name("N1")));
    EXPECT_NE(error(create.get(), name("GLOBAL")).find("implicit namespace"), std::string::npos);
    EXPECT_NE(error(create.get(), name("")).find("empty namespace name"), std::string::npos);
    ok(create.get(), with(name("global")));
    EXPECT_NE(error(create.get(), name(nullptr)).find("must not be NULL"), std::string::npos);
    EXPECT_NE(error(create.get(), names({"n3"})).find("must be a STRING, not"), std::string::npos);
    auto ifNotExists = prepare("CREATE NAMESPACE IF NOT EXISTS $p");
    ok(ifNotExists.get(), with(name("n1")));
    auto read = prepare("MATCH (n:P IN $p) RETURN count(*)");
    EXPECT_EQ(rows(read.get(), name("n2")), "0");
    auto drop = prepare("DROP NAMESPACE $p");
    ok(drop.get(), with(name("n1")));
    EXPECT_NE(error(drop.get(), name("n1")).find("does not exist"), std::string::npos);
    EXPECT_EQ(rows(read.get(), name("N1")), "0");
    ok(drop.get(), with(name("N1")));
    ok(drop.get(), with(name("global")));
    EXPECT_NE(error(drop.get(), name("GLOBAL")).find("implicit namespace"), std::string::npos);
    error(drop.get(), name("red")); // It has members.
    auto ifExists = prepare("DROP NAMESPACE IF EXISTS $p");
    ok(ifExists.get(), with(name("n1")));
    ok(ifExists.get(), with(name("n2")));
    EXPECT_NE(error(read.get(), name("n2")).find("does not exist"), std::string::npos);
    // Through Connection::query the parameters are bound at prepare.
    auto result =
        connection->execute(create.get(), std::make_pair(std::string("p"), std::string("n4")));
    EXPECT_TRUE(result->isSuccess()) << result->getErrorMessage();
    EXPECT_EQ(rows(read.get(), name("n4")), "0");
}

TEST_F(NamespaceParameterSelectorTest, PreparedWithAFirstValueAndUnsupportedPlaces) {
    auto statement = prepare("MATCH (n:P IN $p) RETURN n.name ORDER BY n.name", name("red"));
    EXPECT_EQ(rows(statement.get(), name("blue")), "b");
    EXPECT_EQ(rows(statement.get(), name("red")), "r1,r2");
    auto write = prepare("CREATE (:P {id: $id, name: 'w'} IN $p)", name("red"));
    ok(write.get(), with(name("blue"), 40));
    EXPECT_EQ(membership(40), "blue");
    // Run without the parameter (a query, not an execution of a prepared statement), a
    // selector parameter is an error rather than an unset target.
    for (const auto* query : {"MATCH (n:P IN $p) RETURN count(*)", "MATCH (n:P) IN $p RETURN n",
             "CREATE (:P {id: 41} IN $p)", "CREATE (:P {id: 41}) IN $p",
             "MATCH (n:P {id: 1}) SET n IN $p", "MATCH (n:P {id: 1}) IN $p DETACH DELETE n",
             "CREATE NAMESPACE $p", "DROP NAMESPACE IF EXISTS $p"}) {
        fails(query, "Namespace parameter $p has no value.");
    }
    EXPECT_EQ(scalar("MATCH (n:P) WHERE n.id = 41 RETURN count(*)"), "0");
    EXPECT_EQ(membership(1), "red");
    // Table policies and COPY name their namespaces in the statement.
    for (const auto* query : {"CREATE NODE TABLE Q IN $p (id INT64 PRIMARY KEY)",
             "CREATE REL TABLE S IN $p (FROM P TO P)", "COPY P IN $p FROM 'none.csv'"}) {
        auto ddl = connection->prepare(query);
        auto failed = ddl->isSuccess() ?
                          connection->executeWithParams(ddl.get(), with(name("red")))->toString() :
                          ddl->getErrorMessage();
        EXPECT_NE(failed.find("not supported"), std::string::npos) << query << "\n" << failed;
    }
}
// A MATCH by LOCAL primary key against a value of an earlier clause is a lookup in the namespace
// index, as it is for a global key, not a scan of the table per earlier row (RiaGraphDev#318). A
// LOCAL key is unique in one namespace only: the lookup returns the one row of a selected
// namespace, and one row per namespace when several are selected or none is.
TEST_F(NamespaceParameterSelectorTest, LocalKeyLookupAfterAnEarlierClause) {
    run("CREATE NODE TABLE L(id INT64 LOCAL PRIMARY KEY, v STRING)");
    run("UNWIND range(1, 6) AS i CREATE (:L {id: i, v: 'g' + cast(i, 'STRING')})");
    run("UNWIND range(2, 7) AS i CREATE (:L {id: i, v: 'r' + cast(i, 'STRING')} IN red)");
    run("UNWIND [1, 3, 5] AS i CREATE (:L {id: i, v: 'b' + cast(i, 'STRING')} IN blue)");
    auto lookups = [&](const std::string& query) {
        const auto plan = table("EXPLAIN " + query);
        size_t count = 0;
        for (auto pos = plan.find("QUERY_PRIMARY_KEY_LOOKUP"); pos != std::string::npos;
             pos = plan.find("QUERY_PRIMARY_KEY_LOOKUP", pos + 1)) {
            ++count;
        }
        EXPECT_EQ(plan.find("SCAN_NODE_TABLE"), std::string::npos) << query << "\n" << plan;
        return count;
    };
    // One namespace, written in the pattern: the reported shape, one key through an expression.
    const std::string reported = "UNWIND range(0, 8) AS i MATCH (a:L {id: i} IN red), "
                                 "(b:L {id: i + 1} IN red) RETURN a.v, b.v ORDER BY i";
    EXPECT_EQ(lookups(reported), 2u);
    EXPECT_EQ(table(reported), "r2|r3,r3|r4,r4|r5,r5|r6,r6|r7");
    EXPECT_EQ(table("UNWIND [3, 3, NULL, 9] AS i MATCH (a:L {id: i} IN blue) RETURN i, a.v"),
        "3|b3,3|b3");
    EXPECT_EQ(table("UNWIND [1, 7] AS i MATCH (a:L {id: i} IN GLOBAL) RETURN i, a.v"), "1|g1");
    // Several namespaces, or none: every namespace holding the key gives a row.
    const std::string several = "UNWIND [1, 2, 5, 7, 8] AS i MATCH (a:L {id: i} IN red, blue) "
                                "RETURN i, a.v ORDER BY i, a.v";
    EXPECT_EQ(lookups(several), 1u);
    EXPECT_EQ(table(several), "1|b1,2|r2,5|b5,5|r5,7|r7");
    const std::string all =
        "UNWIND [1, 2, 5, 7, 8] AS i MATCH (a:L {id: i}) RETURN i, a.v, namespace(a) "
        "ORDER BY i, a.v";
    EXPECT_EQ(lookups(all), 1u);
    EXPECT_EQ(table(all), "1|b1|blue,1|g1|,2|g2|,2|r2|red,5|b5|blue,5|g5|,5|r5|red,7|r7|red");
    // Two patterns over all namespaces multiply per earlier row.
    EXPECT_EQ(table("UNWIND [4, 5] AS i MATCH (a:L {id: i}), (b:L {id: i + 1}) "
                    "RETURN i, a.v, b.v ORDER BY i, a.v, b.v"),
        "4|g4|b5,4|g4|g5,4|g4|r5,4|r4|b5,4|r4|g5,4|r4|r5,5|b5|g6,5|b5|r6,5|g5|g6,5|g5|r6,"
        "5|r5|g6,5|r5|r6");
    // A residual predicate on the looked-up node, and a later clause reading it.
    EXPECT_EQ(table("UNWIND range(1, 7) AS i MATCH (a:L {id: i}) WHERE a.v STARTS WITH 'b' "
                    "WITH i, a MATCH (c:L {id: a.id + 1} IN red) RETURN i, a.v, c.v ORDER BY i"),
        "1|b1|r2,3|b3|r4,5|b5|r6");
    // The selected namespaces restrict the lookup as they restrict a scan.
    run("USE NAMESPACE red");
    EXPECT_EQ(table("UNWIND range(1, 3) AS i MATCH (a:L {id: i}) RETURN a.v ORDER BY i"), "r2,r3");
    EXPECT_EQ(table("UNWIND range(1, 3) AS i MATCH (a:L {id: i} IN blue) RETURN a.v"), "");
    run("USE NAMESPACE red, blue");
    EXPECT_EQ(table("UNWIND range(1, 3) AS i MATCH (a:L {id: i}) RETURN a.v ORDER BY i, a.v"),
        "b1,r2,b3,r3");
    EXPECT_EQ(table("UNWIND range(1, 3) AS i MATCH (a:L {id: i} IN blue) RETURN a.v ORDER BY i"),
        "b1,b3");
    run("USE NAMESPACE ALL NAMESPACES");
    // A selector parameter: one cached plan, the namespaces of each execution's value.
    auto statement =
        prepare("UNWIND [1, 2, 5, 9] AS i MATCH (a:L {id: i} IN $p) RETURN a.v ORDER BY i, a.v");
    EXPECT_EQ(rows(statement.get(), name("red")), "r2,r5");
    EXPECT_EQ(rows(statement.get(), name("blue")), "b1,b5");
    EXPECT_EQ(rows(statement.get(), name("GLOBAL")), "g1,g2,g5");
    EXPECT_EQ(rows(statement.get(), names({"blue", "red"})), "b1,r2,b5,r5");
    EXPECT_EQ(rows(statement.get(), name("Mixed Case")), "");
    EXPECT_EQ(rows(statement.get(), name("red")), "r2,r5");
    EXPECT_NE(error(statement.get(), name("nope")).find("Namespace nope does not exist."),
        std::string::npos);
    // Rows of the running transaction: new ones are found, deleted ones are not.
    run("BEGIN TRANSACTION");
    run("CREATE (:L {id: 1, v: 'r1'} IN red), (:L {id: 8, v: 'b8'} IN blue)");
    run("MATCH (a:L {id: 5} IN red) DELETE a");
    EXPECT_EQ(table("UNWIND [1, 5, 8] AS i MATCH (a:L {id: i} IN red) RETURN a.v ORDER BY i"),
        "r1");
    EXPECT_EQ(table("UNWIND [1, 5, 8] AS i MATCH (a:L {id: i}) RETURN a.v ORDER BY i, a.v"),
        "b1,g1,r1,b5,g5,b8");
    run("ROLLBACK");
    EXPECT_EQ(table("UNWIND [1, 5, 8] AS i MATCH (a:L {id: i} IN red) RETURN a.v ORDER BY i"),
        "r5");
    // The lookup feeds a write, the statement shape of #221.
    run("CREATE REL TABLE E(FROM L TO L)");
    run("UNWIND range(2, 6) AS i MATCH (a:L {id: i} IN red), (b:L {id: i + 1} IN red) "
        "CREATE (a)-[:E IN red]->(b)");
    EXPECT_EQ(table("MATCH (a:L)-[:E]->(b:L) RETURN a.v, b.v ORDER BY a.id"),
        "r2|r3,r3|r4,r4|r5,r5|r6,r6|r7");
}

// Every row of a query, columns joined by '|', rows by ',' in result order.
std::string allRows(Connection& connection, const std::string& query) {
    auto result = connection.query(query);
    if (!result->isSuccess()) {
        ADD_FAILURE() << query << "\n" << result->getErrorMessage();
        return "<error>";
    }
    std::string text;
    while (result->hasNext()) {
        auto row = result->getNext();
        text += text.empty() ? "" : ",";
        for (auto i = 0u; i < row->len(); ++i) {
            text += (i ? "|" : "") + row->getValue(i)->toString();
        }
    }
    return text;
}

// Namespace names are case-sensitive, as labels are in Cypher (#324): `red` and `RED` are two
// namespaces, each with its own LOCAL key domain. A name in a query is an identifier matched
// exactly; namespace(x) returns the declared spelling and compares as a string. Only the keyword
// GLOBAL, in any casing, is the implicit namespace; quoted, `GLOBAL` is an ordinary name. As a
// parameter value only the exact text 'GLOBAL' is the implicit namespace.
class NamespaceCaseSensitiveTest : public NamespaceParameterSelectorTest {
protected:
    void SetUp() override {
        NamespaceParameterSelectorTest::SetUp();
        run("CREATE NAMESPACE RED");
        run("CREATE NODE TABLE L(id INT64 LOCAL PRIMARY KEY, name STRING)");
        run("CREATE REL TABLE E(FROM L TO L)");
        run("CREATE (:L {id:1, name:'lower'} IN red), (:L {id:1, name:'upper'} IN RED)");
    }
    std::string all(const std::string& query) { return allRows(*connection, query); }
    Parameters withID(const char* p, int64_t id) { return with(name(p), id); }
};

TEST_F(NamespaceCaseSensitiveTest, NamesDifferingOnlyInCaseAreTwoNamespaces) {
    EXPECT_EQ(all("CALL show_namespaces() WHERE name IN ['red', 'RED'] RETURN name ORDER BY id"),
        "red,RED");
    fails("CREATE NAMESPACE red", "Namespace red already exists.");
    fails("CREATE NAMESPACE RED", "Namespace RED already exists.");
    run("CREATE NAMESPACE IF NOT EXISTS RED");
    EXPECT_EQ(scalar("CALL show_namespaces() RETURN count(*)"), "5");
    // Inline and outer selectors, single and listed, and LOCAL point lookups.
    EXPECT_EQ(all("MATCH (n:L IN red) RETURN n.name, namespace(n)"), "lower|red");
    EXPECT_EQ(all("MATCH (n:L IN RED) RETURN n.name, namespace(n)"), "upper|RED");
    EXPECT_EQ(all("MATCH (n:L {id:1} IN RED) RETURN n.name"), "upper");
    EXPECT_EQ(all("MATCH (n:L) IN RED RETURN n.name"), "upper");
    EXPECT_EQ(all("MATCH (n:L) IN red, RED RETURN n.name ORDER BY n.name"), "lower,upper");
    EXPECT_EQ(all("MATCH (n:L IN RED, GLOBAL) IN ALL NAMESPACES RETURN n.name"), "upper");
    // A name in another casing is an error for a selector and matches nothing in a predicate.
    for (const auto* query : {"MATCH (n:L IN Red) RETURN n", "MATCH (n:L) IN Red RETURN n",
             "MATCH (n:L) IN red, Red RETURN n", "MATCH ()-[e:E IN Red]->() RETURN e",
             "CREATE (:L {id:9} IN Red)", "CREATE (:L {id:9}) IN Red", "MERGE (:L {id:9} IN Red)",
             "MATCH (n:L IN red) SET n IN Red", "USE NAMESPACE Red", "DROP NAMESPACE Red",
             "ALTER NAMESPACE Red RENAME TO pink",
             "CREATE NODE TABLE Q IN Red (id INT64 PRIMARY KEY)",
             "ALTER TABLE L SET NAMESPACES Red", "ALTER TABLE L ADD TO NAMESPACE Red"}) {
        fails(query, "Namespace Red does not exist.");
    }
    EXPECT_EQ(scalar("MATCH (n:L) WHERE namespace(n) = 'Red' RETURN count(*)"), "0");
    EXPECT_EQ(all("MATCH (n:L) WHERE namespace(n) = 'RED' RETURN n.name"), "upper");
    EXPECT_EQ(all("MATCH (n:L) WHERE namespace(n) IN ['red', 'Red'] RETURN n.name"), "lower");
    // Each namespace is its own LOCAL key domain.
    fails("CREATE (:L {id:1} IN RED)", "Duplicate LOCAL primary key");
    EXPECT_EQ(all("MERGE (n:L {id:1} IN RED) RETURN n.name"), "upper");
    EXPECT_EQ(all("MERGE (n:L {id:2} IN RED) ON CREATE SET n.name = 'merged' RETURN namespace(n)"),
        "RED");
    run("CREATE (:L {id:3, name:'outer'}) IN RED");
    EXPECT_EQ(scalar("MATCH (n:L) IN red RETURN count(*)"), "1");
    EXPECT_EQ(scalar("MATCH (n:L) IN RED RETURN count(*)"), "3");
    // Relationships, and the session selection.
    run("MATCH (a:L {id:1} IN red), (b:L {id:1} IN RED) CREATE (a)-[:E IN RED]->(b)");
    EXPECT_EQ(all("MATCH (a:L)-[e:E IN RED]->(b:L) RETURN a.name, namespace(e), b.name"),
        "lower|RED|upper");
    EXPECT_EQ(scalar("MATCH ()-[e:E IN red]->() RETURN count(*)"), "0");
    run("USE NAMESPACE RED");
    EXPECT_EQ(scalar("MATCH (n:L) RETURN count(*)"), "3");
    EXPECT_EQ(scalar("CREATE (n:L {id:4}) RETURN namespace(n)"), "RED");
    run("USE NAMESPACE red");
    EXPECT_EQ(scalar("MATCH (n:L) RETURN count(*)"), "1");
    run("USE NAMESPACE ALL NAMESPACES");
    // Table policies name them apart.
    run("CREATE NODE TABLE Q IN RED (id INT64 PRIMARY KEY)");
    fails("CREATE (:Q {id:1} IN red)", "not allowed for table Q");
    run("CREATE (:Q {id:1} IN RED)");
    run("ALTER TABLE Q ADD TO NAMESPACE red");
    run("CREATE (:Q {id:2} IN red)");
    EXPECT_EQ(all("CALL namespace_info('Q') RETURN allowed_namespaces, element_counts"),
        "`red`, `RED`|GLOBAL=0, `red`=1, `blue`=0, `Mixed Case`=0, `RED`=1");
}

TEST_F(NamespaceCaseSensitiveTest, MovesDropAndRenameKeepTheNamespacesApart) {
    run("CREATE (:L {id:5, name:'five'} IN red)");
    run("MATCH (n:L {id:5}) SET n IN RED");
    EXPECT_EQ(scalar("MATCH (n:L {id:5}) RETURN namespace(n)"), "RED");
    // The key left red's domain and entered RED's.
    run("CREATE (:L {id:5, name:'again'} IN red)");
    fails("MATCH (n:L {id:5} IN red) SET n IN RED", "Duplicate LOCAL primary key");
    run("MATCH (n:L {id:5} IN red) DELETE n");
    run("MATCH (n:L {id:5} IN RED) SET n IN red");
    EXPECT_EQ(all("MATCH (n:L {id:5}) RETURN n.name, namespace(n)"), "five|red");
    // MERGE ... ON MATCH SET moves too.
    run("MERGE (n:L {id:5} IN red) ON MATCH SET n IN RED");
    EXPECT_EQ(scalar("MATCH (n:L {id:5}) RETURN namespace(n)"), "RED");
    // Renaming onto the other's spelling is taken; another casing is free.
    fails("ALTER NAMESPACE red RENAME TO RED", "Namespace RED already exists.");
    run("ALTER NAMESPACE red RENAME TO Red");
    EXPECT_EQ(all("MATCH (n:L IN Red) RETURN n.name, namespace(n)"), "lower|Red");
    fails("MATCH (n:L IN red) RETURN n", "Namespace red does not exist.");
    EXPECT_EQ(scalar("MATCH (n:L) IN RED RETURN count(*)"), "2");
    // Dropping one leaves the other.
    run("MATCH (n:L IN RED) DELETE n");
    run("DROP NAMESPACE RED");
    fails("MATCH (n:L IN RED) RETURN n", "Namespace RED does not exist.");
    EXPECT_EQ(all("MATCH (n:L IN Red) RETURN n.name"), "lower");
    // Now RED is free, and Red can take it; its members follow the identity.
    run("ALTER NAMESPACE Red RENAME TO RED");
    EXPECT_EQ(all("MATCH (n:L IN RED) RETURN n.name, namespace(n)"), "lower|RED");
    fails("DROP NAMESPACE red", "Namespace red does not exist.");
    run("DROP NAMESPACE IF EXISTS red");
    // Rollback restores both spellings.
    run("CREATE NAMESPACE red");
    run("BEGIN TRANSACTION");
    run("ALTER NAMESPACE RED RENAME TO Red");
    run("DROP NAMESPACE red");
    run("ALTER NAMESPACE Red RENAME TO red");
    EXPECT_EQ(all("MATCH (n:L IN red) RETURN n.name"), "lower");
    run("ROLLBACK");
    EXPECT_EQ(all("MATCH (n:L IN RED) RETURN n.name"), "lower");
    EXPECT_EQ(scalar("MATCH (n:L IN red) RETURN count(*)"), "0");
}

TEST_F(NamespaceCaseSensitiveTest, ParametersAreNamesMatchedExactly) {
    // One prepared statement per form, reused with names in changing case.
    auto read = prepare("MATCH (n:L IN $p) RETURN n.name ORDER BY n.name");
    auto outer = prepare("MATCH (n:L) IN $p RETURN n.name ORDER BY n.name");
    auto predicate = prepare("MATCH (n:L) WHERE namespace(n) = $p RETURN n.name");
    for (auto round = 0; round < 2; ++round) {
        for (auto* statement : {read.get(), outer.get()}) {
            EXPECT_EQ(rows(statement, name("red")), "lower");
            EXPECT_EQ(rows(statement, name("RED")), "upper");
            EXPECT_NE(error(statement, name("Red")).find("Namespace Red does not exist."),
                std::string::npos);
            EXPECT_EQ(rows(statement, names({"RED", "red"})), "lower,upper");
            EXPECT_NE(error(statement, names({"red", "Red"})).find("Namespace Red does not exist"),
                std::string::npos);
        }
        EXPECT_EQ(rows(predicate.get(), name("RED")), "upper");
        EXPECT_EQ(rows(predicate.get(), name("Red")), "");
        EXPECT_EQ(rows(predicate.get(), name("red")), "lower");
    }
    // Writes, MERGE and moves take the same names.
    auto create = prepare("CREATE (n:L {id: $id, name: 'w'} IN $p) RETURN namespace(n)");
    EXPECT_EQ(table(create.get(), withID("RED", 10)), "RED");
    EXPECT_EQ(table(create.get(), withID("red", 10)), "red");
    EXPECT_NE(error(create.get(), withID("Red", 11)).find("Namespace Red does not exist."),
        std::string::npos);
    auto merge = prepare("MERGE (n:L {id: $id} IN $p) ON CREATE SET n.name = 'm' RETURN n.name");
    EXPECT_EQ(table(merge.get(), withID("RED", 10)), "w");
    EXPECT_EQ(table(merge.get(), withID("RED", 12)), "m");
    EXPECT_EQ(table(merge.get(), withID("red", 12)), "m");
    auto move = prepare("MATCH (n:L {id: $id}) WHERE namespace(n) = 'red' SET n IN $p RETURN "
                        "namespace(n)");
    EXPECT_NE(error(move.get(), withID("RED", 12)).find("Duplicate LOCAL primary key"),
        std::string::npos);
    EXPECT_NE(error(move.get(), withID("Red", 1)).find("does not exist"), std::string::npos);
    // Only the exact text GLOBAL is the implicit namespace.
    EXPECT_EQ(table(move.get(), withID("GLOBAL", 1)), "");
    EXPECT_EQ(scalar("MATCH (n:L {name:'lower'}) RETURN namespace(n) IS NULL"), "True");
    EXPECT_NE(error(read.get(), name("global")).find("Namespace global does not exist."),
        std::string::npos);
    EXPECT_EQ(rows(read.get(), name("GLOBAL")), "lower");
}

TEST_F(NamespaceCaseSensitiveTest, QuotedGlobalIsAnOrdinaryName) {
    // The keyword, in any casing, is the implicit namespace and cannot be defined.
    for (const auto* query : {"CREATE NAMESPACE GLOBAL", "CREATE NAMESPACE global",
             "CREATE NAMESPACE IF NOT EXISTS Global", "DROP NAMESPACE GLOBAL",
             "DROP NAMESPACE IF EXISTS global", "ALTER NAMESPACE GLOBAL RENAME TO x",
             "ALTER NAMESPACE red RENAME TO global"}) {
        fails(query, "Binder exception: GLOBAL is the implicit namespace and cannot be used as a "
                     "named namespace.");
    }
    // Quoted, GLOBAL and global are names.
    run("CREATE NAMESPACE `GLOBAL`");
    run("CREATE NAMESPACE `global`");
    run("CREATE (:L {id:1, name:'quoted'} IN `GLOBAL`), (:L {id:1, name:'implicit'} IN GLOBAL), "
        "(:L {id:1, name:'lowercase'} IN `global`)");
    EXPECT_EQ(all("MATCH (n:L IN GLOBAL) RETURN n.name"), "implicit");
    EXPECT_EQ(all("MATCH (n:L IN global) RETURN n.name"), "implicit");
    EXPECT_EQ(all("MATCH (n:L IN `GLOBAL`) RETURN n.name, namespace(n)"), "quoted|GLOBAL");
    EXPECT_EQ(all("MATCH (n:L IN `global`) RETURN n.name, namespace(n)"), "lowercase|global");
    EXPECT_EQ(all("MATCH (n:L) IN GLOBAL, `GLOBAL` RETURN n.name ORDER BY n.name"),
        "implicit,quoted");
    // namespace(x) of the implicit namespace stays NULL, so only the named one equals 'GLOBAL'.
    EXPECT_EQ(all("MATCH (n:L) WHERE namespace(n) = 'GLOBAL' RETURN n.name"), "quoted");
    EXPECT_EQ(all("MATCH (n:L) WHERE namespace(n) IS NULL RETURN n.name"), "implicit");
    // A parameter 'GLOBAL' is the implicit namespace, so the quoted one is not reachable by it.
    auto read = prepare("MATCH (n:L IN $p) RETURN n.name");
    EXPECT_EQ(rows(read.get(), name("GLOBAL")), "implicit");
    EXPECT_EQ(rows(read.get(), name("global")), "lowercase");
    auto drop = prepare("DROP NAMESPACE $p");
    EXPECT_NE(error(drop.get(), name("GLOBAL")).find("implicit namespace"), std::string::npos);
    EXPECT_EQ(scalar("CALL show_namespaces() WHERE name = 'GLOBAL' RETURN count(*)"), "2");
    EXPECT_EQ(scalar("CALL show_namespaces() WHERE name = 'GLOBAL' AND id = 0 RETURN count(*)"),
        "1");
    // Writes, moves, policies and session selection tell them apart.
    run("MATCH (n:L {name:'quoted'}) DELETE n");
    run("MATCH (n:L {name:'implicit'}) SET n IN `GLOBAL`");
    EXPECT_EQ(scalar("MATCH (n:L {name:'implicit'}) RETURN namespace(n)"), "GLOBAL");
    run("MATCH (n:L {name:'implicit'}) SET n IN GLOBAL");
    run("CREATE NODE TABLE Q IN `GLOBAL` (id INT64 PRIMARY KEY)");
    fails("CREATE (:Q {id:1})", "not allowed for table Q");
    run("CREATE (:Q {id:1} IN `GLOBAL`)");
    run("ALTER TABLE Q ADD TO NAMESPACE GLOBAL");
    EXPECT_EQ(all("CALL namespace_info('Q') RETURN allowed_namespaces"), "GLOBAL, `GLOBAL`");
    run("USE NAMESPACE `GLOBAL`");
    EXPECT_EQ(scalar("MATCH (n:Q) RETURN count(*)"), "1");
    EXPECT_EQ(scalar("MATCH (n:L) RETURN count(*)"), "0");
    run("USE NAMESPACE GLOBAL");
    EXPECT_EQ(all("MATCH (n:L) RETURN n.name"), "implicit");
    run("USE NAMESPACE ALL NAMESPACES");
    fails("DROP NAMESPACE `GLOBAL`", "is referenced by a table policy");
    run("MATCH (n:Q) DELETE n");
    run("ALTER TABLE Q REMOVE FROM NAMESPACE `GLOBAL`");
    run("DROP NAMESPACE `GLOBAL`");
    EXPECT_EQ(scalar("CALL show_namespaces() WHERE name = 'GLOBAL' RETURN id"), "0");
}

TEST_F(NamespaceCaseSensitiveTest, QuotedNamesKeepEveryCharacter) {
    // Spaces, a dot, both quotes, a backtick (doubled when quoted), non-ASCII, a keyword.
    const std::vector<std::pair<std::string, std::string>> spellings{{"`a b.c'd\"e`", "a b.c'd\"e"},
        {"`x``y`", "x`y"}, {"`ünï`", "ünï"}, {"`ÜNÏ`", "ÜNÏ"}, {"`match`", "match"},
        {"`MATCH`", "MATCH"}};
    auto read = prepare("MATCH (n:L IN $p) RETURN n.name");
    auto predicate = prepare("MATCH (n:L) WHERE namespace(n) = $p RETURN n.name");
    int64_t id = 100;
    for (const auto& [quoted, text] : spellings) {
        SCOPED_TRACE(text);
        run("CREATE NAMESPACE " + quoted);
        run("CREATE (:L {id:" + std::to_string(id++) + ", name:'" +
            (text == "a b.c'd\"e" ? std::string("odd") : text) + "'} IN " + quoted + ")");
        const auto expected = text == "a b.c'd\"e" ? std::string("odd") : text;
        EXPECT_EQ(all("MATCH (n:L IN " + quoted + ") RETURN n.name"), expected);
        EXPECT_EQ(all("MATCH (n:L) IN " + quoted + " RETURN namespace(n)"), text);
        EXPECT_EQ(rows(read.get(), name(text.c_str())), expected);
        EXPECT_EQ(rows(predicate.get(), name(text.c_str())), expected);
    }
    EXPECT_EQ(all("CALL show_namespaces() RETURN name ORDER BY id"),
        "GLOBAL,red,blue,Mixed Case,RED,a b.c'd\"e,x`y,ünï,ÜNÏ,match,MATCH");
    // Non-ASCII case folding has never applied: ünï and ÜNÏ were distinct before, too. ASCII
    // letters in another case are a different name in both forms.
    fails("MATCH (n:L IN `Match`) RETURN n", "Namespace Match does not exist.");
    EXPECT_EQ(all("CALL namespace_info('L') RETURN element_counts"),
        "GLOBAL=0, `red`=1, `blue`=0, `Mixed Case`=0, `RED`=1, `a b.c'd\"e`=1, `x``y`=1, "
        "`ünï`=1, `ÜNÏ`=1, `match`=1, `MATCH`=1");
    run("ALTER NAMESPACE `x``y` RENAME TO `X``Y`");
    EXPECT_EQ(all("MATCH (n:L IN `X``Y`) RETURN namespace(n)"), "X`Y");
}

// A database keeps every namespace name in its declared spelling, through WAL replay, a
// checkpoint, EXPORT DATABASE / IMPORT DATABASE and COPY ... IN, including names that differ only
// in case and quoted names (#324).
TEST_F(NamespacePersistenceTest, CaseSensitiveAndQuotedNamesSurviveReopenAndExportImport) {
    const auto all = [&](const std::string& query) { return allRows(*connection, query); };
    const std::vector<std::string> quoted{"red", "RED", "`GLOBAL`", "`a b.c'd\"e`", "`x``y`",
        "`ünï`", "`match`"};
    // red, RED, `GLOBAL`, the tables and a COPY ... IN go through a checkpoint: a COPY is made
    // durable by the checkpoint it forces, which this fixture's configuration turns off. The other
    // names, a rename to another casing and every created row are only in the WAL at the first
    // reopen.
    for (auto i = 0u; i < 3; ++i) {
        run("CREATE NAMESPACE " + quoted[i]);
    }
    run("CREATE NODE TABLE L(id INT64 LOCAL PRIMARY KEY, name STRING)");
    run("CREATE NODE TABLE Q IN RED, `GLOBAL`, GLOBAL (id INT64 PRIMARY KEY)");
    run("CREATE REL TABLE E(FROM L TO L)");
    const auto nodesFile = directory / "nodes.csv";
    {
        std::ofstream file(nodesFile);
        file << "id,name\n2,copied\n";
    }
    run("COPY L IN RED FROM '" + nodesFile.generic_string() + "' (HEADER=true)");
    fails("COPY L IN Red FROM '" + nodesFile.generic_string() + "' (HEADER=true)",
        "Namespace Red does not exist.");
    run("CHECKPOINT");
    for (auto i = 3u; i + 1 < quoted.size(); ++i) {
        run("CREATE NAMESPACE " + quoted[i]);
    }
    run("CREATE NAMESPACE `Match`");
    run("ALTER NAMESPACE `Match` RENAME TO `match`");
    for (auto i = 0u; i < quoted.size(); ++i) {
        run("CREATE (:L {id:1, name:'n" + std::to_string(i) + "'} IN " + quoted[i] + ")");
    }
    run("CREATE (:L {id:1, name:'implicit'}), (:Q {id:1} IN RED), (:Q {id:2} IN `GLOBAL`), "
        "(:Q {id:3})");
    run("MATCH (a:L {id:1} IN red), (b:L {id:1} IN RED) CREATE (a)-[:E IN RED]->(b)");
    const auto check = [&](const std::string& when) {
        SCOPED_TRACE(when);
        EXPECT_EQ(all("CALL show_namespaces() RETURN name ORDER BY id"),
            "GLOBAL,red,RED,GLOBAL,a b.c'd\"e,x`y,ünï,match");
        EXPECT_EQ(all("MATCH (n:L) RETURN n.name, namespace(n) ORDER BY n.name"),
            "copied|RED,implicit|,n0|red,n1|RED,n2|GLOBAL,n3|a b.c'd\"e,n4|x`y,n5|ünï,n6|match");
        EXPECT_EQ(all("MATCH (n:L {id:1} IN RED) RETURN n.name"), "n1");
        EXPECT_EQ(all("MATCH (n:L {id:1}) IN red RETURN n.name"), "n0");
        EXPECT_EQ(all("MATCH (n:L IN `GLOBAL`) RETURN n.name"), "n2");
        EXPECT_EQ(all("MATCH (n:L IN GLOBAL) RETURN n.name"), "implicit");
        EXPECT_EQ(all("MATCH (n:L IN `x``y`) RETURN n.name"), "n4");
        EXPECT_EQ(all("MATCH (a:L)-[e:E IN RED]->(b:L) RETURN a.name, b.name"), "n0|n1");
        EXPECT_EQ(all("MATCH (q:Q) RETURN q.id, namespace(q) ORDER BY q.id"), "1|RED,2|GLOBAL,3|");
        EXPECT_EQ(all("CALL namespace_info('Q') RETURN allowed_namespaces"),
            "GLOBAL, `RED`, `GLOBAL`");
        fails("MATCH (n:L IN Red) RETURN n", "Namespace Red does not exist.");
        fails("CREATE (:L {id:1} IN RED)", "Duplicate LOCAL primary key");
    };
    check("before reopen");
    reopen(); // From the WAL: no checkpoint on close in this fixture.
    check("after WAL replay");
    run("CHECKPOINT");
    reopen();
    check("after checkpoint");
    const auto exportPath = directory / "export";
    run("EXPORT DATABASE '" + exportPath.generic_string() + "'");
    connection.reset();
    database.reset();
    SystemConfig config;
    config.bufferPoolSize = 64 * 1024 * 1024;
    database = std::make_unique<Database>((directory / "imported").string(), config);
    connection = std::make_unique<Connection>(database.get());
    run("IMPORT DATABASE '" + exportPath.generic_string() + "'");
    check("after export and import");
}
} // namespace
