cmake_minimum_required(VERSION 3.15)
project(hotrod-client-cpp VERSION 0.1.0 LANGUAGES CXX)

# Default to an optimized build (with debug symbols) so local builds surface
# the same optimizer/-Werror warnings as CI (which builds Release). Override
# with -DCMAKE_BUILD_TYPE=Debug for an unoptimized, easier-to-step build.
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE "RelWithDebInfo" CACHE STRING "Build type" FORCE)
endif()

# C++17 required
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# Compiler warnings
if(MSVC)
    add_compile_options(/W4 /WX)
else()
    add_compile_options(-Wall -Wextra -Werror -pedantic)
    # Enable _FORTIFY_SOURCE on optimized builds so glibc's fortified
    # warnings (e.g. warn_unused_result on system()) fire locally, matching
    # CI on distros that don't auto-enable it. It requires optimization, so
    # skip Debug (-O0); -U avoids redefinition warnings on distros that
    # already predefine it.
    add_compile_options($<$<NOT:$<CONFIG:Debug>>:-U_FORTIFY_SOURCE>
                        $<$<NOT:$<CONFIG:Debug>>:-D_FORTIFY_SOURCE=2>)
endif()

# --- Code coverage instrumentation (opt-in) ---------------------------------
# Configure with -DENABLE_COVERAGE=ON to build gcov-instrumented binaries; pair it
# with the `coverage` / `coverage-diff` targets defined at the end of this file.
# Off by default, so normal and CI builds are completely unaffected.
option(ENABLE_COVERAGE "Build with code-coverage instrumentation (--coverage)" OFF)
if(ENABLE_COVERAGE)
    if(MSVC)
        message(FATAL_ERROR "ENABLE_COVERAGE is only supported with GCC/Clang (gcov), not MSVC")
    endif()
    # Coverage needs an unoptimized build for accurate line<->statement mapping.
    # Force Debug so the warnings block's _FORTIFY_SOURCE define is skipped (it is
    # gated on non-Debug, and errors under -O0 "requires optimization"; we cannot
    # simply append -U_FORTIFY_SOURCE because CMake de-duplicates it) and we inherit
    # -O0 -g from the Debug config.
    set(CMAKE_BUILD_TYPE "Debug" CACHE STRING "Build type" FORCE)
    message(STATUS "Code coverage instrumentation ENABLED - forcing Debug build type (--coverage)")
    add_compile_options(--coverage)
    add_link_options(--coverage)
endif()

# Find dependencies
find_package(OpenSSL REQUIRED)

# Library source files
set(SOURCES
    src/codec/Codec.cpp
    src/codec/HeaderCodec.cpp
    src/auth/SCRAM.cpp
    src/auth/SaslAuthenticator.cpp
    src/topology/TopologyInfo.cpp
    src/hash/MurmurHash3.cpp
    src/hash/ConsistentHash.cpp
    src/transport/Connection.cpp
    src/transport/MultiplexedConnection.cpp
    src/operations/RemoteCache.cpp
)

# Create library
add_library(hotrod-client STATIC ${SOURCES})

target_include_directories(hotrod-client
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:include>
    PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src
)

target_link_libraries(hotrod-client
    PUBLIC
        OpenSSL::SSL
        OpenSSL::Crypto
)

# Platform-specific libraries
if(WIN32)
    target_link_libraries(hotrod-client PUBLIC ws2_32)
endif()

# Testing
enable_testing()
find_package(GTest)

