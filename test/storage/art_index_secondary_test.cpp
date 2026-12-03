#include <algorithm>
#include <limits>
#include <memory>
#include <type_traits>
#include <unordered_map>
#include <vector>

#include "common/types/types.h"
#include "common/vector/value_vector.h"
#include "gtest/gtest.h"
#include "storage/index/art_index.h"

using namespace riag::common;
using namespace riag::storage;

namespace {

std::unique_ptr<ValueVector> int64Vector(int64_t value) {
    auto vector = std::make_unique<ValueVector>(LogicalType::INT64());
    const auto state = std::make_shared<DataChunkState>();
    state->getSelVectorUnsafe().setToUnfiltered(1);
    vector->setState(state);
    vector->setValue<int64_t>(0, value);
    return vector;
}

ArtKey key(int64_t value) {
    auto vector = int64Vector(value);
    return ArtKey::encode(vector.get(), 0);
}

std::unique_ptr<ArtPrimaryKeyIndex> secondaryIndex(
    const std::vector<std::pair<int64_t, offset_t>>& entries) {
    std::vector<std::pair<std::vector<uint8_t>, offset_t>> encoded;
    for (const auto& [value, offset] : entries) {
        encoded.emplace_back(key(value).getBytes(), offset);
    }
    IndexInfo info{"t_v", "ART", 0 /*tableID*/, {1}, {PhysicalTypeID::INT64}, false /*isPrimary*/,
        true /*isBuiltin*/};
    return std::make_unique<ArtPrimaryKeyIndex>(std::move(info),
        std::make_unique<ArtPrimaryKeyIndexStorageInfo>(std::move(encoded)));
}

std::vector<offset_t> lookup(ArtPrimaryKeyIndex& index, int64_t value) {
    auto vector = int64Vector(value);
    std::vector<offset_t> results;
    index.lookupAll(nullptr, vector.get(), 0, results, [](offset_t) { return true; });
    std::sort(results.begin(), results.end());
    return results;
}

void update(ArtPrimaryKeyIndex& index, offset_t offset, int64_t value) {
    ValueVector nodeIDVector{LogicalType::INTERNAL_ID()};
    const auto state = std::make_shared<DataChunkState>();
    state->getSelVectorUnsafe().setToUnfiltered(1);
    nodeIDVector.setState(state);
    nodeIDVector.setValue<nodeID_t>(0, nodeID_t{offset, 0});
    auto propertyVector = int64Vector(value);
    Index::UpdateState updateState;
    index.update(nullptr, nodeIDVector, *propertyVector, updateState);
}

} // namespace

// An update adds the entry for the new value and keeps the old one, which a snapshot that
// predates the update still needs (#180).
TEST(ArtIndexSecondaryTest, UpdateKeepsTheOldEntry) {
    auto index = secondaryIndex({{11, 1}, {22, 2}, {11, 3}});
    update(*index, 1, 12);
    EXPECT_EQ(lookup(*index, 11), (std::vector<offset_t>{1, 3}));
    EXPECT_EQ(lookup(*index, 12), (std::vector<offset_t>{1}));
    // Back to a value the row has an entry for: no second entry.
    update(*index, 1, 11);
    EXPECT_EQ(lookup(*index, 11), (std::vector<offset_t>{1, 3}));
}

// The rows passed with their live key keep only that entry, a row passed with an empty key keeps
// none, and the entries of every other row stay.
TEST(ArtIndexSecondaryTest, RemoveStaleEntriesKeepsTheLiveKey) {
    auto index = secondaryIndex({{11, 1}, {22, 2}, {11, 3}, {22, 4}});
    update(*index, 1, 12);
    update(*index, 1, 13);
    update(*index, 3, 12);
    index->removeStaleEntries({{1, key(13)}, {2, ArtKey{}}});
    EXPECT_EQ(lookup(*index, 11), (std::vector<offset_t>{3}));
    EXPECT_EQ(lookup(*index, 12), (std::vector<offset_t>{3}));
    EXPECT_EQ(lookup(*index, 13), (std::vector<offset_t>{1}));
    EXPECT_EQ(lookup(*index, 22), (std::vector<offset_t>{4}));
}

