find_package(Python3 COMPONENTS Interpreter Development.Module QUIET)
if(NOT Python3_Development.Module_FOUND)
  return()
endif()

set(PYBIND11_FINDPYTHON ON)
find_package(pybind11 CONFIG QUIET)
if(NOT pybind11_FOUND)
  return()
endif()

pybind11_add_module(fug_bindings_fixture NO_EXTRAS bindings.cpp)
target_compile_options(fug_bindings_fixture PRIVATE -fno-sanitize=all -g)
target_link_options(fug_bindings_fixture PRIVATE -fno-sanitize=all)
add_dependencies(fug_bindings_fixture llvm-provider)

add_test(NAME languages.pybind11 COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/verify.py"
  "$<TARGET_FILE:fug_bindings_fixture>" "${PROJECT_SOURCE_DIR}/providers/python/runtime.py" "${FUGHETTA_PROVIDER_llvm}" "${CMAKE_BINARY_DIR}")
set_tests_properties(languages.pybind11 PROPERTIES TIMEOUT 90)
