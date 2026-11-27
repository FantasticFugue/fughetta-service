# AGENTS.md — fughetta-service

This repository builds one C++ executable, `fughetta-service`. Its gateway
process manages source and worker child processes. The console, the marketing site and the design system live in
their own repositories and are not built here.

## Where to look first

| Question | File |
| --- | --- |
| Usage, build, and service layout | `README.md` |
| The current worldline protocol | `tools::worldline::input` in `src/gateway/worldlines.cppm`, exposed by `src/gateway/routes.cppm` |
| Per-directory conventions | the nearest `AGENTS.md` below this one |

## Dependencies

Third-party dependencies come from vcpkg; `vcpkg.json` is the manifest and
`vcpkg-configuration.json` pins the builtin registry. httpant is fetched from
the head of its main branch by `FetchContent` in `cmake/dependencies.cmake` and
built as a subproject, so its module BMIs are compiled by this build's compiler;
the manifest lists its dependencies too. `FetchContent` stays until httpant has
a vcpkg port. A local checkout replaces the fetched one through
`FETCHCONTENT_SOURCE_DIR_HTTPANT`. The tree-sitter grammars that the `syntax`
module parses with are fetched the same way: C++ from the head of the
`FantasticFugue/tree-sitter-cpp` fork, the others pinned to tested commits.
Only their checked-in `parser.c` and `scanner.c` are compiled; the grammars are
never regenerated. A local checkout replaces one through
`FETCHCONTENT_SOURCE_DIR_<NAME>`, for example
`FETCHCONTENT_SOURCE_DIR_TREE_SITTER_CPP`. `cmake/platform/<system>.cmake` describes
each target system: its platform units, its I/O backend (epoll on Linux, io_uring for deployment,
IOCP on Windows, kqueue on macOS) and its service-manager template;
`tests/platform/<system>.cmake` adds that system's tests. Platform choices go in
those files, not in `if()` branches elsewhere. The layers link
`httpant::httpant`, `httpant::io` and `httpant::tls`.

`cmake/toolchain.cmake` reads `CLANG_ROOT` and `VCPKG_ROOT` from the
environment and writes the vcpkg triplet into the build directory. Everything
builds with clang and libc++: the platform's clang (`clang++-23` or newer, `clang-cl` on Windows), or
the clang tree named by `CLANG_ROOT`, compiling the library `CLANG_STDLIB`
selects (`libc++` by default, or `libstdc++` on Linux). On Windows clang-cl
compiles for the MSVC ABI (`<arch>-pc-windows-msvc`) with libc++ and the static
CRT. CMake 4.5's `import std` support synthesizes the std module from the
selected library's own manifest, the compiler's own scanner and archivers are
named over the packaged ones, and the ports build with the same compiler, tools
and flags. CI checks vcpkg out at the
baseline in `vcpkg-configuration.json`, which must be a microsoft/vcpkg commit.

## Build and verify

```sh
cmake --preset debug
cmake --build --preset debug
ctest --preset debug
```

`async` imports the execution definitions exported by `httpant.io`. Native
resources and networking senders belong to that package; `native` adds Fughetta's
placement and reconnect policy. HTTP code awaits `http::coroutine` directly.
The application task promise uses `as_awaitable` to propagate cancellation
across that coroutine boundary. TLS uses `httpant.tls` over `web::stream` and
native sockets. The local `tls` module parses Worker gateway addresses. Keep
certificate rejection typed and send `close_notify` after normal session ends;
WebSocket peer closure reaches the jobs reader as `io::closed`.

Register every source file with a target. `cmake/modules.cmake` and
`CMakeLists.txt` register production modules, using `cmake/platform/` to select
platform units. `tests/CMakeLists.txt` and `tests/platform/` register tests.

## Source rules

- Module files use a single word for their own responsibility under `src/<layer>/`.
  Host Executor modules use `host.*`. The platform module `host` exposes the
  operating system and machine information.
- An implementation unit sits beside its interface and is named for what it
  implements (`database.cppm` implements `local_node`).
- Layer targets are named for their directories under `src/`. The foundation is
  `core`, `platform`, `io`, then `model`. `toolchain` and `languages` depend on
  `model`. `session` combines those three layers, and `gateway`, `source` and
  `worker` each depend on `session`. The `host` target uses `session` and the
  gateway's keyring. `service` composes `gateway`, `source`, `worker` and `host`.
  `cmake/modules.cmake` registers the layers and their links. The platform
  descriptors select the Host Executor role implementation compiled into `service`.
- Runtime constants live in `src/core/constants.cppm`.
- `src/fughetta-service.cpp` is the executable entry. `src/service/` holds the
  role entry points and process runtime.
- `allocation` owns the shared budget. Production pools and subprocess work
  must use that allocation.

## What is not here any more

The customer and operator UIs share the `console` repository. That repository
also owns the hosted gateway and the `fugadmin` CLI and MCP server. The public
site and component library live in `landing` and `components`. For frontend
changes that need a Core API update, document the `/api/v1` or `/mcp` change
in the consuming frontend repository.
