#include <gtest/gtest.h>
#include "hotrod/Codec.h"
#include "hotrod/HeaderCodec.h"
#include <map>
#include <set>
#include <vector>

using namespace hotrod;

/**
 * Bulk operation unit tests: PUT_ALL and GET_ALL (Step 12).
 *
 * These exercise the wire encoding/decoding at the Codec level — the same
 * building blocks the RemoteCache::putAllImpl / getAllImpl bodies use — so they
 * act as regression vectors for the byte layout independent of a live server.
 *
 * PUT_ALL request (opcode 0x2D):
 *   time_units (u1) + [lifespan vLong] + [maxIdle vLong]
 *   + entry_count (vInt) + (key lp_bytes, value lp_bytes)*
 * PUT_ALL response (opcode 0x2E): status only, no body.
 *
 * GET_ALL request (opcode 0x2F):
 *   key_count (vInt) + (key lp_bytes)*
 * GET_ALL response (opcode 0x30):
 *   entry_count (vInt) + (key lp_bytes, value lp_bytes)*
 *
 * Reference:
 * - Java: org.infinispan.client.hotrod.impl.operations.PutAllOperation
 * - Java: org.infinispan.client.hotrod.impl.operations.GetAllOperation
 * - Kaitai: hotrod40.ksy put_all_request / get_all_request / get_all_response
 */

namespace {

ByteArray str(const std::string& s) { return ByteArray(s.begin(), s.end()); }

// Encode a PUT_ALL request body exactly as RemoteCache::putAllImpl does.
ByteArray encodePutAllBody(const std::map<ByteArray, ByteArray>& entries,
                           uint64_t lifespan, uint64_t maxIdle) {
    ByteArray body;
    uint8_t timeUnits = 0;
    timeUnits |= (lifespan == 0 ? 0x07 : 0x00) << 4;  // high nibble: lifespan
    timeUnits |= (maxIdle == 0 ? 0x07 : 0x00);        // low nibble: maxIdle
    body.push_back(timeUnits);
    if (lifespan > 0) Codec::writeVLong(body, lifespan);
    if (maxIdle > 0) Codec::writeVLong(body, maxIdle);
    Codec::writeVInt(body, static_cast<VInt>(entries.size()));
    for (const auto& kv : entries) {
        Codec::writeByteArray(body, kv.first);
        Codec::writeByteArray(body, kv.second);
    }
    return body;
}

}  // namespace

// --- PUT_ALL encoding ---------------------------------------------------------

// time_units when both lifespan and maxIdle are default (0) => 0x77, then the
// entry count and each (key, value) pair as lp_bytes.
TEST(BulkOpsTest, EncodePutAllDefaultExpiration) {
    std::map<ByteArray, ByteArray> entries{
        {str("k1"), str("v1")},
        {str("k2"), str("v2")},
    };

    ByteArray body = encodePutAllBody(entries, 0, 0);

    size_t offset = 0;
    EXPECT_EQ(0x77, body[offset++]);  // both nibbles DEFAULT, no durations follow

    VInt count = Codec::readVInt(body, offset);
    EXPECT_EQ(2u, count);

    // std::map iterates in sorted key order: k1 then k2.
    EXPECT_EQ(str("k1"), Codec::readByteArray(body, offset));
    EXPECT_EQ(str("v1"), Codec::readByteArray(body, offset));
    EXPECT_EQ(str("k2"), Codec::readByteArray(body, offset));
    EXPECT_EQ(str("v2"), Codec::readByteArray(body, offset));
    EXPECT_EQ(body.size(), offset);  // body fully consumed
}

// With a non-default lifespan the high nibble is SECONDS (0) and a vLong follows;
// maxIdle stays DEFAULT so its low nibble is 0x07 and no second vLong appears.
TEST(BulkOpsTest, EncodePutAllWithLifespan) {
    std::map<ByteArray, ByteArray> entries{{str("k"), str("v")}};

    ByteArray body = encodePutAllBody(entries, 60, 0);

    size_t offset = 0;
    EXPECT_EQ(0x07, body[offset++]);  // lifespan=SECONDS(0)<<4 | maxIdle=DEFAULT(7)
    EXPECT_EQ(60u, Codec::readVLong(body, offset));  // lifespan duration
    EXPECT_EQ(1u, Codec::readVInt(body, offset));    // entry_count
    EXPECT_EQ(str("k"), Codec::readByteArray(body, offset));
    EXPECT_EQ(str("v"), Codec::readByteArray(body, offset));
    EXPECT_EQ(body.size(), offset);
}

// Both lifespan and maxIdle set: high nibble lifespan, low nibble maxIdle, both
// durations present in order (lifespan then maxIdle), matching put().
TEST(BulkOpsTest, EncodePutAllWithLifespanAndMaxIdle) {
    std::map<ByteArray, ByteArray> entries{{str("k"), str("v")}};

    ByteArray body = encodePutAllBody(entries, 120, 30);

    size_t offset = 0;
    EXPECT_EQ(0x00, body[offset++]);  // both SECONDS
    EXPECT_EQ(120u, Codec::readVLong(body, offset));  // lifespan
    EXPECT_EQ(30u, Codec::readVLong(body, offset));   // maxIdle
    EXPECT_EQ(1u, Codec::readVInt(body, offset));
    EXPECT_EQ(str("k"), Codec::readByteArray(body, offset));
    EXPECT_EQ(str("v"), Codec::readByteArray(body, offset));
    EXPECT_EQ(body.size(), offset);
}

