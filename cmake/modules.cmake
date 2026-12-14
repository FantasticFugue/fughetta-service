
function(add_layer TARGET)
  add_library(${TARGET} STATIC)
endfunction()

function(add_modules TARGET DIRECTORY)
  set(UNITS ${ARGN})
  list(TRANSFORM UNITS PREPEND "${FUGHETTA_SOURCE}/${DIRECTORY}/")
  list(TRANSFORM UNITS APPEND ".cppm")
  target_sources(${TARGET} PUBLIC FILE_SET CXX_MODULES
    BASE_DIRS "${FUGHETTA_SOURCE}" FILES ${UNITS})
endfunction()

function(add_implementation TARGET DIRECTORY)
  set(UNITS ${ARGN})
  list(TRANSFORM UNITS PREPEND "${FUGHETTA_SOURCE}/${DIRECTORY}/")
  list(TRANSFORM UNITS APPEND ".cppm")
  target_sources(${TARGET} PRIVATE ${UNITS})
  set_source_files_properties(${UNITS} PROPERTIES LANGUAGE CXX)
endfunction()

include("${CMAKE_CURRENT_LIST_DIR}/bindings.cmake")

add_layer(core)
add_modules(core core utility number meta fields constants difference mnemonic)
add_modules(core core retained ${PLATFORM_FAMILY}/exceptions)

add_layer(encoding)
add_modules(encoding encoding json value xml canonical)

add_layer(execution)
add_modules(execution execution async coroutine singleflight mpmc)

add_layer(platform)
add_modules(platform platform environment host signals affinity durability process native)
add_modules(platform platform ${PLATFORM_MODULES})
add_implementation(platform platform ${PLATFORM_IMPLEMENTATION})
target_link_options(platform INTERFACE ${PLATFORM_LINK_OPTIONS})

add_layer(transport)
add_modules(transport transport http outbound)

add_layer(model)
add_modules(model model codec content kernel bearer gateway projectmodel principal version)
add_implementation(model model crypto)


add_layer(language)
add_modules(language language archive syntax grammar cpp rust python javascript kotlin java csharp scala fsharp)

add_layer(storage)
add_modules(storage storage sql sqlite postgres selected/${FUGHETTA_DATABASE} database)

add_layer(engine)
add_modules(engine engine repetitions cas metrics dependencies engine)
if(FUGHETTA_LIMITS)
  target_compile_definitions(engine PUBLIC FUGHETTA_LIMITS=1)
endif()

add_layer(workspace)
add_modules(workspace workspace workspace records document tree state catalog sources pipeline semantics inspection)
add_implementation(workspace workspace scopes edits projection listing)

add_layer(interface)
add_modules(interface interface configuration front mcp markdown tool presence services toolbox locations support reading editing tools
  deployment/${FUGHETTA_ACCESS} server)
add_implementation(interface interface routes)
if(BUILD_TESTING)
  target_compile_definitions(interface PUBLIC BUILD_TESTING=1)
endif()

target_link_libraries(encoding PUBLIC core yyjson-binding pugixml-binding httpant-stdexec)
target_link_libraries(execution PUBLIC core httpant-stdexec spdlog-binding)
target_link_libraries(platform PUBLIC execution ${SYSTEM_BINDING}-binding httpant::io)
target_link_libraries(transport PUBLIC platform httpant::httpant httpant::tls ada-binding)
target_link_libraries(model PUBLIC encoding sodium-binding)
target_link_libraries(language PUBLIC model platform zstd-binding treesitter-binding)
target_link_libraries(storage PUBLIC encoding sqlite-binding postgres-binding)
target_link_libraries(engine PUBLIC model platform storage)
target_link_libraries(workspace PUBLIC language engine openssl-binding)
target_link_libraries(interface PUBLIC workspace transport re2-binding argparse-binding PRIVATE sodium-binding)
add_layer(backend)
add_modules(backend workspace codegen)
add_layer(frontends)
add_modules(frontends workspace languages)
add_layer(cxx)
add_modules(cxx workspace translation)
add_layer(rust)
add_modules(rust workspace rustc rust)
add_layer(lean)
add_modules(lean workspace lean)
add_layer(analysis)
add_modules(analysis workspace analysis evaluation)
add_implementation(analysis workspace instantiation)

