# Test registration. Included from the root CMakeLists.txt with
# add_subdirectory(tests) when FUGHETTA_BUILD_TESTS is on; every target here is built
# only for that.
#
# A suite is `add_suite(<name> <source under tests/> [SERVICE] [TIMEOUT <s>]
# [ENVIRONMENT <var=value>...] <targets it links>)`; it produces `<name>-test`,
# registered with the same name, and links the testing layer, which brings
# every layer up to gateway. SERVICE suites start the built fughetta-service.
# Sources that need a script driver are registered directly with add_test.
#
# Test names are dotted: <layer>.<suite>, where <layer> is the directory under
# tests/ and matches the layer the suite exercises, so `ctest -R '^model\.'`
# selects a layer. Scripted registrations follow the same scheme.
#
# tests/platform/<system>.cmake adds the platform's own tests. TEST_ENVIRONMENT
# collects what every test sees.

# The scripted drivers look for their helpers beside the services, so test
# binaries keep the flat layout the root build has.
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")

find_package(ut CONFIG REQUIRED)
find_package(Python3 COMPONENTS Interpreter REQUIRED)
set(TEST_ENVIRONMENT
  "SOURCE_TOKEN=source-test-secret"
  "TMPDIR=${CMAKE_BINARY_DIR}" "TEMP=${CMAKE_BINARY_DIR}" "TMP=${CMAKE_BINARY_DIR}"
  "TEST_PYTHON=${Python3_EXECUTABLE}")
# Sanitized builds run the tests, and the services and helpers they start,
# with the stricter checks on; LeakSanitizer runs only on Linux.
if(CLANG_SANITIZER)
  # The shared testing library and each suite both register the same module
  # globals, so strict ordering reports their cross-module initializers.
  set(ASAN_OPTIONS "detect_stack_use_after_return=1:check_initialization_order=1")
  if(NOT TESTING_LIBRARY STREQUAL "SHARED")
    string(APPEND ASAN_OPTIONS ":strict_init_order=1")
  endif()
  if(CMAKE_HOST_SYSTEM_NAME STREQUAL "Linux")
    string(APPEND ASAN_OPTIONS ":detect_leaks=1")
  endif()
  list(APPEND TEST_ENVIRONMENT "ASAN_OPTIONS=${ASAN_OPTIONS}" "UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1")
endif()

# A shared testing library holds every layer whole. It precedes the layers on a
# suite's link line, so the suite resolves them there and pulls nothing from them.
add_library(testing ${TESTING_LIBRARY})
add_modules(testing testing support fixture launch)
# boost.ut's global module fragment differs per platform; the header itself is
# included in the module purview, as its module mode expects.
add_modules(testing testing/${PLATFORM_FAMILY} ut)
set_source_files_properties("${FUGHETTA_SOURCE}/testing/${PLATFORM_FAMILY}/ut.cppm" PROPERTIES
  COMPILE_DEFINITIONS BOOST_UT_CXX_MODULES=1 COMPILE_OPTIONS -Wno-include-angled-in-module-purview)
add_implementation(testing testing service)
set(TESTING_LAYERS core platform io model toolchain languages session gateway source worker host)
if(TESTING_LIBRARY STREQUAL "SHARED")
  string(JOIN "," TESTING_WHOLE ${TESTING_LAYERS})
  set_property(TARGET testing PROPERTY LINK_LIBRARY_OVERRIDE "WHOLE_ARCHIVE,${TESTING_WHOLE}")
  target_link_libraries(testing PUBLIC ${TESTING_LAYERS} Boost::ut)
else()
  target_link_libraries(testing PUBLIC gateway Boost::ut PRIVATE source)
endif()