if(GTest_FOUND)
    # Unit tests
    add_executable(unit_tests
        tests/unit/CodecTest.cpp
        tests/unit/HeaderCodecTest.cpp
        tests/unit/SCRAMTest.cpp
        # tests/unit/TopologyInfoTest.cpp  # Removed - uses deprecated parseTopologyUpdate()
        tests/unit/MurmurHash3Test.cpp
        tests/unit/ConsistentHashTest.cpp
        tests/unit/PingTest.cpp
        tests/unit/GetTest.cpp
        tests/unit/GetWithMetadataTest.cpp
        tests/unit/PutTest.cpp
        tests/unit/RemoveTest.cpp
        tests/unit/RemoveWithVersionTest.cpp
        tests/unit/ReplaceWithVersionTest.cpp
        tests/unit/PutIfAbsentTest.cpp
        tests/unit/ReplaceTest.cpp
        tests/unit/ContainsKeyTest.cpp
        tests/unit/BulkOpsTest.cpp
        tests/unit/HashAwareRoutingTest.cpp
        tests/unit/ErrorHandlingTest.cpp
        tests/unit/ServerSelectionTest.cpp
        tests/unit/AuthCodecTest.cpp
        tests/unit/HotRodURITest.cpp
        tests/unit/SaslAuthenticatorTest.cpp
        tests/unit/SaslMechanismsTest.cpp
        tests/unit/TlsConnectionTest.cpp
    )

    target_link_libraries(unit_tests
        PRIVATE
            hotrod-client
            GTest::gtest
            GTest::gtest_main
    )

    # TlsConnectionTest reads PEM fixtures by absolute path (no working-dir
    # assumption); the server side links OpenSSL directly.
    target_compile_definitions(unit_tests PRIVATE
        TLS_FIXTURE_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/tls")
    target_link_libraries(unit_tests PRIVATE OpenSSL::SSL OpenSSL::Crypto)

    add_test(NAME UnitTests COMMAND unit_tests)

    # Copy test scripts and configs to build directory
    file(COPY ${CMAKE_SOURCE_DIR}/scripts
         DESTINATION ${CMAKE_BINARY_DIR}
         FILE_PERMISSIONS OWNER_READ OWNER_WRITE OWNER_EXECUTE
                          GROUP_READ GROUP_EXECUTE
                          WORLD_READ WORLD_EXECUTE)

    file(COPY ${CMAKE_SOURCE_DIR}/test-configs
         DESTINATION ${CMAKE_BINARY_DIR})

    # Integration tests: they use POSIX APIs (popen/pclose), bash scripts and
    # Docker to drive a real Infinispan server, so they are only built on
    # non-Windows platforms. They are excluded from CI ctest runs via the
    # "integration" label regardless.
    if(NOT WIN32)
    add_executable(ping_integration_tests
        tests/integration/PingIntegrationTest.cpp
    )

    add_executable(get_integration_tests
        tests/integration/GetIntegrationTest.cpp
    )

    add_executable(getwithmetadata_integration_tests
        tests/integration/GetWithMetadataIntegrationTest.cpp
    )

    add_executable(put_integration_tests
        tests/integration/PutIntegrationTest.cpp
    )

    add_executable(remove_integration_tests
        tests/integration/RemoveIntegrationTest.cpp
    )

    add_executable(removewithversion_integration_tests
        tests/integration/RemoveWithVersionIntegrationTest.cpp
    )

    add_executable(replacewithversion_integration_tests
        tests/integration/ReplaceWithVersionIntegrationTest.cpp
    )

    add_executable(putifabsent_integration_tests
        tests/integration/PutIfAbsentIntegrationTest.cpp
    )

    add_executable(replace_integration_tests
        tests/integration/ReplaceIntegrationTest.cpp
    )

    add_executable(containskey_integration_tests
        tests/integration/ContainsKeyIntegrationTest.cpp
    )

    add_executable(errorhandling_integration_tests
        tests/integration/ErrorHandlingIntegrationTest.cpp
    )

    # Bulk operations (PUT_ALL / GET_ALL) end-to-end (single server)
    add_executable(bulkops_integration_tests
        tests/integration/BulkOpsIntegrationTest.cpp
    )

    # Hot Rod URI end-to-end (single server) — fromUri parse->connect->op chain
    add_executable(fromuri_integration_tests
        tests/integration/FromUriIntegrationTest.cpp
    )

    # Topology integration tests (multi-server cluster)
    add_executable(topology_integration_tests
        tests/integration/TopologyChangeTest.cpp
    )

    # Concurrent clients test (single server, BASIC intelligence)
    add_executable(concurrent_clients_tests
        tests/integration/ConcurrentClientsTest.cpp
    )

    target_link_libraries(ping_integration_tests
        PRIVATE
            hotrod-client
            GTest::gtest
            # Note: NOT gtest_main - we provide our own main()
    )

    target_link_libraries(get_integration_tests
        PRIVATE
            hotrod-client
            GTest::gtest
            # Note: NOT gtest_main - we provide our own main()
    )

    target_link_libraries(getwithmetadata_integration_tests
        PRIVATE
            hotrod-client
            GTest::gtest
            # Note: NOT gtest_main - we provide our own main()
    )

    target_link_libraries(put_integration_tests
        PRIVATE
            hotrod-client
            GTest::gtest
            # Note: NOT gtest_main - we provide our own main()
    )

    target_link_libraries(remove_integration_tests
        PRIVATE
            hotrod-client
            GTest::gtest
            # Note: NOT gtest_main - we provide our own main()
    )

    target_link_libraries(removewithversion_integration_tests
        PRIVATE
            hotrod-client
            GTest::gtest
            # Note: NOT gtest_main - we provide our own main()
    )

    target_link_libraries(replacewithversion_integration_tests
        PRIVATE
            hotrod-client
            GTest::gtest
            # Note: NOT gtest_main - we provide our own main()
    )

    target_link_libraries(putifabsent_integration_tests
        PRIVATE
            hotrod-client
            GTest::gtest
            # Note: NOT gtest_main - we provide our own main()
    )

    target_link_libraries(replace_integration_tests
        PRIVATE
            hotrod-client
            GTest::gtest
            # Note: NOT gtest_main - we provide our own main()
    )

    target_link_libraries(containskey_integration_tests
        PRIVATE
            hotrod-client
            GTest::gtest
            # Note: NOT gtest_main - we provide our own main()
    )

    target_link_libraries(errorhandling_integration_tests
        PRIVATE
            hotrod-client
            GTest::gtest
            # Note: NOT gtest_main - we provide our own main()
    )

    target_link_libraries(bulkops_integration_tests
        PRIVATE
            hotrod-client
            GTest::gtest
            # Note: NOT gtest_main - we provide our own main()
    )

    target_link_libraries(topology_integration_tests
        PRIVATE
            hotrod-client
            GTest::gtest
            # Note: NOT gtest_main - we provide our own main()
    )

    target_link_libraries(concurrent_clients_tests
        PRIVATE
            hotrod-client
            GTest::gtest
            # Note: NOT gtest_main - we provide our own main()
    )

    # Hash-aware routing integration tests
    add_executable(hash_aware_routing_integration_tests
        tests/integration/HashAwareRoutingIntegrationTest.cpp
    )

    target_link_libraries(hash_aware_routing_integration_tests
        PRIVATE
            hotrod-client
            GTest::gtest
            # Note: NOT gtest_main - we provide our own main()
    )

    # Concurrent multi-server integration tests
    add_executable(concurrent_multiserver_tests
        tests/integration/ConcurrentMultiServerTest.cpp
    )

    target_link_libraries(concurrent_multiserver_tests
        PRIVATE
            hotrod-client
            GTest::gtest
            # Note: NOT gtest_main - we provide our own main()
    )

    # RetryView (Step 11b user-decided retry) integration tests (multi-server)
    add_executable(retryview_integration_tests
        tests/integration/RetryViewIntegrationTest.cpp
    )

    target_link_libraries(retryview_integration_tests
        PRIVATE
            hotrod-client
            GTest::gtest
            # Note: NOT gtest_main - we provide our own main()
    )

    # Ping keyless-op retry (Step 11c) integration tests (multi-server)
    add_executable(pingretry_integration_tests
        tests/integration/PingRetryIntegrationTest.cpp
    )

    target_link_libraries(pingretry_integration_tests
        PRIVATE
            hotrod-client
            GTest::gtest
            # Note: NOT gtest_main - we provide our own main()
    )

    # Multi-server seed list — runtime failover (issue #12) integration tests (multi-server)
    add_executable(multiseed_integration_tests
        tests/integration/MultiSeedIntegrationTest.cpp
    )

    target_link_libraries(multiseed_integration_tests
        PRIVATE
            hotrod-client
            GTest::gtest
            # Note: NOT gtest_main - we provide our own main()
    )

    # Server-authenticated TLS integration tests (TLS-enabled single server, #18)
    add_executable(tls_integration_tests
        tests/integration/TlsIntegrationTest.cpp
    )

    target_link_libraries(tls_integration_tests
        PRIVATE
            hotrod-client
            GTest::gtest
            # Note: NOT gtest_main - we provide our own main()
    )

    # SASL/SCRAM authentication integration tests (auth-enabled single server)
    add_executable(auth_integration_tests
        tests/integration/AuthIntegrationTest.cpp
    )

    target_link_libraries(auth_integration_tests
        PRIVATE
            hotrod-client
            GTest::gtest
            # Note: NOT gtest_main - we provide our own main()
    )

    # Mutual TLS integration tests (client cert required, no SASL; #10 coverage)
    add_executable(mutual_tls_integration_tests
        tests/integration/MutualTlsIntegrationTest.cpp
    )

    target_link_libraries(mutual_tls_integration_tests
        PRIVATE
            hotrod-client
            GTest::gtest
            # Note: NOT gtest_main - we provide our own main()
    )

    # SASL EXTERNAL over mutual TLS integration tests (cert identity; #10 coverage)
    add_executable(external_auth_integration_tests
        tests/integration/ExternalAuthIntegrationTest.cpp
    )

    target_link_libraries(external_auth_integration_tests
        PRIVATE
            hotrod-client
            GTest::gtest
            # Note: NOT gtest_main - we provide our own main()
    )

    target_link_libraries(fromuri_integration_tests
        PRIVATE
            hotrod-client
            GTest::gtest
            # Note: NOT gtest_main - we provide our own main()
    )

    add_test(NAME PingIntegrationTests COMMAND ping_integration_tests)
    add_test(NAME GetIntegrationTests COMMAND get_integration_tests)
    add_test(NAME GetWithMetadataIntegrationTests COMMAND getwithmetadata_integration_tests)
    add_test(NAME PutIntegrationTests COMMAND put_integration_tests)
    add_test(NAME RemoveIntegrationTests COMMAND remove_integration_tests)
    add_test(NAME RemoveWithVersionIntegrationTests COMMAND removewithversion_integration_tests)
    add_test(NAME ReplaceWithVersionIntegrationTests COMMAND replacewithversion_integration_tests)
    add_test(NAME PutIfAbsentIntegrationTests COMMAND putifabsent_integration_tests)
    add_test(NAME ReplaceIntegrationTests COMMAND replace_integration_tests)
    add_test(NAME ContainsKeyIntegrationTests COMMAND containskey_integration_tests)
    add_test(NAME ErrorHandlingIntegrationTests COMMAND errorhandling_integration_tests)
    add_test(NAME BulkOpsIntegrationTests COMMAND bulkops_integration_tests)
    add_test(NAME FromUriIntegrationTests COMMAND fromuri_integration_tests)
    add_test(NAME TopologyIntegrationTests COMMAND topology_integration_tests)
    add_test(NAME ConcurrentClientsTests COMMAND concurrent_clients_tests)
    add_test(NAME HashAwareRoutingIntegrationTests COMMAND hash_aware_routing_integration_tests)
    add_test(NAME ConcurrentMultiServerTests COMMAND concurrent_multiserver_tests)
    add_test(NAME RetryViewIntegrationTests COMMAND retryview_integration_tests)
    add_test(NAME PingRetryIntegrationTests COMMAND pingretry_integration_tests)
    add_test(NAME MultiSeedIntegrationTests COMMAND multiseed_integration_tests)
    add_test(NAME AuthIntegrationTests COMMAND auth_integration_tests)
    add_test(NAME TlsIntegrationTests COMMAND tls_integration_tests)
    add_test(NAME MutualTlsIntegrationTests COMMAND mutual_tls_integration_tests)
    add_test(NAME ExternalAuthIntegrationTests COMMAND external_auth_integration_tests)

    # Set working directory so scripts can be found
    set_tests_properties(PingIntegrationTests PROPERTIES
        WORKING_DIRECTORY ${CMAKE_BINARY_DIR}
        LABELS "integration;docker"
    )
    set_tests_properties(GetIntegrationTests PROPERTIES
        WORKING_DIRECTORY ${CMAKE_BINARY_DIR}
        LABELS "integration;docker"
    )
    set_tests_properties(GetWithMetadataIntegrationTests PROPERTIES
        WORKING_DIRECTORY ${CMAKE_BINARY_DIR}
        LABELS "integration;docker"
    )
    set_tests_properties(PutIntegrationTests PROPERTIES
        WORKING_DIRECTORY ${CMAKE_BINARY_DIR}
        LABELS "integration;docker"
    )
    set_tests_properties(RemoveIntegrationTests PROPERTIES
        WORKING_DIRECTORY ${CMAKE_BINARY_DIR}
        LABELS "integration;docker"
    )
    set_tests_properties(RemoveWithVersionIntegrationTests PROPERTIES
        WORKING_DIRECTORY ${CMAKE_BINARY_DIR}
        LABELS "integration;docker"
    )
    set_tests_properties(ReplaceWithVersionIntegrationTests PROPERTIES
        WORKING_DIRECTORY ${CMAKE_BINARY_DIR}
        LABELS "integration;docker"
    )
    set_tests_properties(PutIfAbsentIntegrationTests PROPERTIES
        WORKING_DIRECTORY ${CMAKE_BINARY_DIR}
        LABELS "integration;docker"
    )
    set_tests_properties(ReplaceIntegrationTests PROPERTIES
        WORKING_DIRECTORY ${CMAKE_BINARY_DIR}
        LABELS "integration;docker"
    )
    set_tests_properties(ContainsKeyIntegrationTests PROPERTIES
        WORKING_DIRECTORY ${CMAKE_BINARY_DIR}
        LABELS "integration;docker"
    )
    set_tests_properties(BulkOpsIntegrationTests PROPERTIES
        WORKING_DIRECTORY ${CMAKE_BINARY_DIR}
        LABELS "integration;docker"
    )
    set_tests_properties(ErrorHandlingIntegrationTests PROPERTIES
        WORKING_DIRECTORY ${CMAKE_BINARY_DIR}
        LABELS "integration;docker"
    )
    set_tests_properties(FromUriIntegrationTests PROPERTIES
        WORKING_DIRECTORY ${CMAKE_BINARY_DIR}
        LABELS "integration;docker"
    )
    set_tests_properties(TopologyIntegrationTests PROPERTIES
        WORKING_DIRECTORY ${CMAKE_BINARY_DIR}
        LABELS "integration;docker;topology;multi-server"
    )
    set_tests_properties(ConcurrentClientsTests PROPERTIES
        WORKING_DIRECTORY ${CMAKE_BINARY_DIR}
        LABELS "integration;docker;concurrent"
    )
    set_tests_properties(HashAwareRoutingIntegrationTests PROPERTIES
        WORKING_DIRECTORY ${CMAKE_BINARY_DIR}
        LABELS "integration;docker;topology;multi-server;hash-aware"
    )
    set_tests_properties(ConcurrentMultiServerTests PROPERTIES
        WORKING_DIRECTORY ${CMAKE_BINARY_DIR}
        LABELS "integration;docker;concurrent;multi-server"
    )
    set_tests_properties(RetryViewIntegrationTests PROPERTIES
        WORKING_DIRECTORY ${CMAKE_BINARY_DIR}
        LABELS "integration;docker;topology;multi-server;retry"
    )
    set_tests_properties(PingRetryIntegrationTests PROPERTIES
        WORKING_DIRECTORY ${CMAKE_BINARY_DIR}
        LABELS "integration;docker;topology;multi-server;retry"
    )
    set_tests_properties(MultiSeedIntegrationTests PROPERTIES
        WORKING_DIRECTORY ${CMAKE_BINARY_DIR}
        LABELS "integration;docker;topology;multi-server;failover"
    )
    set_tests_properties(AuthIntegrationTests PROPERTIES
        WORKING_DIRECTORY ${CMAKE_BINARY_DIR}
        LABELS "integration;docker;auth"
    )
    set_tests_properties(TlsIntegrationTests PROPERTIES
        WORKING_DIRECTORY ${CMAKE_BINARY_DIR}
        LABELS "integration;docker;tls"
    )
    set_tests_properties(MutualTlsIntegrationTests PROPERTIES
        WORKING_DIRECTORY ${CMAKE_BINARY_DIR}
        LABELS "integration;docker;tls;mutual-tls"
    )
    set_tests_properties(ExternalAuthIntegrationTests PROPERTIES
        WORKING_DIRECTORY ${CMAKE_BINARY_DIR}
        LABELS "integration;docker;auth;tls;mutual-tls"
    )

    # Fail fast if a suite hangs (e.g. a server/CLI-version regression stalls a
    # subprocess) instead of letting one stuck test burn the whole CI job budget.
    set_tests_properties(
        PingIntegrationTests GetIntegrationTests GetWithMetadataIntegrationTests
        PutIntegrationTests RemoveIntegrationTests RemoveWithVersionIntegrationTests
        ReplaceWithVersionIntegrationTests PutIfAbsentIntegrationTests ReplaceIntegrationTests
        ContainsKeyIntegrationTests ErrorHandlingIntegrationTests BulkOpsIntegrationTests
        FromUriIntegrationTests
        TopologyIntegrationTests
        ConcurrentClientsTests HashAwareRoutingIntegrationTests ConcurrentMultiServerTests
        RetryViewIntegrationTests PingRetryIntegrationTests MultiSeedIntegrationTests
        AuthIntegrationTests TlsIntegrationTests
        MutualTlsIntegrationTests ExternalAuthIntegrationTests
        PROPERTIES TIMEOUT 300
    )
    endif()  # NOT WIN32 (integration tests)

    message(STATUS "Google Test found - unit tests enabled (integration tests: non-Windows only)")
else()
    message(WARNING "Google Test not found - tests disabled")
endif()

# Documentation
# `cmake --build <dir> --target docs` renders the AsciiDoc user guide to
# documentation/_build/index.html. It just wraps scripts/build-docs.sh (the
# single source of truth, shared with CI), so it is a no-configure convenience,
# not part of the default build. Needs asciidoctor on PATH.
find_program(ASCIIDOCTOR_EXECUTABLE asciidoctor)
if(ASCIIDOCTOR_EXECUTABLE)
    add_custom_target(docs
        COMMAND ${CMAKE_COMMAND} -E env bash
                ${CMAKE_SOURCE_DIR}/scripts/build-docs.sh
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
        COMMENT "Rendering user guide to documentation/_build/index.html"
        VERBATIM
        USES_TERMINAL
    )
    message(STATUS "asciidoctor found - 'docs' target enabled")
else()
    message(STATUS "asciidoctor not found - 'docs' target disabled (gem install asciidoctor)")
endif()

# Code coverage reports (opt-in; requires -DENABLE_COVERAGE=ON at configure time).
#
#   cmake -S . -B build-cov -DENABLE_COVERAGE=ON
#   cmake --build build-cov                           # instrumented binaries
#   ctest --test-dir build-cov                        # run tests -> .gcda data
#   cmake --build build-cov --target coverage         # full report (summary+HTML+XML)
#   cmake --build build-cov --target coverage-diff    # patch coverage vs a base branch
#
# `coverage`       overall report for src/ + include/hotrod via gcovr: a terminal
#                  summary, HTML at build-cov/coverage/index.html, and a Cobertura
#                  coverage.xml (the input diff-cover consumes).
# `coverage-diff`  coverage of ONLY the lines changed vs COVERAGE_DIFF_BASE
#                  (default origin/main) via diff-cover; HTML at coverage/patch.html.
#                  Set -DCOVERAGE_DIFF_THRESHOLD=<pct> to fail below a patch %.
# `coverage-reset` delete stale .gcda counters before a fresh run.
#
# Run the tests yourself first (ctest, or a subset) so a report reflects exactly the
# suites you ran — integration suites need Docker. These targets only aggregate the
# data; they do not build or run tests.
if(ENABLE_COVERAGE)
    find_program(GCOVR_EXECUTABLE gcovr)
    find_program(DIFF_COVER_EXECUTABLE diff-cover)

    set(COVERAGE_DIFF_BASE "origin/main" CACHE STRING
        "Base git ref that coverage-diff compares the working branch against")
    set(COVERAGE_DIFF_THRESHOLD "0" CACHE STRING
        "Fail coverage-diff when patch line coverage is below this percent (0 = report only)")

    # Shared gcovr invocation: project sources only (relative to the source root),
    # excluding the tests. Positional arg is the search root for the .gcda data.
    set(_gcovr_common
        --root ${CMAKE_SOURCE_DIR}
        ${CMAKE_BINARY_DIR}
        --filter src/
        --filter include/hotrod/
        --exclude tests/
        # Run gcov serially. With many .gcda in one directory (e.g. a full ctest
        # run), parallel gcov workers race on the intermediate *.gcov.json.gz files
        # they write into the shared working dir, which surfaces as gcovr's
        # "Output file ... doesn't exist but no error from GCOV detected"
        # (a SanityCheckError that --gcov-ignore-errors cannot catch). Serial is
        # slower but reliable.
        -j 1
        # Work around GCC bug 68080: gcov can emit a negative hit count on a branch
        # line, which gcovr treats as fatal by default. Downgrade it to a per-file
        # warning so the report still generates (the affected counts are unreliable
        # but rare). https://gcc.gnu.org/bugzilla/show_bug.cgi?id=68080
        --gcov-ignore-parse-errors negative_hits.warn_once_per_file)

    if(GCOVR_EXECUTABLE)
        add_custom_target(coverage
            COMMAND ${CMAKE_COMMAND} -E make_directory ${CMAKE_BINARY_DIR}/coverage
            COMMAND ${GCOVR_EXECUTABLE} ${_gcovr_common}
                    --print-summary
                    --html-details ${CMAKE_BINARY_DIR}/coverage/index.html
                    --xml ${CMAKE_BINARY_DIR}/coverage.xml
            WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
            COMMENT "Coverage: terminal summary + coverage/index.html + coverage.xml"
            VERBATIM USES_TERMINAL)
        message(STATUS "gcovr found - 'coverage' target enabled")
    else()
        message(STATUS "gcovr not found - 'coverage'/'coverage-diff' disabled (pip install gcovr)")
    endif()

    if(GCOVR_EXECUTABLE AND DIFF_COVER_EXECUTABLE)
        # Refresh the XML, then report coverage of only the changed lines. Runs from
        # the source root so diff-cover can shell out to `git diff`; gcovr's absolute
        # --root keeps the XML paths repo-relative, which is what diff-cover matches.
        add_custom_target(coverage-diff
            # Create the report dir so diff-cover's --format html:... can write it
            # even when coverage-diff is run standalone (without the coverage target).
            COMMAND ${CMAKE_COMMAND} -E make_directory ${CMAKE_BINARY_DIR}/coverage
            COMMAND ${GCOVR_EXECUTABLE} ${_gcovr_common} --xml ${CMAKE_BINARY_DIR}/coverage.xml
            COMMAND ${DIFF_COVER_EXECUTABLE} ${CMAKE_BINARY_DIR}/coverage.xml
                    --compare-branch=${COVERAGE_DIFF_BASE}
                    --format html:${CMAKE_BINARY_DIR}/coverage/patch.html
                    --fail-under=${COVERAGE_DIFF_THRESHOLD}
            WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
            COMMENT "Patch coverage vs ${COVERAGE_DIFF_BASE} (diff-cover) -> coverage/patch.html"
            VERBATIM USES_TERMINAL)
        message(STATUS "diff-cover found - 'coverage-diff' target enabled")
    elseif(GCOVR_EXECUTABLE)
        message(STATUS "diff-cover not found - 'coverage-diff' disabled (pip install diff-cover)")
    endif()

    add_custom_target(coverage-reset
        COMMAND find ${CMAKE_BINARY_DIR} -name "*.gcda" -delete
        COMMENT "Deleting stale .gcda counters for a clean coverage run"
        VERBATIM)
endif()

# Installation
install(TARGETS hotrod-client
    EXPORT hotrod-client-targets
    LIBRARY DESTINATION lib
    ARCHIVE DESTINATION lib
    RUNTIME DESTINATION bin
)

install(DIRECTORY include/ DESTINATION include)