find_package(Clang CONFIG REQUIRED)
llvm_map_components_to_libnames(LLVM_COMPONENT_LIBRARIES native bitreader bitwriter core mc object support target transformutils)
add_layer(compiler)
add_modules(compiler language compiler bridge clang partition reentry)
target_include_directories(compiler SYSTEM PRIVATE ${CLANG_INCLUDE_DIRS} ${LLVM_INCLUDE_DIRS})
target_link_libraries(compiler PUBLIC workspace PRIVATE clangFrontend clangCodeGen clangIndex clangTooling clangSerialization clangSema clangAST clangLex
  clangBasic ${LLVM_COMPONENT_LIBRARIES})
file(REAL_PATH "${CMAKE_CXX_COMPILER}" compiler_driver)
cmake_path(GET compiler_driver PARENT_PATH compiler_tools)
find_program(native_linker NAMES ld.lld lld-link HINTS "${LLVM_TOOLS_BINARY_DIR}" "${compiler_tools}" REQUIRED)
list(JOIN CMAKE_CXX_IMPLICIT_INCLUDE_DIRECTORIES "\",\n    \"" compiler_headers)
function(frontend_runtime driver output)
  execute_process(COMMAND ldd "${driver}" OUTPUT_VARIABLE dependencies COMMAND_ERROR_IS_FATAL ANY)
  string(REGEX MATCHALL "/[^ \t\n]+ " libraries "${dependencies}")
  set(runtime "")
  foreach(library IN LISTS libraries)
    string(STRIP "${library}" library)
    cmake_path(NORMAL_PATH library)
    string(APPEND runtime "\"${library}\",\n    ")
  endforeach()
  set(${output} "${runtime}" PARENT_SCOPE)
endfunction()

