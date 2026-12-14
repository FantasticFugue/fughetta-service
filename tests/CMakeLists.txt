find_package(ut CONFIG REQUIRED)

add_binding(ut UNITS ${PLATFORM_FAMILY}/ut DEFINITIONS BOOST_UT_CXX_MODULES=1 LIBRARIES Boost::ut)
target_compile_options(ut-binding PRIVATE -Wno-include-angled-in-module-purview)

function(add_unit_test NAME SOURCE)
  add_executable(${NAME}-test ${SOURCE})
  target_link_libraries(${NAME}-test PRIVATE ut-binding ${ARGN})
  add_test(NAME ${NAME} COMMAND ${NAME}-test)
  set_tests_properties(${NAME} PROPERTIES TIMEOUT 60)
endfunction()

add_unit_test(core core.cpp core encoding execution)
add_unit_test(model model.cpp model)
add_unit_test(storage storage.cpp storage platform)
add_unit_test(kernel kernel.cpp model)
add_unit_test(engine engine.cpp workspace)
add_unit_test(interface interface.cpp interface)

add_unit_test(translation translation.cpp analysis workspace)
set_tests_properties(translation PROPERTIES TIMEOUT 300)
add_unit_test(translation-project translation_project.cpp analysis workspace)
set_tests_properties(translation-project PROPERTIES TIMEOUT 300)

if(FUGHETTA_ACCESS STREQUAL "tokens" AND FUGHETTA_DATABASE STREQUAL "sqlite")
  find_program(BUN_EXECUTABLE bun REQUIRED)
  add_executable(protocol-gen protocol_gen.cpp)
  target_link_libraries(protocol-gen PRIVATE interface)
  set(BEHAVIOR_PROTOCOL_TS "${CMAKE_CURRENT_SOURCE_DIR}/fixture/protocol.generated.ts")
  add_custom_command(
    OUTPUT "${BEHAVIOR_PROTOCOL_TS}"
    COMMAND protocol-gen "${BEHAVIOR_PROTOCOL_TS}"
    DEPENDS protocol-gen
    COMMENT "Generating TypeScript protocol types from C++ reflection")
  add_custom_target(behavior-types ALL DEPENDS "${BEHAVIOR_PROTOCOL_TS}")
  add_test(NAME behavior COMMAND "${BUN_EXECUTABLE}" test --timeout 120000 "${CMAKE_CURRENT_SOURCE_DIR}")
  set_tests_properties(behavior PROPERTIES TIMEOUT 300 ENVIRONMENT "FUGHETTA_SERVICE=$<TARGET_FILE:fughetta-service>")
endif()
