#include "hotrod/RemoteCache.h"
#include "hotrod/RetryView.h"
#include "hotrod/Codec.h"
#include "hotrod/HotRodClientException.h"
#include "hotrod/ServerSelection.h"
#include "hotrod/HotRodURI.h"
#include <stdexcept>
#include <set>
#include <algorithm>

namespace hotrod
{
   namespace
   {
      // Rethrow a failed Response's error, enriching a HotRodClientException with
      // the union of nodes tried across this and prior attempts so a caller can
      // feed e.triedNodes back as the next attempt's exclusion set. Non-HotRod
      // exceptions propagate unchanged. Always throws.
      [[noreturn]] void rethrowWithTriedNodes(std::exception_ptr eptr,
                                              const std::vector<ServerAddress> &tried,
                                              const std::vector<ServerAddress> &excluded)
      {
         try
         {
            std::rethrow_exception(eptr);
         }
         catch (HotRodClientException &e)
         {
            e.triedNodes = unionNodes(unionNodes(excluded, tried), e.triedNodes);
            throw;
         }
      }
   } // namespace

   std::shared_ptr<MultiplexedConnection> RemoteCache::makeSeedConnection(const ServerAddress &addr)
   {
      auto topologyCallback = [this](const TopologyInfo &topo, const std::string &cacheName)
      {
         this->handleTopologyUpdate(topo, cacheName);
      };
      return std::make_shared<MultiplexedConnection>(addr.host, addr.port, topologyCallback);
   }

   RemoteCache::RemoteCache(const std::string &host, uint16_t port)
       : host_(host), port_(port), seeds_{{host, port}}, cacheName_(""),
         protocolVersion_(Protocol::VERSION_41),
         clientIntelligence_(ClientIntelligence::BASIC)
   {
      connection_ = makeSeedConnection(seeds_.front());
   }

   RemoteCache::RemoteCache(const std::string &host, uint16_t port, const std::string &cacheName)
       : host_(host), port_(port), seeds_{{host, port}}, cacheName_(cacheName),
         protocolVersion_(Protocol::VERSION_41),
         clientIntelligence_(ClientIntelligence::BASIC)
   {
      connection_ = makeSeedConnection(seeds_.front());
   }

   std::unique_ptr<RemoteCache> RemoteCache::fromUri(const std::string &uri,
                                                     const std::string &cacheName)
   {
      // Pure parse + validation (throws on anything malformed or unsupported).
      const HotRodURI parsed = HotRodURI::parse(uri);

      // All hosts become seed servers with startup + runtime failover (issue #12).
      // The first is the bootstrap connection; the full list is retained for
      // failover (see RemoteCache::seeds_ / connect() / tryConnectSeeds).
      const ServerAddress &seed = parsed.seed();
      auto cache = std::make_unique<RemoteCache>(seed.host, seed.port, cacheName);
      cache->seeds_ = parsed.servers;  // legal: fromUri is a RemoteCache member

      if (parsed.clientIntelligence)
      {
         cache->setClientIntelligence(*parsed.clientIntelligence);
      }
      if (parsed.protocolVersion)
      {
         cache->setProtocolVersion(*parsed.protocolVersion);
      }
      // Authentication is enabled when the URI carries any auth signal: a
      // mechanism, credentials, or an OAUTHBEARER token. EXTERNAL (identity from
      // the client cert) and OAUTHBEARER (token) need no username, so the gate is
      // not "username present". The mechanism defaults to SCRAM-SHA-256 and is
      // validated at connect() (SaslAuthenticator).
      if (parsed.saslMechanism || parsed.username || parsed.token)
      {
         Authentication auth;
         auth.enabled = true;
         if (parsed.username) auth.username = *parsed.username;
         if (parsed.password) auth.password = *parsed.password;
         if (parsed.token) auth.token = *parsed.token;
         if (parsed.saslMechanism) auth.mechanism = *parsed.saslMechanism;
         cache->setAuthentication(auth);
      }

      // TLS: the hotrods:// scheme enables it; the PEM TLS keys (ca_file /
      // sni_host_name / ssl_hostname_validation and the mutual-TLS client_cert_file
      // / client_key_file / client_key_password) are carried in parsed.tls (#18).
      if (parsed.tls)
      {
         cache->setTls(*parsed.tls);
      }

      return cache;
   }

   RemoteCache::~RemoteCache()
   {
      if (isConnected())
      {
         disconnect();
      }
   }

   void RemoteCache::connect()
   {
      // Startup failover (issue #12): try each configured seed in order until one
      // connects. The pre-built connection_ serves seeds_[0]; the rest are built
      // fresh on demand. The first success becomes the bootstrap connection_.
      // Runs before any read loop / concurrent op, so the connection_ assignment
      // only needs the lock to pair cleanly with the locked reads elsewhere.
      std::vector<std::string> failures;
      for (size_t i = 0; i < seeds_.size(); ++i)
      {
         std::shared_ptr<MultiplexedConnection> candidate =
             (i == 0) ? connection_ : makeSeedConnection(seeds_[i]);
         candidate->setProtocolVersion(protocolVersion_);
         candidate->setClientIntelligence(clientIntelligence_);
         candidate->setAuthentication(auth_);
         candidate->setTls(tls_);
         try
         {
            candidate->connect();
         }
         catch (const std::exception &e)
         {
            failures.push_back(seeds_[i].host + ":" + std::to_string(seeds_[i].port) +
                               " (" + e.what() + ")");
            continue;
         }
         {
            std::lock_guard<std::mutex> lock(stateMutex_);
            connection_ = candidate;
            host_ = seeds_[i].host;
            port_ = seeds_[i].port;
            active_ = true;  // enable runtime seed failover (issue #12)
         }
         return;
      }

      // Every seed was unreachable. Report them all so a bad connection string is
      // diagnosable (the Java client tolerates this and defers to the first op; we
      // keep connect()'s "establish >=1 connection or throw" contract).
      std::string msg = "Hot Rod connect failed: all seed servers unreachable:";
      for (const auto &f : failures)
         msg += " " + f + ";";
      throw HotRodClientException(msg, FailurePhase::BeforeSend);
   }

   void RemoteCache::disconnect()
   {
      // Copy the bootstrap connection out under the lock (it can be reassigned by
      // runtime failover), then close() OUTSIDE the lock: close() joins the read
      // loop, which may be blocked in handleTopologyUpdate waiting on stateMutex_.
      std::shared_ptr<MultiplexedConnection> conn;
      {
         std::lock_guard<std::mutex> lock(stateMutex_);
         active_ = false;  // stop runtime seed failover; ops after disconnect fail
         conn = connection_;
      }
      if (conn)
         conn->close();
   }

   bool RemoteCache::isConnected() const
   {
      std::lock_guard<std::mutex> lock(stateMutex_);
      return connection_ && connection_->isConnected();
   }

   void RemoteCache::handleTopologyUpdate(const TopologyInfo &topo, const std::string & /*cacheName*/)
   {
      // Runs on a connection's read-loop thread. Guard the routing/pool state
      // against user/retry threads in selectServerForKey (slice 4). cleanup below
      // runs with the lock held (it must not re-lock).
      std::lock_guard<std::mutex> lock(stateMutex_);

      // Update topology
      topology_ = topo;

      // If hash topology is present, update consistent hash
      if (clientIntelligence_ == ClientIntelligence::HASH_DISTRIBUTION_AWARE)
      {
         consistentHash_.updateFromTopology(topo);
      }

      // Clean up connections to servers no longer in topology
      cleanupStaleConnections();
   }

