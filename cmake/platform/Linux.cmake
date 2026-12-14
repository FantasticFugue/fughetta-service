include("${CMAKE_CURRENT_LIST_DIR}/posix.cmake")
list(APPEND SYSTEM_UNITS linux/kernel)
list(APPEND PLATFORM_IMPLEMENTATION linux/posix linux/affinity)
set(HTTPANT_IO_BACKEND epoll CACHE STRING "Native I/O mechanism")
set(DAEMON_DEFINITION fughetta-service.service)
set(DAEMON_INSTALL_NAME fughetta-service@.service)

add_link_options(LINKER:-z,pack-relative-relocs)
