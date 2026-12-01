# The POSIX provider Linux and macOS share; each adds its own units after it.
set(PLATFORM_FAMILY posix)
set(PLATFORM_MODULES posix/descriptor posix/posix)
set(PLATFORM_IMPLEMENTATION posix/uname posix/sigwait posix/create posix/flush)
set(GRADLE_LAUNCHERS gradle)
# Test suites share one library that holds every layer, so a build with tests
# compiles the layers as position-independent code.
set(TESTING_LIBRARY SHARED)
set(CMAKE_POSITION_INDEPENDENT_CODE ${FUGHETTA_BUILD_TESTS})