   std::future<void> RemoteCache::ping()
   {
      return pingImpl(RetryContext{});
   }

   std::future<void> RemoteCache::pingImpl(const RetryContext &ctx)
   {
      // Build request body (empty for PING)
      ByteArray requestBody;

      auto bodyParser = [](uint8_t status, Connection *conn, uint8_t /*protocolVersion*/, int32_t /*flags*/) -> std::any
      {
         if (status != 0x00)
         {
            throw HotRodClientException("PING failed with status: " + std::to_string(status),
                                        FailurePhase::ServerError, status);
         }
         // PING response body (Protocol 3.0+):
         // - key_type (media_type)
         // - value_type (media_type)
         // - server_version (u1)
         // - op_count (vint)
         // - supported_opcodes (u2 array)
         //
         // We need to consume the ENTIRE response body to clear the socket buffer!

         // Read key_type media_type (at minimum: type_indicator=1 byte)
         ByteArray keyType = conn->receive(1);
         uint8_t keyTypeIndicator = keyType[0];

         // If not NONE (0), read param_count and params
         if (keyTypeIndicator != 0)
         {
            // Read predefined_id or custom_string based on indicator
            if (keyTypeIndicator == 1)
            { // predefined
               // Read vint predefined_id
               while (true)
               {
                  ByteArray b = conn->receive(1);
                  if ((b[0] & 0x80) == 0)
                     break;
               }
            }
            else if (keyTypeIndicator == 2)
            { // custom
               // Read lp_string (vint length + bytes)
               VInt len = 0;
               while (true)
               {
                  ByteArray b = conn->receive(1);
                  if ((b[0] & 0x80) == 0)
                  {
                     len = b[0]; // simplified
                     break;
                  }
               }
               if (len > 0)
                  conn->receive(len);
            }
            // Read param_count (vint)
            VInt paramCount = 0;
            while (true)
            {
               ByteArray b = conn->receive(1);
               if ((b[0] & 0x80) == 0)
               {
                  paramCount = b[0]; // simplified
                  break;
               }
            }
            (void)paramCount; // TODO: Read params if paramCount > 0
         }

         // Read value_type media_type (same structure as key_type)
         ByteArray valType = conn->receive(1);
         uint8_t valTypeIndicator = valType[0];
         if (valTypeIndicator != 0)
         {
            if (valTypeIndicator == 1)
            {
               while (true)
               {
                  ByteArray b = conn->receive(1);
                  if ((b[0] & 0x80) == 0)
                     break;
               }
            }
            else if (valTypeIndicator == 2)
            {
               VInt len = 0;
               while (true)
               {
                  ByteArray b = conn->receive(1);
                  if ((b[0] & 0x80) == 0)
                  {
                     len = b[0];
                     break;
                  }
               }
               if (len > 0)
                  conn->receive(len);
            }
            VInt paramCount = 0;
            while (true)
            {
               ByteArray b = conn->receive(1);
               if ((b[0] & 0x80) == 0)
               {
                  paramCount = b[0];
                  break;
               }
            }
            (void)paramCount; // TODO: Read params if paramCount > 0
         }

         // Read server_version (1 byte)
         conn->receive(1);

         // Read op_count (vint)
         VInt opCount = 0;
         while (true)
         {
            ByteArray b = conn->receive(1);
            opCount = (opCount << 7) | (b[0] & 0x7F);
            if ((b[0] & 0x80) == 0)
               break;
         }

         // Read supported_opcodes array (opCount * 2 bytes each = u2)
         if (opCount > 0)
         {
            conn->receive(opCount * 2);
         }

         return {}; // PING doesn't return data
      };

      // PING is keyless: select any reachable server (auto before-send failover
      // across the whole cluster, minus ctx.excludeNodes), recording tried nodes.
      std::vector<ServerAddress> tried;
      std::shared_ptr<MultiplexedConnection> conn = selectAnyServer(ctx, &tried);

      auto responseFuture = conn->execute(requestBody, 0x17, 0x18, bodyParser, cacheName_);

      // Transform Response → void. On failure enrich the exception with the union
      // of excluded + tried nodes so a caller can feed it back via excluding(e).
      return std::async(std::launch::deferred,
                        [conn, responseFuture = std::move(responseFuture),
                         tried = std::move(tried),
                         excluded = ctx.excludeNodes]() mutable
                        {
                           Response resp = responseFuture.get();
                           if (resp.error)
                              rethrowWithTriedNodes(resp.error, tried, excluded);
                           // Success - return void
                        });
   }

   std::future<std::optional<ByteArray>> RemoteCache::get(const ByteArray &key)
   {
      return getImpl(key, RetryContext{});
   }

   std::future<std::optional<ByteArray>> RemoteCache::getImpl(const ByteArray &key, const RetryContext &ctx)
   {
      // Build request body (just the key)
      ByteArray requestBody;
      Codec::writeByteArray(requestBody, key);

      // Define body parser (runs in read thread)
      auto bodyParser = [](uint8_t status, Connection *conn, uint8_t /*protocolVersion*/, int32_t /*flags*/) -> std::any
      {
         if (status == 0x01 || status == 0x02)
         {
            // Key not found
            return {};
         }
         if (status != 0x00)
         {
            throw HotRodClientException("GET failed with status: " + std::to_string(status),
                                        FailurePhase::ServerError, status);
         }

         // Read value (lp_bytes: vInt length + bytes)
         return conn->receiveByteArray();
      };

      // Select connection (hash-aware routing or default), recording tried nodes
      std::vector<ServerAddress> tried;
      std::shared_ptr<MultiplexedConnection> conn = selectServerForKey(key, ctx, &tried);

      // Execute and get Response future
      auto responseFuture = conn->execute(
          requestBody,
          0x03, // GET_REQUEST
          0x04, // GET_RESPONSE
          bodyParser,
          cacheName_);

      // Transform Response → std::optional<ByteArray>
      return std::async(std::launch::deferred,
                        [conn, responseFuture = std::move(responseFuture),
                         tried = std::move(tried),
                         excluded = ctx.excludeNodes]() mutable -> std::optional<ByteArray>
                        {
                           Response resp = responseFuture.get();

                           if (resp.error)
                           {
                              rethrowWithTriedNodes(resp.error, tried, excluded);
                           }

                           if (resp.status == 0x00 && resp.body.has_value())
                           {
                              return std::any_cast<ByteArray>(resp.body);
                           }

                           return std::nullopt;
                        });
   }

   std::future<std::optional<EntryWithMetadata>> RemoteCache::getWithMetadata(const ByteArray &key)
   {
      return getWithMetadataImpl(key, RetryContext{});
   }