function(add_suite NAME SOURCE)
  cmake_parse_arguments(PARSE_ARGV 2 SUITE "SERVICE" "TIMEOUT" "ENVIRONMENT")
  if(NOT SUITE_TIMEOUT)
    set(SUITE_TIMEOUT 120)
  endif()
  add_executable(${NAME}-test "${CMAKE_CURRENT_SOURCE_DIR}/${SOURCE}")
  target_link_libraries(${NAME}-test PRIVATE testing ${SUITE_UNPARSED_ARGUMENTS})
  if(SUITE_SERVICE)
    target_compile_definitions(${NAME}-test PRIVATE SERVICE_EXECUTABLE="$<TARGET_FILE:fughetta-service>")
    add_dependencies(${NAME}-test fughetta-service)
  endif()
  add_test(NAME ${NAME} COMMAND ${NAME}-test)
  set_tests_properties(${NAME} PROPERTIES TIMEOUT ${SUITE_TIMEOUT} ENVIRONMENT "${SUITE_ENVIRONMENT}")
endfunction()

## Suites

add_suite(model.allocation model/allocation.cpp)
add_suite(model.control model/control.cpp)
add_suite(core.async core/async.cpp)
add_suite(io.boundary io/boundary.cpp)
add_suite(gateway.cancel gateway/cancel.cpp)
add_suite(session.build session/build.cpp)
add_suite(languages.python languages/python.cpp)
add_suite(languages.typescript languages/typescript.cpp)
add_suite(languages.managed languages/managed.cpp)
add_suite(model.toolchain model/toolchain.cpp)
add_suite(session.tooling session/tooling.cpp)
add_suite(languages.bindings languages/bindings.cpp)
add_suite(gateway.config gateway/config.cpp)
add_suite(gateway.identity gateway/identity.cpp)
add_suite(gateway.enrollment gateway/enrollment.cpp)
add_suite(gateway.publicshards gateway/publicshards.cpp SERVICE)
add_test(NAME gateway.publicshards.r2 COMMAND gateway.publicshards-test r2)
set_tests_properties(gateway.publicshards.r2 PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 30)
add_suite(model.content model/content.cpp)
add_suite(session.delivery session/delivery.cpp)
add_suite(source.durability source/durability.cpp source)
add_suite(io.edge io/edge.cpp)
add_suite(io.websocket io/websocket.cpp)
add_suite(io.resolver io/resolver.cpp)
add_suite(platform.environment platform/environment.cpp)
add_suite(core.foundation core/foundation.cpp)
add_suite(core.mpmc core/mpmc.cpp)
add_suite(core.selector core/selector.cpp)
add_suite(gateway.fleet gateway/fleet.cpp)
add_suite(gateway.tools gateway/tools.cpp source worker)
add_suite(gateway.tools-units gateway/tools_units.cpp)
add_suite(gateway.backlog gateway/backlog.cpp)
add_suite(gateway.dispatch gateway/dispatch.cpp worker)
add_suite(gateway.front gateway/front.cpp)
add_suite(gateway.generation gateway/generation.cpp)
add_suite(platform.host platform/host.cpp ENVIRONMENT "HOST_TEST_VALUE=left=right")
add_suite(gateway.settings gateway/settings.cpp)
add_suite(gateway.meta gateway/meta.cpp)
add_suite(source.node source/node.cpp source unofficial::sqlite3::sqlite3)
add_suite(source.mail source/mail.cpp source unofficial::sqlite3::sqlite3)
add_suite(source.projection source/projection.cpp source)
add_suite(source.optimistic source/optimistic.cpp source unofficial::sqlite3::sqlite3)
add_suite(source.storage source/storage.cpp source)
add_suite(worker.executor worker/executor.cpp worker)
add_suite(worker.backend worker/backend.cpp worker)
# The language-server suites drive clice when it is found.
find_program(CLICE_TOOL clice)
if(CLICE_TOOL)
  set(CLICE_ENVIRONMENT "TEST_CLICE=${CLICE_TOOL}" "TEST_CXX=${CMAKE_CXX_COMPILER}")
  add_suite(languages.clice languages/clice.cpp ENVIRONMENT ${CLICE_ENVIRONMENT})
endif()
add_suite(languages.lsp languages/lsp.cpp ENVIRONMENT ${CLICE_ENVIRONMENT})
add_suite(source.server source/server.cpp source)

add_suite(system.analysis system/analysis.cpp source SERVICE TIMEOUT 600 ENVIRONMENT ${CLICE_ENVIRONMENT})

