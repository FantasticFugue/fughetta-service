cmake_minimum_required(VERSION 4.5)
project(fughetta-service VERSION 0.1.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_CXX_SCAN_FOR_MODULES ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
  add_compile_options($<$<COMPILE_LANGUAGE:CXX>:-Wextra>)
endif()

option(FUGHETTA_LIMITS "Enforce workspace quotas and rate limits" OFF)
option(FUGHETTA_BUILD_BENCHMARKS "Build the benchmark suite" ${PROJECT_IS_TOP_LEVEL})
if(PROJECT_IS_TOP_LEVEL)
  include(CTest)
  include(GNUInstallDirs)
endif()
set(FUGHETTA_INSTANCE "" CACHE STRING "Workspace instance for launchd registration")
if(NOT FUGHETTA_INSTANCE MATCHES "^[A-Za-z0-9_-]*$")
  message(FATAL_ERROR "FUGHETTA_INSTANCE must contain letters, digits, underscores or hyphens")
endif()

set(FUGHETTA_ACCESS tokens CACHE STRING "How callers sign in: tokens (self-hosted) or oauth (hosted)")
set_property(CACHE FUGHETTA_ACCESS PROPERTY STRINGS tokens oauth)
if(NOT FUGHETTA_ACCESS MATCHES "^(tokens|oauth)$")
  message(FATAL_ERROR "FUGHETTA_ACCESS=${FUGHETTA_ACCESS} is not one of: tokens oauth")
endif()
set(FUGHETTA_DATABASE sqlite CACHE STRING "Database driver: sqlite or postgres")
set_property(CACHE FUGHETTA_DATABASE PROPERTY STRINGS sqlite postgres)
if(NOT FUGHETTA_DATABASE MATCHES "^(sqlite|postgres)$")
  message(FATAL_ERROR "FUGHETTA_DATABASE=${FUGHETTA_DATABASE} is not one of: sqlite postgres")
endif()

include("${CMAKE_CURRENT_LIST_DIR}/cmake/platform/${CMAKE_SYSTEM_NAME}.cmake" OPTIONAL RESULT_VARIABLE PLATFORM_DESCRIPTION)
if(NOT PLATFORM_DESCRIPTION)
  message(FATAL_ERROR "No platform description for ${CMAKE_SYSTEM_NAME} under cmake/platform")
endif()

include(cmake/dependencies.cmake)
include(cmake/managed.cmake)
set(FUGHETTA_SOURCE "${PROJECT_SOURCE_DIR}/src")
include(cmake/modules.cmake)

add_executable(fughetta-service src/main.cpp)
target_link_libraries(fughetta-service PRIVATE interface argparse-binding)

add_executable(schema-gen src/schema_gen.cpp)
target_link_libraries(schema-gen PRIVATE interface)
set(FUGHETTA_SCHEMA_SQLITE "${CMAKE_CURRENT_BINARY_DIR}/schema.sqlite.sql")
set(FUGHETTA_SCHEMA_POSTGRES "${CMAKE_CURRENT_BINARY_DIR}/schema.postgres.sql")
add_custom_command(
  OUTPUT "${FUGHETTA_SCHEMA_SQLITE}" "${FUGHETTA_SCHEMA_POSTGRES}"
  COMMAND schema-gen "${CMAKE_CURRENT_BINARY_DIR}"
  DEPENDS schema-gen
  COMMENT "Generating SQLite and PostgreSQL schemas from C++ table definitions")
add_custom_target(schema-files ALL DEPENDS "${FUGHETTA_SCHEMA_SQLITE}" "${FUGHETTA_SCHEMA_POSTGRES}")

if(PROJECT_IS_TOP_LEVEL)
  set(FUGHETTA_SERVICE_USER "fughetta" CACHE STRING "Native service account")
  set(FUGHETTA_LIBEXEC "${CMAKE_INSTALL_LIBEXECDIR}/fughetta-service")
  if(DAEMON_DEFINITION)
    configure_file("cmake/daemon/${DAEMON_DEFINITION}.in" "${DAEMON_DEFINITION}" @ONLY)
    install(FILES "${CMAKE_CURRENT_BINARY_DIR}/${DAEMON_DEFINITION}"
      DESTINATION "${CMAKE_INSTALL_DATADIR}/fughetta-service/daemon" RENAME "${DAEMON_INSTALL_NAME}")
  endif()
  install(TARGETS fughetta-service RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}" COMPONENT runtime)
  install(FILES LICENSE DESTINATION "${CMAKE_INSTALL_DATADIR}/licenses/fughetta-service")
  foreach(COMPILER IN LISTS FUGHETTA_COMPILERS)
    cmake_path(GET FUGHETTA_COMPILER_${COMPILER} PARENT_PATH COMPILER_DIRECTORY)
    install(DIRECTORY "${COMPILER_DIRECTORY}/" DESTINATION "${FUGHETTA_LIBEXEC}/${COMPILER}"
      USE_SOURCE_PERMISSIONS COMPONENT "${COMPILER}")
  endforeach()
endif()

if(BUILD_TESTING)
  add_subdirectory(tests)
endif()

if(FUGHETTA_BUILD_BENCHMARKS)
  add_subdirectory(bench)
endif()