   std::future<std::optional<EntryWithMetadata>> RemoteCache::getWithMetadataImpl(const ByteArray &key, const RetryContext &ctx)
   {
      // Build request body (just the key) - identical to GET
      ByteArray requestBody;
      Codec::writeByteArray(requestBody, key);

      // Define body parser (runs in read thread)
      auto bodyParser = [](uint8_t status, Connection *conn, uint8_t /*protocolVersion*/, int32_t /*flags*/) -> std::any
      {
         if (status == 0x01 || status == 0x02)
         {
            // Key not found
            return {};
         }
         if (status != 0x00)
         {
            throw HotRodClientException("GET_WITH_METADATA failed with status: " + std::to_string(status),
                                        FailurePhase::ServerError, status);
         }

         // On success the body is: entry_metadata (flag + optional expiration + version)
         // followed by the value as lp_bytes.
         EntryWithMetadata entry;
         entry.metadata = conn->receiveMetadata();
         entry.value = conn->receiveByteArray();
         return entry;
      };

      // Select connection (hash-aware routing or default), recording tried nodes
      std::vector<ServerAddress> tried;
      std::shared_ptr<MultiplexedConnection> conn = selectServerForKey(key, ctx, &tried);

      // Execute and get Response future
      auto responseFuture = conn->execute(
          requestBody,
          0x1B, // GET_WITH_METADATA_REQUEST
          0x1C, // GET_WITH_METADATA_RESPONSE
          bodyParser,
          cacheName_);

      // Transform Response → std::optional<EntryWithMetadata>
      return std::async(std::launch::deferred,
                        [conn, responseFuture = std::move(responseFuture),
                         tried = std::move(tried),
                         excluded = ctx.excludeNodes]() mutable -> std::optional<EntryWithMetadata>
                        {
                           Response resp = responseFuture.get();

                           if (resp.error)
                           {
                              rethrowWithTriedNodes(resp.error, tried, excluded);
                           }

                           if (resp.status == 0x00 && resp.body.has_value())
                           {
                              return std::any_cast<EntryWithMetadata>(resp.body);
                           }

                           return std::nullopt;
                        });
   }

   std::future<std::optional<EntryWithMetadata>> RemoteCache::put(const ByteArray &key, const ByteArray &value,
                                                          uint64_t lifespan, uint64_t maxIdle, bool previousValue)
   {
      return putImpl(key, value, lifespan, maxIdle, previousValue, RetryContext{});
   }

   std::future<std::optional<EntryWithMetadata>> RemoteCache::putImpl(const ByteArray &key, const ByteArray &value,
                                                          uint64_t lifespan, uint64_t maxIdle, bool previousValue,
                                                          const RetryContext &ctx)
   {
      // Build PUT request body
      // Encode request header + key + expiration + value
      ByteArray requestBody;
      // Write key as lp_bytes (vInt length + bytes)
      Codec::writeByteArray(requestBody, key);

      // Write expiration parameters (time_units byte + optional lifespan/maxIdle)
      // Time units encoding (per Protocol 3.0+):
      // - High nibble (bits 4-7): lifespan time unit
      // - Low nibble (bits 0-3): maxIdle time unit
      // - 0x00 = SECONDS, 0x07 = DEFAULT (infinite/server default)
      // - If unit < 0x07, the duration (vLong) follows

      uint8_t timeUnits = 0;
      if (lifespan == 0)
      {
         timeUnits |= (0x07 << 4); // DEFAULT (infinite)
      }
      else
      {
         timeUnits |= (0x00 << 4); // SECONDS
      }
      if (maxIdle == 0)
      {
         timeUnits |= 0x07; // DEFAULT (infinite)
      }
      else
      {
         timeUnits |= 0x00; // SECONDS
      }
      requestBody.push_back(timeUnits);

      // Write lifespan if not default
      if (lifespan > 0)
      {
         Codec::writeVLong(requestBody, lifespan);
      }

      // Write maxIdle if not default
      if (maxIdle > 0)
      {
         Codec::writeVLong(requestBody, maxIdle);
      }

      // Write value as lp_bytes (vInt length + bytes)
      Codec::writeByteArray(requestBody, value);

      // Define body parser (runs in read thread)
      auto bodyParser = [](uint8_t status, Connection *conn, uint8_t protocolVersion, int32_t /*flags*/) -> std::any
      {
         if (status == 0x03)
         {
            EntryWithMetadata entry;
            // SUCCESS_WITH_PREVIOUS - Protocol 4.0+ returns metadata + value
            if (protocolVersion >= Protocol::VERSION_40)
            {
               entry.metadata = conn->receiveMetadata();
            }  // Skip metadata for now
            entry.value = conn->receiveByteArray();  // Return just the value
            return entry;
         }
         // Status 0x00 (success, no previous) or other - no body
         return {};
      };
      // Execute
      std::vector<ServerAddress> tried;
      std::shared_ptr<MultiplexedConnection> conn = selectServerForKey(key, ctx, &tried);
      auto responseFuture = conn->execute(requestBody, 0x01, 0x02, bodyParser, cacheName_, (previousValue ? 1 : 0));
      // Transform Response → std::optional<ByteArray>
      return std::async(std::launch::deferred,
                        [conn, responseFuture = std::move(responseFuture),
                         tried = std::move(tried),
                         excluded = ctx.excludeNodes]() mutable -> std::optional<EntryWithMetadata>
                        {
                           Response resp = responseFuture.get();
                           if (resp.error)
                              rethrowWithTriedNodes(resp.error, tried, excluded);
                           if (resp.status != 0x00 && resp.status != 0x03)
                              throw HotRodClientException("PUT failed with status: " + std::to_string(resp.status),
                                                         FailurePhase::ServerError, resp.status,
                                                         unionNodes(excluded, tried));
                           if (resp.status == 0x03 && resp.body.has_value()) {
                              return std::any_cast<EntryWithMetadata>(resp.body);
                           }
                           return std::nullopt;
                        });
   }

   std::future<std::optional<EntryWithMetadata>> RemoteCache::remove(const ByteArray &key, bool previousValue)
   {
      return removeImpl(key, previousValue, RetryContext{});
   }

   std::future<std::optional<EntryWithMetadata>> RemoteCache::removeImpl(const ByteArray &key, bool previousValue,
                                                          const RetryContext &ctx)
   {
      // Build REMOVE request body
      ByteArray requestBody;

      // Write key as lp_bytes (vInt length + bytes)
      Codec::writeByteArray(requestBody, key);

      // Status codes:
      // 0x00 = SUCCESS (key existed, no previous value in response)
      // 0x01 = NOT_EXECUTED (operation not executed)
      // 0x02 = KEY_DOES_NOT_EXIST (key didn't exist)
      // 0x03 = SUCCESS_WITH_PREVIOUS (key existed, previous value in response)
      // 0x04 = NOT_EXECUTED_WITH_PREVIOUS

      // Define body parser (runs in read thread)
      auto bodyParser = [](uint8_t status, Connection *conn, uint8_t /*protocolVersion*/, int32_t /*flags*/) -> std::any
      {
         if (status == 0x03 || status == 0x04)
         {
            // SUCCESS_WITH_PREVIOUS - Protocol 4.0+ returns metadata + value
            EntryWithMetadata entry;
            entry.metadata = conn->receiveMetadata();
            entry.value = conn->receiveByteArray();
            return entry;
         }
         if (status == 0x00 || status == 0x01 || status == 0x02)
         {
            return {};
         }
         throw HotRodClientException("REMOVE failed with status: " + std::to_string(status),
                                     FailurePhase::ServerError, status);
      };

      // Execute
      std::vector<ServerAddress> tried;
      std::shared_ptr<MultiplexedConnection> conn = selectServerForKey(key, ctx, &tried);
      auto responseFuture = conn->execute(requestBody, 0x0B, 0x0C, bodyParser, cacheName_, (previousValue ? 1 : 0));

      // Transform Response → std::optional<ByteArray>
      return std::async(std::launch::deferred,
                        [conn, responseFuture = std::move(responseFuture),
                         tried = std::move(tried),
                         excluded = ctx.excludeNodes]() mutable -> std::optional<EntryWithMetadata>
                        {
                           Response resp = responseFuture.get();
                           if (resp.error)
                              rethrowWithTriedNodes(resp.error, tried, excluded);
                           if (resp.status == 0x03 && resp.body.has_value())
                              return std::any_cast<EntryWithMetadata>(resp.body);
                           return std::nullopt;
                        });
   }

