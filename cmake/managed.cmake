
set(FUGHETTA_CLR_COMPILERS "${PROJECT_SOURCE_DIR}/src/language/managed/clr")
set(FUGHETTA_JVM_COMPILERS "${PROJECT_SOURCE_DIR}/src/language/managed/jvm")
set(FUGHETTA_COMPILERS)


find_program(DOTNET_TOOL dotnet)
if(DOTNET_TOOL)
  set(CLR_SETTINGS "${FUGHETTA_CLR_COMPILERS}/Directory.Build.props")
  set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${CLR_SETTINGS}")
  file(STRINGS "${CLR_SETTINGS}" CLR_SDK_SETTING REGEX "<FughettaMinimumSdkVersion>")
  string(REGEX MATCH "<FughettaMinimumSdkVersion>([0-9]+\\.[0-9]+)</FughettaMinimumSdkVersion>" CLR_SDK_MATCH "${CLR_SDK_SETTING}")
  if(NOT CLR_SDK_MATCH)
    message(FATAL_ERROR "Set FughettaMinimumSdkVersion in ${CLR_SETTINGS}")
  endif()
  set(CLR_MINIMUM_SDK "${CMAKE_MATCH_1}")
  execute_process(COMMAND "${DOTNET_TOOL}" --version
    WORKING_DIRECTORY "${FUGHETTA_CLR_COMPILERS}"
    OUTPUT_VARIABLE DOTNET_VERSION OUTPUT_STRIP_TRAILING_WHITESPACE
    RESULT_VARIABLE DOTNET_VERSION_STATUS ERROR_VARIABLE DOTNET_VERSION_ERROR)
  if(NOT DOTNET_VERSION_STATUS EQUAL 0 OR NOT DOTNET_VERSION MATCHES "^[0-9]+\\.[0-9]+\\.[0-9]+" OR DOTNET_VERSION VERSION_LESS CLR_MINIMUM_SDK)
    message(FATAL_ERROR "clr-compilers require .NET SDK ${CLR_MINIMUM_SDK} or later; ${DOTNET_TOOL} reported '${DOTNET_VERSION}': ${DOTNET_VERSION_ERROR}")
  endif()
  set(CLR_OUTPUT "${PROJECT_BINARY_DIR}/clr")
  set(FUGHETTA_COMPILER_fsharp "${CLR_OUTPUT}/fughetta-fsharp/fughetta-fsharp.dll")
  set(FUGHETTA_COMPILER_csharp "${CLR_OUTPUT}/fughetta-csharp/fughetta-csharp.dll")
  list(APPEND FUGHETTA_COMPILERS fsharp csharp)
  file(MAKE_DIRECTORY "${CLR_OUTPUT}/tmp")
  file(GLOB_RECURSE CLR_COMPILER_SOURCES CONFIGURE_DEPENDS
    "${FUGHETTA_CLR_COMPILERS}/host/*" "${FUGHETTA_CLR_COMPILERS}/fsharp/*"
    "${FUGHETTA_CLR_COMPILERS}/csharp/*")
  add_custom_command(OUTPUT "${CLR_OUTPUT}/built.stamp"
    BYPRODUCTS "${FUGHETTA_COMPILER_fsharp}" "${FUGHETTA_COMPILER_csharp}"
    COMMAND "${CMAKE_COMMAND}" -E env "TMPDIR=${CLR_OUTPUT}/tmp"
      "${DOTNET_TOOL}" build "${FUGHETTA_CLR_COMPILERS}/fsharp/fughetta-fsharp.fsproj"
      --nologo "-p:FughettaOutput=${CLR_OUTPUT}"
    COMMAND "${CMAKE_COMMAND}" -E env "TMPDIR=${CLR_OUTPUT}/tmp"
      "${DOTNET_TOOL}" build "${FUGHETTA_CLR_COMPILERS}/csharp/fughetta-csharp.csproj"
      --nologo "-p:FughettaOutput=${CLR_OUTPUT}"
    COMMAND "${CMAKE_COMMAND}" -E touch "${CLR_OUTPUT}/built.stamp"
    DEPENDS ${CLR_COMPILER_SOURCES} "${CLR_SETTINGS}" "${DOTNET_TOOL}"
    VERBATIM)
  add_custom_target(clr-compilers ALL DEPENDS "${CLR_OUTPUT}/built.stamp")
endif()