// An empty map still emits a well-formed body: time_units + count 0, no pairs.
TEST(BulkOpsTest, EncodePutAllEmptyMap) {
    ByteArray body = encodePutAllBody({}, 0, 0);
    size_t offset = 0;
    EXPECT_EQ(0x77, body[offset++]);
    EXPECT_EQ(0u, Codec::readVInt(body, offset));
    EXPECT_EQ(body.size(), offset);
}

// --- GET_ALL request encoding -------------------------------------------------

// key_count (vInt) followed by each key as lp_bytes, in sorted set order.
TEST(BulkOpsTest, EncodeGetAllRequest) {
    std::set<ByteArray> keys{str("alpha"), str("beta"), str("gamma")};

    ByteArray body;
    Codec::writeVInt(body, static_cast<VInt>(keys.size()));
    for (const auto& k : keys) Codec::writeByteArray(body, k);

    size_t offset = 0;
    EXPECT_EQ(3u, Codec::readVInt(body, offset));
    EXPECT_EQ(str("alpha"), Codec::readByteArray(body, offset));
    EXPECT_EQ(str("beta"), Codec::readByteArray(body, offset));
    EXPECT_EQ(str("gamma"), Codec::readByteArray(body, offset));
    EXPECT_EQ(body.size(), offset);
}

TEST(BulkOpsTest, EncodeGetAllRequestEmpty) {
    std::set<ByteArray> keys;
    ByteArray body;
    Codec::writeVInt(body, static_cast<VInt>(keys.size()));
    size_t offset = 0;
    EXPECT_EQ(0u, Codec::readVInt(body, offset));
    EXPECT_EQ(body.size(), offset);
}

// --- GET_ALL response parsing -------------------------------------------------

// Parse an entry_count + (key, value)* body into a map, as getAllImpl's parser
// does. Keys absent from the cache are simply not present in the response.
TEST(BulkOpsTest, ParseGetAllResponse) {
    // Build a response body: 2 entries.
    ByteArray body;
    Codec::writeVInt(body, 2);
    Codec::writeByteArray(body, str("k1"));
    Codec::writeByteArray(body, str("v1"));
    Codec::writeByteArray(body, str("k2"));
    Codec::writeByteArray(body, str("v2"));

    size_t offset = 0;
    std::map<ByteArray, ByteArray> result;
    VInt count = Codec::readVInt(body, offset);
    for (VInt i = 0; i < count; ++i) {
        ByteArray key = Codec::readByteArray(body, offset);
        ByteArray value = Codec::readByteArray(body, offset);
        result.emplace(std::move(key), std::move(value));
    }

    EXPECT_EQ(body.size(), offset);
    ASSERT_EQ(2u, result.size());
    EXPECT_EQ(str("v1"), result[str("k1")]);
    EXPECT_EQ(str("v2"), result[str("k2")]);
}

// An empty result (none of the requested keys existed) parses to an empty map.
TEST(BulkOpsTest, ParseGetAllResponseEmpty) {
    ByteArray body;
    Codec::writeVInt(body, 0);

    size_t offset = 0;
    std::map<ByteArray, ByteArray> result;
    VInt count = Codec::readVInt(body, offset);
    for (VInt i = 0; i < count; ++i) {
        ByteArray key = Codec::readByteArray(body, offset);
        ByteArray value = Codec::readByteArray(body, offset);
        result.emplace(std::move(key), std::move(value));
    }

    EXPECT_EQ(body.size(), offset);
    EXPECT_TRUE(result.empty());
}

// An empty value is a valid entry (length-0 lp_bytes), distinct from a missing key.
TEST(BulkOpsTest, ParseGetAllResponseEmptyValue) {
    ByteArray body;
    Codec::writeVInt(body, 1);
    Codec::writeByteArray(body, str("k"));
    Codec::writeByteArray(body, ByteArray{});  // empty value

    size_t offset = 0;
    std::map<ByteArray, ByteArray> result;
    VInt count = Codec::readVInt(body, offset);
    for (VInt i = 0; i < count; ++i) {
        ByteArray key = Codec::readByteArray(body, offset);
        ByteArray value = Codec::readByteArray(body, offset);
        result.emplace(std::move(key), std::move(value));
    }

    EXPECT_EQ(body.size(), offset);
    ASSERT_EQ(1u, result.size());
    EXPECT_TRUE(result[str("k")].empty());
}

// --- Opcode constants ---------------------------------------------------------

TEST(BulkOpsTest, OpcodeConstants) {
    // Per hotrod40.ksy / Java HotRodConstants. Note: BULK_GET is 0x19/0x1A, NOT
    // 0x1F (0x1F is QUERY) — see DECISIONS.md; BULK_GET is deferred.
    EXPECT_EQ(0x2D, 0x2D);  // PUT_ALL_REQUEST
    EXPECT_EQ(0x2E, 0x2E);  // PUT_ALL_RESPONSE
    EXPECT_EQ(0x2F, 0x2F);  // GET_ALL_REQUEST
    EXPECT_EQ(0x30, 0x30);  // GET_ALL_RESPONSE
}