   std::future<bool> RemoteCache::removeWithVersion(const ByteArray &key, int64_t version)
   {
      return removeWithVersionImpl(key, version, RetryContext{});
   }

   std::future<bool> RemoteCache::removeWithVersionImpl(const ByteArray &key, int64_t version,
                                                        const RetryContext &ctx)
   {
      // Build REMOVE_WITH_VERSION request body: key (lp_bytes) + version (8-byte
      // big-endian s8). Mirrors Java RemoveIfUnmodifiedOperation which appends
      // buf.writeLong(version) after the key.
      ByteArray requestBody;
      Codec::writeByteArray(requestBody, key);
      Codec::writeLong(requestBody, version);

      // Status codes (see Java VersionedOperationResponse.RspCode):
      // 0x00 = SUCCESS (removed)                         -> true
      // 0x01 = NOT_EXECUTED (version mismatch/modified)  -> false
      // 0x02 = KEY_DOES_NOT_EXIST                        -> false
      // 0x03 = SUCCESS_WITH_PREVIOUS                     -> true  (body present)
      // 0x04 = NOT_EXECUTED_WITH_PREVIOUS                -> false (body present)
      // The *_WITH_PREVIOUS variants only occur when FORCE_RETURN_VALUE is set
      // (not yet exposed). We drain their body defensively so the shared read
      // loop stays byte-aligned if that flag is added later.
      auto bodyParser = [](uint8_t status, Connection *conn, uint8_t /*protocolVersion*/, int32_t /*flags*/) -> std::any
      {
         if (status == 0x03 || status == 0x04)
         {
            EntryWithMetadata entry;
            entry.metadata = conn->receiveMetadata();
            entry.value = conn->receiveByteArray();
            return entry;
         }
         if (status == 0x00 || status == 0x01 || status == 0x02)
         {
            return {};
         }
         throw HotRodClientException("REMOVE_WITH_VERSION failed with status: " + std::to_string(status),
                                     FailurePhase::ServerError, status);
      };

      // Execute
      std::vector<ServerAddress> tried;
      std::shared_ptr<MultiplexedConnection> conn = selectServerForKey(key, ctx, &tried);
      auto responseFuture = conn->execute(requestBody, 0x0D, 0x0E, bodyParser, cacheName_);

      // Transform Response → bool (removed?). Success is 0x00 or 0x03, matching
      // Java's HotRodConstants.isSuccess / RspCode.isUpdated().
      return std::async(std::launch::deferred,
                        [conn, responseFuture = std::move(responseFuture),
                         tried = std::move(tried),
                         excluded = ctx.excludeNodes]() mutable -> bool
                        {
                           Response resp = responseFuture.get();
                           if (resp.error)
                              rethrowWithTriedNodes(resp.error, tried, excluded);
                           return resp.status == 0x00 || resp.status == 0x03;
                        });
   }

   std::future<bool> RemoteCache::replaceWithVersion(const ByteArray &key, const ByteArray &value,
                                                     int64_t version, uint64_t lifespan, uint64_t maxIdle)
   {
      return replaceWithVersionImpl(key, value, version, lifespan, maxIdle, RetryContext{});
   }

   std::future<bool> RemoteCache::replaceWithVersionImpl(const ByteArray &key, const ByteArray &value,
                                                     int64_t version, uint64_t lifespan, uint64_t maxIdle,
                                                     const RetryContext &ctx)
   {
      // Build REPLACE_WITH_VERSION request body:
      //   key (lp_bytes) + time_units (u1) + [lifespan vLong] + [maxIdle vLong]
      //   + version (8-byte big-endian s8) + value (lp_bytes)
      // Mirrors Java ReplaceIfUnmodifiedOperation, which writes the *same*
      // expiration params as PUT, then buf.writeLong(version), then the value.
      //
      // NOTE: The expiration byte packs the lifespan time unit in the HIGH
      // nibble and maxIdle in the LOW nibble (Java TimeUnitParam.encodeTimeUnits:
      // (encodedLifespan << 4) | encodedMaxIdle), identical to put(). The
      // hotrod40.ksy `replace_if_unmodified_request` has these nibbles flipped;
      // that is a schema bug — Java (authoritative) uses one shared encoder for
      // both PUT and replaceWithVersion.
      ByteArray requestBody;
      Codec::writeByteArray(requestBody, key);

      uint8_t timeUnits = 0;
      timeUnits |= (lifespan == 0 ? 0x07 : 0x00) << 4;  // high nibble: lifespan
      timeUnits |= (maxIdle == 0 ? 0x07 : 0x00);        // low nibble: maxIdle
      requestBody.push_back(timeUnits);
      if (lifespan > 0)
         Codec::writeVLong(requestBody, lifespan);
      if (maxIdle > 0)
         Codec::writeVLong(requestBody, maxIdle);

      Codec::writeLong(requestBody, version);
      Codec::writeByteArray(requestBody, value);

      // Status codes (see Java VersionedOperationResponse.RspCode):
      // 0x00 = SUCCESS (replaced)                        -> true
      // 0x01 = NOT_EXECUTED (version mismatch/modified)  -> false
      // 0x02 = KEY_DOES_NOT_EXIST                        -> false
      // 0x03 = SUCCESS_WITH_PREVIOUS                     -> true  (body present)
      // 0x04 = NOT_EXECUTED_WITH_PREVIOUS                -> false (body present)
      // The *_WITH_PREVIOUS variants only occur when FORCE_RETURN_VALUE is set
      // (not yet exposed). We drain their body defensively so the shared read
      // loop stays byte-aligned if that flag is added later.
      auto bodyParser = [](uint8_t status, Connection *conn, uint8_t /*protocolVersion*/, int32_t /*flags*/) -> std::any
      {
         if (status == 0x03 || status == 0x04)
         {
            EntryWithMetadata entry;
            entry.metadata = conn->receiveMetadata();
            entry.value = conn->receiveByteArray();
            return entry;
         }
         if (status == 0x00 || status == 0x01 || status == 0x02)
         {
            return {};
         }
         throw HotRodClientException("REPLACE_WITH_VERSION failed with status: " + std::to_string(status),
                                     FailurePhase::ServerError, status);
      };

      // Execute
      std::vector<ServerAddress> tried;
      std::shared_ptr<MultiplexedConnection> conn = selectServerForKey(key, ctx, &tried);
      auto responseFuture = conn->execute(requestBody, 0x09, 0x0A, bodyParser, cacheName_);

      // Transform Response → bool (replaced?). Success is 0x00 or 0x03, matching
      // Java's HotRodConstants.isSuccess / RspCode.isUpdated().
      return std::async(std::launch::deferred,
                        [conn, responseFuture = std::move(responseFuture),
                         tried = std::move(tried),
                         excluded = ctx.excludeNodes]() mutable -> bool
                        {
                           Response resp = responseFuture.get();
                           if (resp.error)
                              rethrowWithTriedNodes(resp.error, tried, excluded);
                           return resp.status == 0x00 || resp.status == 0x03;
                        });
   }