// Enough keys that inner nodes grow to NODE48 and NODE256, whose children are removed while the
// pass walks them.
TEST(ArtIndexSecondaryTest, RemoveStaleEntriesAcrossNodeKinds) {
    std::vector<std::pair<int64_t, offset_t>> entries;
    for (offset_t row = 0; row < 3000; ++row) {
        entries.emplace_back(static_cast<int64_t>(row), row);
    }
    auto index = secondaryIndex(entries);
    std::unordered_map<offset_t, ArtKey> liveKeys;
    for (offset_t row = 0; row < 3000; row += 2) {
        update(*index, row, static_cast<int64_t>(row) + 100000);
        liveKeys.emplace(row, row % 4 == 0 ? key(static_cast<int64_t>(row) + 100000) : ArtKey{});
    }
    index->removeStaleEntries(liveKeys);
    for (offset_t row = 0; row < 3000; ++row) {
        const auto value = static_cast<int64_t>(row);
        if (row % 2 == 1) {
            EXPECT_EQ(lookup(*index, value), (std::vector<offset_t>{row})) << row;
            continue;
        }
        EXPECT_TRUE(lookup(*index, value).empty()) << row;
        const auto updated = lookup(*index, value + 100000);
        EXPECT_EQ(updated, row % 4 == 0 ? std::vector<offset_t>{row} : std::vector<offset_t>{})
            << row;
    }
}

// Erasing by (key, row) removes that entry only: the other rows of the key and the other keys of
// the row stay, and an entry the index does not hold is no error (#320).
TEST(ArtIndexSecondaryTest, EraseEntriesRemovesOnlyTheListedEntries) {
    auto index = secondaryIndex({{11, 1}, {22, 2}, {11, 3}, {22, 4}});
    update(*index, 1, 12);
    update(*index, 1, 13);
    index->eraseEntries({{key(11), 1}, {key(12), 1}, {key(22), 4}, {key(99), 2}, {key(11), 7}});
    EXPECT_EQ(lookup(*index, 11), (std::vector<offset_t>{3}));
    EXPECT_TRUE(lookup(*index, 12).empty());
    EXPECT_EQ(lookup(*index, 13), (std::vector<offset_t>{1}));
    EXPECT_EQ(lookup(*index, 22), (std::vector<offset_t>{2}));
    // The key is free again for the same row and for another.
    update(*index, 1, 12);
    update(*index, 4, 12);
    EXPECT_EQ(lookup(*index, 12), (std::vector<offset_t>{1, 4}));
}

namespace {

template<typename T>
ArtKey floatKey(T value) {
    ValueVector vector{std::is_same_v<T, double> ? LogicalType::DOUBLE() : LogicalType::FLOAT()};
    const auto state = std::make_shared<DataChunkState>();
    state->getSelVectorUnsafe().setToUnfiltered(1);
    vector.setState(state);
    vector.setValue<T>(0, value);
    return ArtKey::encode(&vector, 0);
}

template<typename T>
void expectZerosAreOneKeyInOrder() {
    // -0.0 = 0.0: one key (#295), between the keys of the nearest values on either side.
    EXPECT_EQ(floatKey<T>(T(-0.0)).getBytes(), floatKey<T>(T(0.0)).getBytes());
    const std::vector<T> ascending{-std::numeric_limits<T>::infinity(),
        std::numeric_limits<T>::lowest(), T(-1.0), -std::numeric_limits<T>::denorm_min(), T(0.0),
        std::numeric_limits<T>::denorm_min(), T(1.0), std::numeric_limits<T>::max(),
        std::numeric_limits<T>::infinity()};
    for (auto i = 1u; i < ascending.size(); ++i) {
        EXPECT_LT(floatKey(ascending[i - 1]).getBytes(), floatKey(ascending[i]).getBytes()) << i;
    }
}

} // namespace

TEST(ArtIndexSecondaryTest, FloatZerosAreOneKey) {
    expectZerosAreOneKeyInOrder<double>();
    expectZerosAreOneKeyInOrder<float>();
}
