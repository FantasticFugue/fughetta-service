add_executable(runtime-bench runtime.cpp)
target_link_libraries(runtime-bench PRIVATE interface model storage)

add_executable(materialize-bench materialize.cpp)
target_link_libraries(materialize-bench PRIVATE workspace)

add_executable(reentry-bench reentry.cpp)
target_include_directories(reentry-bench SYSTEM PRIVATE ${CLANG_INCLUDE_DIRS} ${LLVM_INCLUDE_DIRS})
target_link_libraries(reentry-bench PRIVATE analysis workspace clangFrontend clangIndex clangSerialization clangSema clangAST clangLex clangBasic
  ${LLVM_COMPONENT_LIBRARIES})