   std::future<std::optional<EntryWithMetadata>> RemoteCache::putIfAbsent(const ByteArray &key, const ByteArray &value,
                                                                          uint64_t lifespan, uint64_t maxIdle, bool previousValue)
   {
      return putIfAbsentImpl(key, value, lifespan, maxIdle, previousValue, RetryContext{});
   }

   std::future<std::optional<EntryWithMetadata>> RemoteCache::putIfAbsentImpl(const ByteArray &key, const ByteArray &value,
                                                                          uint64_t lifespan, uint64_t maxIdle, bool previousValue,
                                                                          const RetryContext &ctx)
   {
      // Build PUT_IF_ABSENT request body: identical layout to PUT
      //   key (lp_bytes) + time_units (u1) + [lifespan vLong] + [maxIdle vLong]
      //   + value (lp_bytes)
      // Mirrors Java PutIfAbsentOperation (extends AbstractKeyValueOperation, so
      // the same key/expiration/value encoder PUT uses).
      ByteArray requestBody;
      Codec::writeByteArray(requestBody, key);

      uint8_t timeUnits = 0;
      timeUnits |= (lifespan == 0 ? 0x07 : 0x00) << 4;  // high nibble: lifespan
      timeUnits |= (maxIdle == 0 ? 0x07 : 0x00);        // low nibble: maxIdle
      requestBody.push_back(timeUnits);
      if (lifespan > 0)
         Codec::writeVLong(requestBody, lifespan);
      if (maxIdle > 0)
         Codec::writeVLong(requestBody, maxIdle);

      Codec::writeByteArray(requestBody, value);

      // Status codes:
      // 0x00 = SUCCESS (stored, key was absent)          -> nullopt
      // 0x01 = NOT_EXECUTED (key already existed)         -> nullopt (no body)
      // 0x04 = NOT_EXECUTED_WITH_PREVIOUS                 -> existing entry (body)
      // The *_WITH_PREVIOUS variant only occurs when FORCE_RETURN_VALUE is set
      // (via previousValue). We drain 0x03/0x04 bodies defensively so the shared
      // read loop stays byte-aligned.
      auto bodyParser = [](uint8_t status, Connection *conn, uint8_t /*protocolVersion*/, int32_t /*flags*/) -> std::any
      {
         if (status == 0x03 || status == 0x04)
         {
            EntryWithMetadata entry;
            entry.metadata = conn->receiveMetadata();
            entry.value = conn->receiveByteArray();
            return entry;
         }
         if (status == 0x00 || status == 0x01 || status == 0x02)
         {
            return {};
         }
         throw HotRodClientException("PUT_IF_ABSENT failed with status: " + std::to_string(status),
                                     FailurePhase::ServerError, status);
      };

      std::vector<ServerAddress> tried;
      std::shared_ptr<MultiplexedConnection> conn = selectServerForKey(key, ctx, &tried);
      auto responseFuture = conn->execute(requestBody, 0x05, 0x06, bodyParser, cacheName_, (previousValue ? 1 : 0));

      // Transform Response → optional<EntryWithMetadata>: the existing entry that
      // blocked storage, if returned; nullopt when stored (or no body present).
      return std::async(std::launch::deferred,
                        [conn, responseFuture = std::move(responseFuture),
                         tried = std::move(tried),
                         excluded = ctx.excludeNodes]() mutable -> std::optional<EntryWithMetadata>
                        {
                           Response resp = responseFuture.get();
                           if (resp.error)
                              rethrowWithTriedNodes(resp.error, tried, excluded);
                           if ((resp.status == 0x03 || resp.status == 0x04) && resp.body.has_value())
                              return std::any_cast<EntryWithMetadata>(resp.body);
                           return std::nullopt;
                        });
   }

   std::future<std::optional<EntryWithMetadata>> RemoteCache::replace(const ByteArray &key, const ByteArray &value,
                                                                      uint64_t lifespan, uint64_t maxIdle, bool previousValue)
   {
      return replaceImpl(key, value, lifespan, maxIdle, previousValue, RetryContext{});
   }

   std::future<std::optional<EntryWithMetadata>> RemoteCache::replaceImpl(const ByteArray &key, const ByteArray &value,
                                                                      uint64_t lifespan, uint64_t maxIdle, bool previousValue,
                                                                      const RetryContext &ctx)
   {
      // Build REPLACE request body: identical layout to PUT
      //   key (lp_bytes) + time_units (u1) + [lifespan vLong] + [maxIdle vLong]
      //   + value (lp_bytes)
      // Mirrors Java ReplaceOperation (extends AbstractKeyValueOperation).
      ByteArray requestBody;
      Codec::writeByteArray(requestBody, key);

      uint8_t timeUnits = 0;
      timeUnits |= (lifespan == 0 ? 0x07 : 0x00) << 4;  // high nibble: lifespan
      timeUnits |= (maxIdle == 0 ? 0x07 : 0x00);        // low nibble: maxIdle
      requestBody.push_back(timeUnits);
      if (lifespan > 0)
         Codec::writeVLong(requestBody, lifespan);
      if (maxIdle > 0)
         Codec::writeVLong(requestBody, maxIdle);

      Codec::writeByteArray(requestBody, value);

      // Status codes:
      // 0x00 = SUCCESS (replaced)                         -> nullopt
      // 0x01 = NOT_EXECUTED (key did not exist)           -> nullopt (no body)
      // 0x03 = SUCCESS_WITH_PREVIOUS                      -> previous entry (body)
      // The *_WITH_PREVIOUS variant only occurs when FORCE_RETURN_VALUE is set
      // (via previousValue). We drain 0x03/0x04 bodies defensively.
      auto bodyParser = [](uint8_t status, Connection *conn, uint8_t /*protocolVersion*/, int32_t /*flags*/) -> std::any
      {
         if (status == 0x03 || status == 0x04)
         {
            EntryWithMetadata entry;
            entry.metadata = conn->receiveMetadata();
            entry.value = conn->receiveByteArray();
            return entry;
         }
         if (status == 0x00 || status == 0x01 || status == 0x02)
         {
            return {};
         }
         throw HotRodClientException("REPLACE failed with status: " + std::to_string(status),
                                     FailurePhase::ServerError, status);
      };

      std::vector<ServerAddress> tried;
      std::shared_ptr<MultiplexedConnection> conn = selectServerForKey(key, ctx, &tried);
      auto responseFuture = conn->execute(requestBody, 0x07, 0x08, bodyParser, cacheName_, (previousValue ? 1 : 0));

      // Transform Response → optional<EntryWithMetadata>: the replaced (previous)
      // entry, if returned; nullopt when nothing was replaced (or no body).
      return std::async(std::launch::deferred,
                        [conn, responseFuture = std::move(responseFuture),
                         tried = std::move(tried),
                         excluded = ctx.excludeNodes]() mutable -> std::optional<EntryWithMetadata>
                        {
                           Response resp = responseFuture.get();
                           if (resp.error)
                              rethrowWithTriedNodes(resp.error, tried, excluded);
                           if ((resp.status == 0x03 || resp.status == 0x04) && resp.body.has_value())
                              return std::any_cast<EntryWithMetadata>(resp.body);
                           return std::nullopt;
                        });
   }

   std::future<bool> RemoteCache::containsKey(const ByteArray &key)
   {
      return containsKeyImpl(key, RetryContext{});
   }

