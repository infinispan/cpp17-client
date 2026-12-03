#include <tuple>
#include <map>
#include <set>
#include <gtest/gtest.h>
#include "hotrod/RemoteCache.h"
#include "InfinispanTestEnvironment.h"

using namespace hotrod;
using namespace hotrod::test;

/**
 * PUT_ALL / GET_ALL Integration Tests - No Auth (Step 12, bulk operations)
 *
 * Reference:
 * - ROADMAP Step 12: bulk operations
 * - Java: org.infinispan.client.hotrod.impl.operations.PutAllOperation
 * - Java: org.infinispan.client.hotrod.impl.operations.GetAllOperation
 */

namespace {

void createCacheViaCLI(const std::string& cacheName) {
    std::string cmd = "docker exec " + InfinispanTestEnvironment::containerID +
                     " bash -c \"echo 'create cache --template=org.infinispan.DIST_SYNC " + cacheName +
                     "' | /opt/infinispan/bin/cli.sh -c http://admin:password@localhost:11222 -f -\" >/dev/null 2>&1";
    std::ignore = system(cmd.c_str());
}

ByteArray b(const std::string& s) { return ByteArray(s.begin(), s.end()); }

} // anonymous namespace

// putAll stores every entry; getAll reads them back in one request.
TEST(BulkOpsIntegrationTest, PutAllThenGetAllRoundTrip) {
    createCacheViaCLI("testcache");

    RemoteCache cache(InfinispanTestEnvironment::host,
                      InfinispanTestEnvironment::port,
                      "testcache");
    cache.connect();

    std::map<ByteArray, ByteArray> entries{
        {b("ba_k1"), b("ba_v1")},
        {b("ba_k2"), b("ba_v2")},
        {b("ba_k3"), b("ba_v3")},
    };
    cache.putAll(entries).get();

    // Single-key reads see every entry.
    EXPECT_EQ(b("ba_v1"), *cache.get(b("ba_k1")).get());
    EXPECT_EQ(b("ba_v2"), *cache.get(b("ba_k2")).get());
    EXPECT_EQ(b("ba_v3"), *cache.get(b("ba_k3")).get());

    // getAll returns all requested keys that exist.
    std::set<ByteArray> keys{b("ba_k1"), b("ba_k2"), b("ba_k3")};
    std::map<ByteArray, ByteArray> got = cache.getAll(keys).get();
    ASSERT_EQ(3u, got.size());
    EXPECT_EQ(b("ba_v1"), got[b("ba_k1")]);
    EXPECT_EQ(b("ba_v2"), got[b("ba_k2")]);
    EXPECT_EQ(b("ba_v3"), got[b("ba_k3")]);

    cache.disconnect();
}

// getAll omits keys that are not present (no error, just absent from the map).
TEST(BulkOpsIntegrationTest, GetAllOmitsMissingKeys) {
    createCacheViaCLI("testcache");

    RemoteCache cache(InfinispanTestEnvironment::host,
                      InfinispanTestEnvironment::port,
                      "testcache");
    cache.connect();

    cache.put(b("ba_present"), b("here")).get();
    cache.remove(b("ba_missing")).get();  // ensure absent

    std::set<ByteArray> keys{b("ba_present"), b("ba_missing")};
    std::map<ByteArray, ByteArray> got = cache.getAll(keys).get();

    ASSERT_EQ(1u, got.size());
    EXPECT_EQ(b("here"), got[b("ba_present")]);
    EXPECT_EQ(got.end(), got.find(b("ba_missing")));

    cache.disconnect();
}

// An empty key set returns an empty map without contacting any owner for data.
TEST(BulkOpsIntegrationTest, GetAllEmptyKeySet) {
    createCacheViaCLI("testcache");

    RemoteCache cache(InfinispanTestEnvironment::host,
                      InfinispanTestEnvironment::port,
                      "testcache");
    cache.connect();

    std::map<ByteArray, ByteArray> got = cache.getAll(std::set<ByteArray>{}).get();
    EXPECT_TRUE(got.empty());

    cache.disconnect();
}

// putAll overwrites existing values for keys already present.
TEST(BulkOpsIntegrationTest, PutAllOverwrites) {
    createCacheViaCLI("testcache");

    RemoteCache cache(InfinispanTestEnvironment::host,
                      InfinispanTestEnvironment::port,
                      "testcache");
    cache.connect();

    cache.put(b("ba_ow"), b("old")).get();
    cache.putAll({{b("ba_ow"), b("new")}}).get();

    EXPECT_EQ(b("new"), *cache.get(b("ba_ow")).get());

    cache.disconnect();
}

// Bulk ops after disconnect should throw (no silent reconnect), like other ops.
TEST(BulkOpsIntegrationTest, BulkOpsAfterDisconnectThrow) {
    RemoteCache cache(InfinispanTestEnvironment::host,
                      InfinispanTestEnvironment::port,
                      "testcache");
    cache.connect();
    cache.disconnect();

    EXPECT_THROW({ cache.putAll({{b("k"), b("v")}}); }, std::runtime_error);
    EXPECT_THROW({ cache.getAll(std::set<ByteArray>{b("k")}); }, std::runtime_error);
}

// putAll applies the shared lifespan/maxIdle to every entry — exercises the
// expiration-encoding branches in putAllImpl that the default-expiration tests
// skip. Verified through getWithMetadata (same assertions as the single-key path).
TEST(BulkOpsIntegrationTest, PutAllWithExpirationSetsMetadata) {
    createCacheViaCLI("testcache");

    RemoteCache cache(InfinispanTestEnvironment::host,
                      InfinispanTestEnvironment::port,
                      "testcache");
    cache.connect();

    cache.putAll({{b("ba_exp1"), b("v1")}, {b("ba_exp2"), b("v2")}},
                 /*lifespan*/ 3600, /*maxIdle*/ 600).get();

    for (const auto& k : {b("ba_exp1"), b("ba_exp2")}) {
        auto entry = cache.getWithMetadata(k).get();
        ASSERT_TRUE(entry.has_value());
        ASSERT_TRUE(entry->metadata.lifespan.has_value());
        EXPECT_EQ(3600u, entry->metadata.lifespan.value());
        ASSERT_TRUE(entry->metadata.maxIdle.has_value());
        EXPECT_EQ(600u, entry->metadata.maxIdle.value());
    }

    cache.disconnect();
}

// An empty putAll is a no-op that completes without error (and without a request).
TEST(BulkOpsIntegrationTest, PutAllEmptyIsNoOp) {
    createCacheViaCLI("testcache");

    RemoteCache cache(InfinispanTestEnvironment::host,
                      InfinispanTestEnvironment::port,
                      "testcache");
    cache.connect();

    EXPECT_NO_THROW(cache.putAll(std::map<ByteArray, ByteArray>{}).get());

    cache.disconnect();
}

int main(int argc, char** argv) {
    ::testing::InitGoogleTest(&argc, argv);
    ::testing::AddGlobalTestEnvironment(new InfinispanTestEnvironment());
    return RUN_ALL_TESTS();
}