add_suite(system.workflow system/workflow.cpp SERVICE)
add_suite(system.lifecycle system/lifecycle.cpp SERVICE)
add_suite(system.startup system/startup.cpp SERVICE)
add_suite(system.recovery system/recovery.cpp SERVICE)
add_suite(system.projects system/projects.cpp SERVICE unofficial::sqlite3::sqlite3)

include("${CMAKE_CURRENT_SOURCE_DIR}/platform/${CMAKE_SYSTEM_NAME}.cmake")

## Data-driven replays

set(REPLAY_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/replay")
add_executable(mcp-replay-test replay/mcp.cpp)
target_link_libraries(mcp-replay-test PRIVATE testing re2::re2)
target_compile_definitions(mcp-replay-test PRIVATE REPLAY_ROOT="${REPLAY_ROOT}" REPLAY_BUILD_ROOT="${CMAKE_BINARY_DIR}"
  SERVICE_EXECUTABLE="$<TARGET_FILE:fughetta-service>")
add_dependencies(mcp-replay-test fughetta-service)

function(add_replay NAME TARGET)
  add_test(NAME "${NAME}" COMMAND "${TARGET}" ${ARGN})
  set_tests_properties("${NAME}" PROPERTIES LABELS replay ENVIRONMENT "${TEST_ENVIRONMENT}" TIMEOUT 180)
endfunction()

add_replay(system.replay.tokenizer mcp-replay-test "${REPLAY_ROOT}" tokens)
add_replay(system.replay.tasks mcp-replay-test "${REPLAY_ROOT}/mcp" summary)
file(GLOB MCP_TRACES CONFIGURE_DEPENDS "${REPLAY_ROOT}/mcp/*/trace.jsonl")
foreach(TRACE IN LISTS MCP_TRACES)
  cmake_path(GET TRACE PARENT_PATH DIRECTORY)
  cmake_path(GET DIRECTORY FILENAME SCENARIO)
  file(STRINGS "${TRACE}" HEADER LIMIT_COUNT 1 ENCODING UTF-8)
  string(JSON SCENARIO_PLATFORM ERROR_VARIABLE NO_PLATFORM GET "${HEADER}" platform)
  if(NOT NO_PLATFORM AND NOT CMAKE_SYSTEM_NAME STREQUAL SCENARIO_PLATFORM)
    continue()
  endif()
  add_replay("system.replay.${SCENARIO}" mcp-replay-test "${DIRECTORY}")
endforeach()

add_executable(source-replay-test replay/crdt.cpp)
target_link_libraries(source-replay-test PRIVATE testing source unofficial::sqlite3::sqlite3)
target_compile_definitions(source-replay-test PRIVATE REPLAY_BUILD_ROOT="${CMAKE_BINARY_DIR}")
file(GLOB SOURCE_CASES CONFIGURE_DEPENDS "${REPLAY_ROOT}/crdt/*.json")
foreach(CASE IN LISTS SOURCE_CASES)
  cmake_path(GET CASE STEM NAME)
  add_replay("source.replay.${NAME}" source-replay-test "${CASE}")
endforeach()
add_replay(source.replay.properties source-replay-test 500)

add_executable(decoder-replay-test fuzz/replay.cpp)
target_link_libraries(decoder-replay-test PRIVATE testing source)
foreach(DECODER IN ITEMS mcp event causal)
  file(GLOB DECODER_CASES CONFIGURE_DEPENDS "${REPLAY_ROOT}/fuzz/${DECODER}/*")
  foreach(CASE IN LISTS DECODER_CASES)
    cmake_path(GET CASE FILENAME NAME)
    add_replay("decoder.replay.${DECODER}.${NAME}" decoder-replay-test "${DECODER}" "${CASE}")
  endforeach()
  if(FUGHETTA_ENABLE_FUZZING)
    add_executable("fuzz-${DECODER}" "fuzz/${DECODER}.cpp")
    target_link_libraries("fuzz-${DECODER}" PRIVATE testing source)
    target_link_options("fuzz-${DECODER}" PRIVATE -fsanitize=fuzzer,address,undefined)
  endif()
endforeach()

## Compile failures
#
# Each one must fail to build with the diagnostic it names.

function(add_compile_failure NAME DIAGNOSTIC)
  add_library(fail_${NAME} OBJECT EXCLUDE_FROM_ALL invalid/${NAME}.cpp)
  target_link_libraries(fail_${NAME} PRIVATE gateway)
  add_test(NAME invalid.${NAME} COMMAND ${CMAKE_COMMAND} --build ${CMAKE_BINARY_DIR} --target fail_${NAME})
  set_tests_properties(invalid.${NAME} PROPERTIES PASS_REGULAR_EXPRESSION "${DIAGNOSTIC}" RUN_SERIAL TRUE)
endfunction()

add_compile_failure(duplicate "two tools share a name")
add_compile_failure(naming "an MCP tool name is")

## Scripted scenarios
#
# Managed provider scenarios run against the installed toolchains and helpers.

# Each provider's model exporter runs against the sample projects.

find_package(Java COMPONENTS Development QUIET)
set(FUGHETTA_JAVAC "${Java_JAVAC_EXECUTABLE}")
if(GRADLE_TOOL OR DOTNET_TOOL)
  add_executable(managed-driver languages/managed_driver.cpp)
  target_link_libraries(managed-driver PRIVATE testing)
  add_dependencies(managed-driver languages.managed-test)
endif()
if(FUGHETTA_JAVAC)
  add_executable(jvm-test languages/jvm.cpp)
  target_link_libraries(jvm-test PRIVATE testing)
  add_executable(jvm-driver languages/jvm_driver.cpp)
  target_link_libraries(jvm-driver PRIVATE testing)
  add_dependencies(jvm-driver jvm-test)
  add_test(NAME languages.jvm COMMAND jvm-driver "$<TARGET_FILE:jvm-test>" "${FUGHETTA_JAVAC}" "${CMAKE_BINARY_DIR}/jvm-tests")
  set_tests_properties(languages.jvm PROPERTIES TIMEOUT 120)
endif()

if(GRADLE_TOOL)
  add_test(NAME languages.kotlin-helper COMMAND ${FUGHETTA_GRADLE} :fughetta-kotlin:test)
  add_test(NAME languages.scala-helper COMMAND ${FUGHETTA_GRADLE} :fughetta-scala:test)
  set_tests_properties(languages.kotlin-helper languages.scala-helper PROPERTIES TIMEOUT 300 RESOURCE_LOCK jvm-providers ENVIRONMENT
    "FUGHETTA_RECORD_VALIDATOR=$<TARGET_FILE:languages.managed-test>;FUGHETTA_WORKER_TEST=$<TARGET_FILE:worker.executor-test>")
  if(TARGET jvm-test)
    set_property(TEST languages.kotlin-helper APPEND PROPERTY ENVIRONMENT "FUGHETTA_JVM_TEST=$<TARGET_FILE:jvm-test>")
  endif()
  add_test(NAME languages.kotlin COMMAND managed-driver kotlin "${GRADLE_TOOL}" "${FUGHETTA_JVM_EXPORTER}"
    --work "${CMAKE_BINARY_DIR}/providers/tests" --validator "$<TARGET_FILE:languages.managed-test>" --java "${Java_JAVA_EXECUTABLE}")
  add_test(NAME languages.scala COMMAND managed-driver scala "${GRADLE_TOOL}" "${FUGHETTA_JVM_EXPORTER}"
    --work "${CMAKE_BINARY_DIR}/providers/tests" --validator "$<TARGET_FILE:languages.managed-test>" --java "${Java_JAVA_EXECUTABLE}")
  set_tests_properties(languages.kotlin languages.scala PROPERTIES TIMEOUT 300)
  if(FUGHETTA_JAVAC AND TEST_MANAGED_HOSTS AND FUGHETTA_PROVIDER_llvm)
    add_executable(kotlin-jni-driver languages/kotlin_jni_driver.cpp)
    target_link_libraries(kotlin-jni-driver PRIVATE testing)
    add_dependencies(kotlin-jni-driver jvm-test languages.managed-test)
    add_test(NAME languages.kotlin-jni COMMAND kotlin-jni-driver
      "$<TARGET_FILE:jvm-test>" "${GRADLE_TOOL}" "${FUGHETTA_JVM_EXPORTER}" "${Java_JAVA_EXECUTABLE}"
      "${FUGHETTA_PROVIDER_jvm}" "${FUGHETTA_PROVIDER_kotlin}"
      "$<TARGET_FILE:languages.managed-test>" "${CMAKE_CXX_COMPILER}" "${CMAKE_BINARY_DIR}/jvm-tests" "${FUGHETTA_PROVIDER_llvm}")
    set_tests_properties(languages.kotlin-jni PROPERTIES TIMEOUT 600)
  endif()
endif()

if(DOTNET_TOOL)
  add_dependencies(managed-driver clr-providers)
  add_executable(clr-test languages/clr.cpp)
  target_link_libraries(clr-test PRIVATE testing)
  if(TEST_MANAGED_HOSTS AND FUGHETTA_PROVIDER_llvm)
    add_executable(clr-driver languages/clr_driver.cpp)
    target_link_libraries(clr-driver PRIVATE testing)
    add_dependencies(clr-driver clr-test languages.managed-test)
    add_test(NAME languages.clr COMMAND clr-driver
      "${DOTNET_TOOL}" "${FUGHETTA_PROVIDER_clr}" "${FUGHETTA_PROVIDER_fsharp}" "$<TARGET_FILE:languages.managed-test>"
      "$<TARGET_FILE:clr-test>" "${CMAKE_BINARY_DIR}/clr-tests"
      "${FUGHETTA_CLR_EXPORTER}" "${CMAKE_CXX_COMPILER}" "${FUGHETTA_PROVIDER_llvm}")
    set_tests_properties(languages.clr PROPERTIES TIMEOUT 300)
  endif()
  add_executable(fsharp-driver languages/fsharp_driver.cpp)
  target_link_libraries(fsharp-driver PRIVATE testing)
  add_dependencies(fsharp-driver languages.managed-test worker.executor-test)
  add_test(NAME languages.fsharp-helper COMMAND fsharp-driver
    "${DOTNET_TOOL}" "${FUGHETTA_PROVIDER_clr}" "${FUGHETTA_PROVIDER_fsharp}" "$<TARGET_FILE:languages.managed-test>"
    "$<TARGET_FILE:worker.executor-test>" "${CMAKE_BINARY_DIR}/fsharp-tests" "${FUGHETTA_CLR_EXPORTER}")
  set_tests_properties(languages.fsharp-helper PROPERTIES TIMEOUT 300)
  add_test(NAME languages.fsharp COMMAND managed-driver fsharp "${DOTNET_TOOL}" "${FUGHETTA_CLR_EXPORTER}"
    --work "${CMAKE_BINARY_DIR}/providers/tests" --validator "$<TARGET_FILE:languages.managed-test>")
  add_test(NAME languages.csharp COMMAND managed-driver csharp "${DOTNET_TOOL}" "${FUGHETTA_CLR_EXPORTER}"
    --work "${CMAKE_BINARY_DIR}/providers/tests" --validator "$<TARGET_FILE:languages.managed-test>"
    --host "${FUGHETTA_PROVIDER_clr}" --adapter "${FUGHETTA_PROVIDER_csharp}")
  set_tests_properties(languages.fsharp languages.csharp PROPERTIES TIMEOUT 300)
endif()

# Each managed analysis scenario uses its own toolchain and the native reader.
if(TEST_MANAGED_HOSTS AND FUGHETTA_PROVIDER_llvm AND GRADLE_TOOL AND FUGHETTA_JAVAC)
  file(REAL_PATH "${Java_JAVA_EXECUTABLE}" FUGHETTA_JDK_BIN)
  cmake_path(GET FUGHETTA_JDK_BIN PARENT_PATH FUGHETTA_JDK_BIN)
  cmake_path(GET FUGHETTA_JDK_BIN PARENT_PATH FUGHETTA_JDK)
  set_property(TEST system.analysis APPEND PROPERTY ENVIRONMENT
    "TEST_GRADLE=${GRADLE_TOOL}"
    "TEST_GRADLE_MODULES=${FUGHETTA_GRADLE_USER_HOME}/caches/modules-2"
    "TEST_JAVA=${Java_JAVA_EXECUTABLE}"
    "TEST_JDK=${FUGHETTA_JDK}"
    "TEST_JVM_HOST=${FUGHETTA_PROVIDER_jvm}"
    "TEST_KOTLIN_ADAPTER=${FUGHETTA_PROVIDER_kotlin}"
    "TEST_SCALA_ADAPTER=${FUGHETTA_PROVIDER_scala}"
    "TEST_GRADLE_MODEL=${FUGHETTA_JVM_EXPORTER}")
endif()
if(TEST_MANAGED_HOSTS AND FUGHETTA_PROVIDER_llvm AND DOTNET_TOOL)
  set_property(TEST system.analysis APPEND PROPERTY ENVIRONMENT
    "TEST_DOTNET=${DOTNET_TOOL}"
    "TEST_CLR_HOST=${FUGHETTA_PROVIDER_clr}"
    "TEST_FSHARP_ADAPTER=${FUGHETTA_PROVIDER_fsharp}"
    "TEST_CSHARP_ADAPTER=${FUGHETTA_PROVIDER_csharp}"
    "TEST_MSBUILD_MODEL=${FUGHETTA_CLR_EXPORTER}")
endif()
if(TEST_MANAGED_HOSTS AND FUGHETTA_PROVIDER_llvm)
  set_property(TEST system.analysis APPEND PROPERTY ENVIRONMENT "TEST_CXX=${CMAKE_CXX_COMPILER}")
endif()


## Shared environment
#
# Every test runs inside the build directory with the same token, so a service
# started by one driver is reachable by the next.

if(FUGHETTA_PROVIDER_llvm)
  list(APPEND TEST_ENVIRONMENT "TEST_LLVM_HOST=${FUGHETTA_PROVIDER_llvm}")
  # The fixtures compile with the clang driver of the LLVM package; the DLL
  # and Rust fixtures need lld-link and rustc.
  find_program(NATIVE_CLANG NAMES clang HINTS "${LLVM_PREFIX}/bin" NO_DEFAULT_PATH REQUIRED)
  find_program(NATIVE_LLD_LINK NAMES lld-link HINTS "${LLVM_PREFIX}/bin" NO_DEFAULT_PATH)
  find_program(NATIVE_RUSTC rustc)
  set(NATIVE_TEST_OPTIONS)
  if(NATIVE_LLD_LINK)
    list(APPEND NATIVE_TEST_OPTIONS --lld-link "${NATIVE_LLD_LINK}")
  endif()
  if(NATIVE_RUSTC)
    list(APPEND NATIVE_TEST_OPTIONS --rustc "${NATIVE_RUSTC}")
  endif()
  add_executable(llvm-test languages/llvm.cpp)
  target_link_libraries(llvm-test PRIVATE testing)
  add_test(NAME languages.llvm COMMAND llvm-test
    "${FUGHETTA_PROVIDER_llvm}" "${NATIVE_CLANG}" "${CMAKE_BINARY_DIR}/llvm-tests" ${NATIVE_TEST_OPTIONS})
endif()

get_property(PROJECT_TESTS DIRECTORY PROPERTY TESTS)
set_property(TEST ${PROJECT_TESTS} APPEND PROPERTY ENVIRONMENT ${TEST_ENVIRONMENT})

# Beside the compiler first, since Windows does not put the clang tree on PATH.
cmake_path(GET CMAKE_CXX_COMPILER PARENT_PATH DISPATCH_CC_BIN)
find_program(DISPATCH_CC NAMES cc clang gcc HINTS "${DISPATCH_CC_BIN}" REQUIRED)
set_property(TEST gateway.dispatch gateway.tools APPEND PROPERTY ENVIRONMENT "TEST_CC=${DISPATCH_CC}")
target_compile_definitions(gateway.dispatch-test PRIVATE TEST_EXECUTABLE_SUFFIX="${CMAKE_EXECUTABLE_SUFFIX}")