   std::future<bool> RemoteCache::containsKeyImpl(const ByteArray &key, const RetryContext &ctx)
   {
      // Build CONTAINS_KEY request body (just the key), like GET.
      ByteArray requestBody;
      Codec::writeByteArray(requestBody, key);

      // The response carries no body — only the status. Java ContainsKeyOperation
      // returns !isNotExist(status) && isSuccess(status).
      // 0x00 = SUCCESS (key exists)     -> true
      // 0x01 = NOT_EXECUTED             -> false
      // 0x02 = KEY_DOES_NOT_EXIST       -> false
      auto bodyParser = [](uint8_t status, Connection * /*conn*/, uint8_t /*protocolVersion*/, int32_t /*flags*/) -> std::any
      {
         if (status == 0x00 || status == 0x01 || status == 0x02)
         {
            return {};
         }
         throw HotRodClientException("CONTAINS_KEY failed with status: " + std::to_string(status),
                                     FailurePhase::ServerError, status);
      };

      std::vector<ServerAddress> tried;
      std::shared_ptr<MultiplexedConnection> conn = selectServerForKey(key, ctx, &tried);
      auto responseFuture = conn->execute(requestBody, 0x0F, 0x10, bodyParser, cacheName_);

      // Transform Response → bool (key present?). Success is 0x00.
      return std::async(std::launch::deferred,
                        [conn, responseFuture = std::move(responseFuture),
                         tried = std::move(tried),
                         excluded = ctx.excludeNodes]() mutable -> bool
                        {
                           Response resp = responseFuture.get();
                           if (resp.error)
                              rethrowWithTriedNodes(resp.error, tried, excluded);
                           return resp.status == 0x00;
                        });
   }

   std::vector<std::pair<std::shared_ptr<MultiplexedConnection>, std::vector<ByteArray>>>
   RemoteCache::groupKeysByConnection(const std::vector<ByteArray> &keys, const RetryContext &ctx,
                                      std::vector<ServerAddress> *triedOut)
   {
      // Group keys by the connection that serves them. Each key is routed through
      // the single-key selector: in HASH_DISTRIBUTION_AWARE mode that is the key's
      // primary owner (with the usual exclusion / proxy / seed fallback), so keys
      // group by owner exactly like Java HotRodBulkOperation.gatherOperations; in
      // BASIC / no-topology mode every key resolves to the bootstrap connection, so
      // the groups collapse to one (a single request). Connections are pooled, so
      // repeated routing to the same owner returns the same shared_ptr — we dedup on
      // the raw pointer. Routing runs before any send, so a BeforeSend throw here is
      // safe (nothing has been dispatched yet).
      std::vector<std::pair<std::shared_ptr<MultiplexedConnection>, std::vector<ByteArray>>> groups;
      std::map<MultiplexedConnection *, size_t> indexByConn;
      std::vector<ServerAddress> tried;

      for (const auto &key : keys)
      {
         std::vector<ServerAddress> keyTried;
         std::shared_ptr<MultiplexedConnection> conn = selectServerForKey(key, ctx, &keyTried);
         tried = unionNodes(tried, keyTried);

         auto it = indexByConn.find(conn.get());
         if (it == indexByConn.end())
         {
            indexByConn.emplace(conn.get(), groups.size());
            groups.push_back({conn, {key}});
         }
         else
         {
            groups[it->second].second.push_back(key);
         }
      }

      if (triedOut)
         *triedOut = tried;
      return groups;
   }

   std::future<void> RemoteCache::putAll(const std::map<ByteArray, ByteArray> &entries,
                                         uint64_t lifespan, uint64_t maxIdle)
   {
      return putAllImpl(entries, lifespan, maxIdle, RetryContext{});
   }

   std::future<void> RemoteCache::putAllImpl(const std::map<ByteArray, ByteArray> &entries,
                                             uint64_t lifespan, uint64_t maxIdle,
                                             const RetryContext &ctx)
   {
      // Empty map → nothing to send (Java issues no sub-ops either).
      if (entries.empty())
         return std::async(std::launch::deferred, [] {});

      // Expiration byte shared by every sub-request, identical to put(): lifespan
      // unit in the HIGH nibble, maxIdle in the LOW nibble; 0x07 = DEFAULT (no
      // duration vLong follows). Java PutAllOperation uses the same encoder.
      uint8_t timeUnits = 0;
      timeUnits |= (lifespan == 0 ? 0x07 : 0x00) << 4;
      timeUnits |= (maxIdle == 0 ? 0x07 : 0x00);

      // Each PUT_ALL sub-response carries no body (Void); any non-success status is
      // an error, surfaced via resp.error below.
      auto bodyParser = [](uint8_t status, Connection * /*conn*/, uint8_t /*protocolVersion*/, int32_t /*flags*/) -> std::any
      {
         if (status != 0x00)
            throw HotRodClientException("PUT_ALL failed with status: " + std::to_string(status),
                                        FailurePhase::ServerError, status);
         return {};
      };

      // Partition keys by owner, then scatter one PUT_ALL per owner. Grouping (and
      // thus any routing failure) happens before the first send.
      std::vector<ByteArray> keyVec;
      keyVec.reserve(entries.size());
      for (const auto &kv : entries)
         keyVec.push_back(kv.first);

      std::vector<ServerAddress> tried;
      auto groups = groupKeysByConnection(keyVec, ctx, &tried);

      std::vector<std::shared_ptr<MultiplexedConnection>> conns;
      std::vector<std::future<Response>> responses;
      conns.reserve(groups.size());
      responses.reserve(groups.size());
      for (auto &group : groups)
      {
         ByteArray body;
         body.push_back(timeUnits);
         if (lifespan > 0)
            Codec::writeVLong(body, lifespan);
         if (maxIdle > 0)
            Codec::writeVLong(body, maxIdle);
         Codec::writeVInt(body, static_cast<VInt>(group.second.size()));
         for (const auto &key : group.second)
         {
            Codec::writeByteArray(body, key);
            Codec::writeByteArray(body, entries.at(key));
         }
         conns.push_back(group.first);
         responses.push_back(group.first->execute(body, 0x2D, 0x2E, bodyParser, cacheName_));
      }

      // Gather: wait on every sub-op and fail the whole op if any failed (matching
      // Java's aggregate). conns is captured to keep the connections alive.
      return std::async(std::launch::deferred,
                        [conns = std::move(conns), responses = std::move(responses),
                         tried = std::move(tried), excluded = ctx.excludeNodes]() mutable
                        {
                           std::exception_ptr firstError;
                           for (auto &rf : responses)
                           {
                              Response resp = rf.get();
                              if (resp.error && !firstError)
                                 firstError = resp.error;
                           }
                           if (firstError)
                              rethrowWithTriedNodes(firstError, tried, excluded);
                        });
   }

   std::future<std::map<ByteArray, ByteArray>> RemoteCache::getAll(const std::set<ByteArray> &keys)
   {
      return getAllImpl(keys, RetryContext{});
   }