if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  execute_process(COMMAND "${CMAKE_CXX_COMPILER}" -print-resource-dir OUTPUT_VARIABLE clang_resources OUTPUT_STRIP_TRAILING_WHITESPACE COMMAND_ERROR_IS_FATAL ANY)
  frontend_runtime("${CMAKE_CXX_COMPILER}" clang_runtime)
  find_program(rust_compiler rustc)
  find_program(bubblewrap bwrap)
  if(rust_compiler AND bubblewrap)
    execute_process(COMMAND "${rust_compiler}" --print sysroot OUTPUT_VARIABLE rust_home OUTPUT_STRIP_TRAILING_WHITESPACE COMMAND_ERROR_IS_FATAL ANY)
    execute_process(COMMAND "${rust_compiler}" --print host-tuple OUTPUT_VARIABLE rust_target OUTPUT_STRIP_TRAILING_WHITESPACE COMMAND_ERROR_IS_FATAL ANY)
    set(rustc "${rust_home}/bin/rustc")
    file(GLOB rustc_dev "${rust_home}/lib/rustlib/${rust_target}/lib/librustc_driver-*.rmeta")
    if(rustc_dev)
      set(rust_driver "${CMAKE_CURRENT_BINARY_DIR}/fughetta-rust")
      frontend_runtime("${rustc}" rust_runtime)
      file(GLOB rust_archives CONFIGURE_DEPENDS "${rust_home}/lib/rustlib/${rust_target}/lib/*.rlib")
      foreach(archive IN LISTS rust_archives)
        cmake_path(REPLACE_EXTENSION archive LAST_ONLY ".rmeta" OUTPUT_VARIABLE metadata)
        if(EXISTS "${metadata}")
          cmake_path(GET metadata FILENAME filename)
          string(APPEND rust_std "\"${filename}\",\n    ")
        endif()
      endforeach()
      add_custom_command(OUTPUT "${rust_driver}"
        COMMAND "${CMAKE_COMMAND}" -E env RUSTC_BOOTSTRAP=fughetta_rust "${rustc}"
          --crate-name fughetta_rust --edition=2021 -L "native=${rust_home}/lib"
          "${FUGHETTA_SOURCE}/language/rust.rs" -o "${rust_driver}"
        DEPENDS "${FUGHETTA_SOURCE}/language/rust.rs" "${rustc}" ${rustc_dev}
        VERBATIM)
      add_custom_target(rust-compiler DEPENDS "${rust_driver}")
      add_dependencies(rust rust-compiler)
      if(PROJECT_IS_TOP_LEVEL)
        install(PROGRAMS "${rust_driver}" DESTINATION "${CMAKE_INSTALL_BINDIR}" COMPONENT runtime)
      endif()
    endif()
  endif()
  find_program(elan_tool elan)
  if(elan_tool AND bubblewrap)
    execute_process(COMMAND "${elan_tool}" which lean OUTPUT_VARIABLE lean_driver OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
    if(lean_driver)
      file(REAL_PATH "${lean_driver}" lean_driver)
      frontend_runtime("${lean_driver}" lean_runtime)
      get_filename_component(lean_bin "${lean_driver}" DIRECTORY)
      set(lean_executable "${PROJECT_BINARY_DIR}/fughetta-lean")
      set(lean_source "${FUGHETTA_SOURCE}/language/Fughetta.lean")
      set(lean_generated "${PROJECT_BINARY_DIR}/Fughetta.c")
      add_custom_command(OUTPUT "${lean_executable}"
        BYPRODUCTS "${lean_generated}"
        COMMAND "${lean_driver}" -R "${FUGHETTA_SOURCE}/language" -c "${lean_generated}" "${lean_source}"
        COMMAND "${CMAKE_COMMAND}" -E env "TMPDIR=${PROJECT_BINARY_DIR}" "${lean_bin}/leanc" -leanshared -O2
          -o "${lean_executable}" "${lean_generated}" -lInit_shared -lleanshared_2 -lleanshared_1 -lleanshared
        DEPENDS "${lean_source}" "${lean_driver}" "${lean_bin}/leanc"
        VERBATIM)
      add_custom_target(lean-compiler DEPENDS "${lean_executable}")
      add_dependencies(lean lean-compiler)
      if(PROJECT_IS_TOP_LEVEL)
        install(PROGRAMS "${lean_executable}" DESTINATION "${CMAKE_INSTALL_BINDIR}" COMPONENT runtime)
      endif()
    endif()
  endif()
endif()
if(TARGET clr-compilers)
  add_dependencies(frontends clr-compilers)
endif()
if(TARGET jvm-compilers)
  find_program(java_driver java REQUIRED)
  file(REAL_PATH "${java_driver}" java_driver)
  add_dependencies(frontends jvm-compilers)
endif()
file(CONFIGURE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/toolchain.cppm" CONTENT [=[
export module toolchain;
import std;

export namespace toolchain {
inline constexpr char lean_executable[] = "@lean_executable@";
inline constexpr char clang_resources[] = "@clang_resources@";
inline constexpr std::string_view clang_runtime[]{@clang_runtime@""};
inline constexpr char lean[] = "@lean_driver@";
inline constexpr std::string_view lean_runtime[]{@lean_runtime@""};
inline constexpr char rustc[] = "@rustc@";
inline constexpr char rust_driver[] = "@rust_driver@";
inline constexpr char rust_target[] = "@rust_target@";
inline constexpr char sandbox[] = "@bubblewrap@";
inline constexpr std::string_view rust_runtime[]{@rust_runtime@""};
inline constexpr std::string_view rust_std[]{@rust_std@""};
inline constexpr char java[] = "@java_driver@";
inline constexpr char dotnet[] = "@DOTNET_TOOL@";
inline constexpr char csharp[] = "@FUGHETTA_COMPILER_csharp@";
inline constexpr char fsharp[] = "@FUGHETTA_COMPILER_fsharp@";
inline constexpr char scala[] = "@FUGHETTA_COMPILER_scala@";
inline constexpr char kotlin[] = "@FUGHETTA_COMPILER_kotlin@";
inline constexpr char driver[] = "@CMAKE_CXX_COMPILER@";
inline constexpr char linker[] = "@native_linker@";
inline constexpr char library[] = "-stdlib=@CLANG_STDLIB@";
inline constexpr char frontend[] = "clang.translation.@LLVM_PACKAGE_VERSION@";
inline constexpr char backend[] = "native-pic-O0-@LLVM_PACKAGE_VERSION@";
inline constexpr std::string_view headers[]{
    "@compiler_headers@"};
}
]=] @ONLY)
target_sources(compiler PUBLIC FILE_SET generated TYPE CXX_MODULES
  BASE_DIRS "${CMAKE_CURRENT_BINARY_DIR}" FILES "${CMAKE_CURRENT_BINARY_DIR}/toolchain.cppm")
target_link_libraries(backend PUBLIC compiler)
target_link_libraries(frontends PUBLIC compiler)
target_link_libraries(cxx PUBLIC backend)
target_link_libraries(rust PUBLIC backend frontends)
target_link_libraries(lean PUBLIC backend frontends)
target_link_libraries(analysis PUBLIC cxx rust lean)
target_link_libraries(interface PUBLIC analysis)