find_program(GRADLE_TOOL NAMES ${GRADLE_LAUNCHERS} NAMES_PER_DIR)
if(GRADLE_TOOL)
  cmake_path(NATIVE_PATH GRADLE_TOOL GRADLE_NATIVE_TOOL)
  set(GRADLE_COMMAND "${GRADLE_NATIVE_TOOL}")
  cmake_path(GET GRADLE_TOOL EXTENSION LAST_ONLY GRADLE_SUFFIX)
  string(TOLOWER "${GRADLE_SUFFIX}" GRADLE_SUFFIX)
  if(GRADLE_BATCH_PREFIX AND GRADLE_SUFFIX MATCHES "^\\.(bat|cmd)$")
    list(PREPEND GRADLE_COMMAND ${GRADLE_BATCH_PREFIX})
  endif()
  set(JVM_OUTPUT "${PROJECT_BINARY_DIR}/jvm")
  set(FUGHETTA_GRADLE_USER_HOME "${JVM_OUTPUT}/home" CACHE PATH "Gradle user home for the compiler build")
  set(GRADLE_ENV
    "JAVA_TOOL_OPTIONS=-Djava.io.tmpdir=${JVM_OUTPUT}/tmp -Dkotlin.daemon.options=runFilesPath=${JVM_OUTPUT}/daemon"
    "GRADLE_USER_HOME=${FUGHETTA_GRADLE_USER_HOME}")
  file(MAKE_DIRECTORY "${JVM_OUTPUT}/tmp" "${FUGHETTA_GRADLE_USER_HOME}" "${JVM_OUTPUT}/daemon")
  execute_process(COMMAND "${CMAKE_COMMAND}" -E env ${GRADLE_ENV} ${GRADLE_COMMAND} --version
    OUTPUT_VARIABLE GRADLE_VERSION_OUTPUT RESULT_VARIABLE GRADLE_VERSION_STATUS ERROR_VARIABLE GRADLE_VERSION_ERROR)
  string(REGEX MATCH "Gradle ([0-9]+\\.[0-9]+(\\.[0-9]+)?)" GRADLE_VERSION_MATCH "${GRADLE_VERSION_OUTPUT}")
  set(GRADLE_VERSION "${CMAKE_MATCH_1}")
  if(NOT GRADLE_VERSION_STATUS EQUAL 0 OR NOT GRADLE_VERSION_MATCH OR GRADLE_VERSION VERSION_LESS 9.1)
    message(FATAL_ERROR "jvm-compilers require Gradle 9.1 or later for JVM 25; set GRADLE_TOOL to that executable. ${GRADLE_TOOL} reported '${GRADLE_VERSION}': ${GRADLE_VERSION_ERROR}")
  endif()
  set(FUGHETTA_GRADLE "${CMAKE_COMMAND}" -E env ${GRADLE_ENV}
    ${GRADLE_COMMAND} --no-daemon --console=plain
    --project-cache-dir "${JVM_OUTPUT}/gradle"
    "-Pkotlin.project.persistent.dir=${JVM_OUTPUT}/persistent"
    "-Pfughetta.buildDirectory=${JVM_OUTPUT}/output"
    -p "${FUGHETTA_JVM_COMPILERS}")
  set(FUGHETTA_COMPILER_kotlin "${JVM_OUTPUT}/output/fughetta-kotlin/install/fughetta-kotlin/lib/fughetta-kotlin.jar")
  set(FUGHETTA_COMPILER_scala "${JVM_OUTPUT}/output/fughetta-scala/install/fughetta-scala/lib/fughetta-scala.jar")
  list(APPEND FUGHETTA_COMPILERS kotlin scala)
  file(GLOB_RECURSE JVM_COMPILER_SOURCES CONFIGURE_DEPENDS
    "${FUGHETTA_JVM_COMPILERS}/host/*" "${FUGHETTA_JVM_COMPILERS}/kotlin/*" "${FUGHETTA_JVM_COMPILERS}/scala/*")
  add_custom_command(OUTPUT "${JVM_OUTPUT}/built.stamp"
    BYPRODUCTS "${FUGHETTA_COMPILER_kotlin}" "${FUGHETTA_COMPILER_scala}"
    COMMAND ${FUGHETTA_GRADLE} installDist
    COMMAND "${CMAKE_COMMAND}" -E touch "${JVM_OUTPUT}/built.stamp"
    DEPENDS ${JVM_COMPILER_SOURCES} "${FUGHETTA_JVM_COMPILERS}/build.gradle.kts" "${FUGHETTA_JVM_COMPILERS}/settings.gradle.kts"
      "${FUGHETTA_JVM_COMPILERS}/gradle.properties" "${GRADLE_TOOL}"
    VERBATIM)
  add_custom_target(jvm-compilers ALL DEPENDS "${JVM_OUTPUT}/built.stamp")
endif()