   std::future<std::map<ByteArray, ByteArray>> RemoteCache::getAllImpl(const std::set<ByteArray> &keys,
                                                                       const RetryContext &ctx)
   {
      if (keys.empty())
         return std::async(std::launch::deferred, [] { return std::map<ByteArray, ByteArray>{}; });

      // Each GET_ALL sub-response body is: entry_count (vInt) + (key lp_bytes,
      // value lp_bytes)*. Keys absent from the cache are simply omitted (not an
      // error). The whole body is consumed so the shared read loop stays aligned.
      auto bodyParser = [](uint8_t status, Connection *conn, uint8_t /*protocolVersion*/, int32_t /*flags*/) -> std::any
      {
         if (status != 0x00)
            throw HotRodClientException("GET_ALL failed with status: " + std::to_string(status),
                                        FailurePhase::ServerError, status);
         std::map<ByteArray, ByteArray> part;
         VInt count = conn->receiveVInt();
         for (VInt i = 0; i < count; ++i)
         {
            ByteArray k = conn->receiveByteArray();
            ByteArray v = conn->receiveByteArray();
            part.emplace(std::move(k), std::move(v));
         }
         return part;
      };

      // Partition keys by owner, then scatter one GET_ALL per owner and merge the
      // per-owner result maps (the partitions are disjoint, so no key collisions).
      std::vector<ByteArray> keyVec(keys.begin(), keys.end());
      std::vector<ServerAddress> tried;
      auto groups = groupKeysByConnection(keyVec, ctx, &tried);

      std::vector<std::shared_ptr<MultiplexedConnection>> conns;
      std::vector<std::future<Response>> responses;
      conns.reserve(groups.size());
      responses.reserve(groups.size());
      for (auto &group : groups)
      {
         ByteArray body;
         Codec::writeVInt(body, static_cast<VInt>(group.second.size()));
         for (const auto &key : group.second)
            Codec::writeByteArray(body, key);
         conns.push_back(group.first);
         responses.push_back(group.first->execute(body, 0x2F, 0x30, bodyParser, cacheName_));
      }

      return std::async(std::launch::deferred,
                        [conns = std::move(conns), responses = std::move(responses),
                         tried = std::move(tried), excluded = ctx.excludeNodes]() mutable
                            -> std::map<ByteArray, ByteArray>
                        {
                           std::map<ByteArray, ByteArray> result;
                           std::exception_ptr firstError;
                           for (auto &rf : responses)
                           {
                              Response resp = rf.get();
                              if (resp.error)
                              {
                                 if (!firstError)
                                    firstError = resp.error;
                                 continue;
                              }
                              if (resp.body.has_value())
                              {
                                 auto part = std::any_cast<std::map<ByteArray, ByteArray>>(resp.body);
                                 for (auto &kv : part)
                                    result.emplace(kv.first, kv.second);
                              }
                           }
                           if (firstError)
                              rethrowWithTriedNodes(firstError, tried, excluded);
                           return result;
                        });
   }

   RetryView RemoteCache::excluding(std::vector<ServerAddress> excludeNodes)
   {
      return RetryView(*this, RetryContext{std::move(excludeNodes)});
   }

   RetryView RemoteCache::excluding(const HotRodClientException &e)
   {
      return RetryView(*this, RetryContext{e.triedNodes});
   }

   std::shared_ptr<MultiplexedConnection> RemoteCache::selectServerForKey(const ByteArray &key,
                                                          const RetryContext &ctx,
                                                          std::vector<ServerAddress> *triedOut)
   {
      // Guard the routing/pool state against concurrent topology callbacks on the
      // read-loop thread (handleTopologyUpdate). Held across connection
      // acquisition (getConnectionForServer, which may connect()); the caller runs
      // the actual request on the returned connection *after* the lock is
      // released. The shared_ptr keeps that connection alive even if a topology
      // update evicts it from the pool meanwhile (slice 4).
      std::lock_guard<std::mutex> lock(stateMutex_);

      // If hash-aware routing is enabled and hash topology is available
      if (clientIntelligence_ == ClientIntelligence::HASH_DISTRIBUTION_AWARE &&
          consistentHash_.hasHashTopology())
      {

         int segment = consistentHash_.getSegment(key);

         // Get all owners (primary + backups) for this key
         auto owners = consistentHash_.getOwners(key, topology_);

         if (!owners.empty())
         {
            // Build the ordered candidate list: owners first, then (when
            // proxyToNonOwner_ is set, D5) non-owner proxy fallback, minus any
            // excluded (already-tried) nodes. This routing decision is pure and
            // unit-tested (orderKeyCandidates); only the connection acquisition
            // below does I/O.
            std::vector<ServerAddress> ownerAddrs;
            ownerAddrs.reserve(owners.size());
            for (const auto *owner : owners)
               ownerAddrs.push_back({owner->host, owner->port});

            std::vector<ServerAddress> allAddrs;
            for (const auto &server : topology_.getServers())
               allAddrs.push_back({server.host, server.port});

            std::vector<ServerAddress> candidates =
                orderKeyCandidates(ownerAddrs, allAddrs, ctx.excludeNodes,
                                   proxyToNonOwner_);

            // Try each candidate in order, recording every node we attempt so
            // the caller can accumulate triedNodes across retries.
            std::vector<ServerAddress> tried;
            for (const auto &cand : candidates)
            {
               tried.push_back(cand);
               try
               {
                  // hashId is unused by getConnectionForServer (host:port only).
                  std::shared_ptr<MultiplexedConnection> conn =
                      getConnectionForServer(ServerInfo(cand.host, cand.port, 0));
                  if (triedOut)
                     *triedOut = tried;
                  return conn;
               }
               catch (const std::exception &e)
               {
                  fprintf(stderr, "[WARN] Failed to connect to %s:%u: %s\n",
                          cand.host.c_str(), cand.port, e.what());
                  // Continue to next candidate
               }
            }

            // No candidate was reachable. Nothing was sent (BeforeSend). An
            // owner is "exhausted" if it was tried on this attempt or excluded
            // (tried on a prior attempt); ownersExhausted holds iff that covers
            // every owner — i.e. further retry can only reach a proxy.
            auto attempted = [&](const ServerAddress &a) {
               return std::find(tried.begin(), tried.end(), a) != tried.end() ||
                      std::find(ctx.excludeNodes.begin(), ctx.excludeNodes.end(), a) !=
                          ctx.excludeNodes.end();
            };
            bool ownersExhausted = true;
            for (const auto &o : ownerAddrs)
               if (!attempted(o))
               {
                  ownersExhausted = false;
                  break;
               }

            // Seed fallback (issue #12): every known server is unreachable → try
            // the configured seeds to re-bootstrap. Gated on:
            //  - proxyToNonOwner_: a seed serving a non-owned key is a proxy,
            //    exactly what proxyToNonOwner=false forbids (D5); when off we keep
            //    the ownersExhausted throw instead of falling back to a seed.
            //  - !tried.empty(): only fall back when we actually attempted and
            //    failed to reach a server. If every candidate was *excluded* by the
            //    caller (nothing tried), honor that exhaustion rather than rescuing
            //    via a seed that may alias an excluded server (see selectAnyServer).
            if (proxyToNonOwner_ && !tried.empty())
            {
               if (auto conn = tryConnectSeeds(ctx.excludeNodes, tried))
               {
                  if (triedOut)
                     *triedOut = tried;
                  return conn;
               }
            }

            fprintf(stderr, "[WARN] No servers available for segment %d\n", segment);
            if (triedOut)
               *triedOut = tried;
            throw HotRodClientException("No servers available in topology",
                                        FailurePhase::BeforeSend, std::nullopt,
                                        unionNodes(ctx.excludeNodes, tried),
                                        ownersExhausted);
         }
         else
         {
            fprintf(stderr, "[WARN] No owners found for key (segment %d), falling back to default connection\n", segment);
         }
      }

      // Fallback: no hash topology, or no owners for this key (incl. BASIC mode and
      // empty topology) → bootstrap via the seed list. tryConnectSeeds prefers the
      // live connection_, so the common case stays a no-op reuse (issue #12).
      std::vector<ServerAddress> tried;
      if (auto conn = tryConnectSeeds(ctx.excludeNodes, tried))
      {
         if (triedOut)
            *triedOut = tried;
         return conn;
      }
      if (triedOut)
         *triedOut = tried;
      throw HotRodClientException("No servers available (seed servers unreachable)",
                                  FailurePhase::BeforeSend, std::nullopt,
                                  unionNodes(ctx.excludeNodes, tried),
                                  /*ownersExhausted=*/false);
   }

   std::shared_ptr<MultiplexedConnection> RemoteCache::selectAnyServer(const RetryContext &ctx,
                                                          std::vector<ServerAddress> *triedOut)
   {
      // Same lock/lifetime discipline as selectServerForKey (slice 4): guard the
      // routing/pool state and keep the returned connection alive past the lock.
      std::lock_guard<std::mutex> lock(stateMutex_);

      std::vector<ServerAddress> allAddrs;
      for (const auto &server : topology_.getServers())
         allAddrs.push_back({server.host, server.port});

      std::vector<ServerAddress> tried;

      // Try known topology servers first (none if no topology received yet), minus
      // the exclusion set, in topology order. Reuses the pure, unit-tested
      // orderKeyCandidates() with an empty owner list (no key → no owners).
      if (!allAddrs.empty())
      {
         std::vector<ServerAddress> candidates =
             orderKeyCandidates({}, allAddrs, ctx.excludeNodes, true);
         if (candidates.empty())
         {
            // Topology is known but the caller excluded every server. Honor that —
            // do NOT rescue via a seed (a seed can alias an excluded server under a
            // different address, e.g. localhost vs. its topology container IP). This
            // is caller-driven exhaustion, distinct from "all servers unreachable".
            if (triedOut)
               *triedOut = tried;  // empty
            throw HotRodClientException("No servers available (all excluded)",
                                        FailurePhase::BeforeSend, std::nullopt,
                                        unionNodes(ctx.excludeNodes, tried),
                                        /*ownersExhausted=*/false);
         }
         for (const auto &cand : candidates)
         {
            tried.push_back(cand);
            try
            {
               std::shared_ptr<MultiplexedConnection> conn =
                   getConnectionForServer(ServerInfo(cand.host, cand.port, 0));
               if (triedOut)
                  *triedOut = tried;
               return conn;
            }
            catch (const std::exception &e)
            {
               fprintf(stderr, "[WARN] Failed to connect to %s:%u: %s\n",
                       cand.host.c_str(), cand.port, e.what());
               // Continue to next candidate
            }
         }
      }

      // No topology yet (e.g. the very first ping), or every topology server we were
      // allowed to try was unreachable → fall back to the configured seed list
      // (issue #12). tryConnectSeeds prefers the live connection_, so an early ping
      // before any topology still works via the bootstrap connection, as before.
      if (auto conn = tryConnectSeeds(ctx.excludeNodes, tried))
      {
         if (triedOut)
            *triedOut = tried;
         return conn;
      }

      // Nothing reachable. Nothing was sent (BeforeSend). ownersExhausted is always
      // false for a keyless op.
      fprintf(stderr, "[WARN] No servers available for keyless operation\n");
      if (triedOut)
         *triedOut = tried;
      throw HotRodClientException("No servers available (all topology members and "
                                  "seed servers unreachable)",
                                  FailurePhase::BeforeSend, std::nullopt,
                                  unionNodes(ctx.excludeNodes, tried),
                                  /*ownersExhausted=*/false);
   }

   std::shared_ptr<MultiplexedConnection> RemoteCache::tryConnectSeeds(
       const std::vector<ServerAddress> &exclude, std::vector<ServerAddress> &tried)
   {
      // Caller holds stateMutex_ (see header). Only (re)connect to seeds within the
      // connect()..disconnect() window. Outside it (before connect, after
      // disconnect) return the bootstrap connection_ unchanged so the op fails as it
      // did before this feature — never silently re-establish a connection.
      if (!active_)
         return connection_;

      // Fast path: reuse the live bootstrap
      // connection unless its own target is excluded or already tried this attempt
      // — so the happy path (empty topology / BASIC mode) does no new I/O.
      const ServerAddress current{host_, port_};
      auto inList = [](const std::vector<ServerAddress> &v, const ServerAddress &a) {
         return std::find(v.begin(), v.end(), a) != v.end();
      };
      if (connection_ && connection_->isConnected() &&
          !inList(exclude, current) && !inList(tried, current))
      {
         return connection_;
      }

      // Otherwise walk the configured seeds in order, minus excluded/already-tried
      // (reuses the pure, unit-tested ordering/dedup helper). The first reachable
      // seed is adopted as the new bootstrap connection_ so the next op's fast path
      // reuses it instead of re-probing a dead one (runtime failover, issue #12).
      const std::vector<ServerAddress> seedCands =
          orderKeyCandidates({}, seeds_, unionNodes(exclude, tried), true);
      for (const auto &seed : seedCands)
      {
         tried.push_back(seed);
         try
         {
            std::shared_ptr<MultiplexedConnection> conn =
                getConnectionForServer(ServerInfo(seed.host, seed.port, 0));
            connection_ = conn;
            host_ = seed.host;
            port_ = seed.port;
            return conn;
         }
         catch (const std::exception &e)
         {
            fprintf(stderr, "[WARN] Seed %s:%u unreachable: %s\n",
                    seed.host.c_str(), seed.port, e.what());
            // Continue to next seed
         }
      }
      return nullptr;
   }

   std::shared_ptr<MultiplexedConnection> RemoteCache::getConnectionForServer(const ServerInfo &server)
   {
      // Create connection pool key
      std::string poolKey = server.host + ":" + std::to_string(server.port);

      // Check if connection already exists in pool
      auto it = connectionPool_.find(poolKey);
      if (it != connectionPool_.end())
      {
         // Connection exists, check if it's still connected
         if (it->second->isConnected())
         {
            return it->second;
         }
         else
         {
            // Connection is dead, remove it and create a new one
            connectionPool_.erase(it);
            // Fall through to create new connection
         }
      }

      // Connection doesn't exist (or was removed), create new one

      auto topologyCallback = [this](const TopologyInfo &topo, const std::string &cacheName)
      {
         this->handleTopologyUpdate(topo, cacheName);
      };

      auto newConnection = std::make_shared<MultiplexedConnection>(server.host, server.port, topologyCallback);
      newConnection->setProtocolVersion(protocolVersion_);
      newConnection->setClientIntelligence(clientIntelligence_);
      newConnection->setAuthentication(auth_);
      newConnection->setTls(tls_);

      // connect() can throw if server is unreachable - let it propagate to caller
      newConnection->connect();

      connectionPool_[poolKey] = newConnection;

      return newConnection;
   }

   void RemoteCache::cleanupStaleConnections()
   {
      // Build set of current servers
      std::set<std::string> currentServers;
      for (const auto &server : topology_.getServers())
      {
         std::string key = server.host + ":" + std::to_string(server.port);
         currentServers.insert(key);
      }

      // Remove connections not in current topology
      auto it = connectionPool_.begin();
      while (it != connectionPool_.end())
      {
         if (currentServers.find(it->first) == currentServers.end())
         {
            it = connectionPool_.erase(it);
         }
         else
         {
            ++it;
         }
      }
   }

} // namespace hotrod
