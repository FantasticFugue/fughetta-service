---
name: fughetta
description: Find symbols, read and edit source, and run builds and tests in a Fughetta project through MCP.
---

# Working in a Fughetta workspace

Every agent works on the same project history. The plugin names the calling
agent and its parent on each call. The service records what each agent read
and locks the smallest syntax scope around each write until the agent ends or
undoes the write. There is nothing to open, renew or release.

The tool list carries the final tool surface. A tool that is not connected yet
answers `not_implemented` and names the tool to use in the meantime. History,
`fork` and `configure` are for the main agent only.

## Read, edit, and verify

1. **Read the target.** Call `symbol_inspect` with a name such as `render` or
   a location such as `src/ui.cpp#render` or `src/ui.cpp:42:8`. A callable
   result includes its signature, one-hop type surface, parameter producers,
   return-value consumers, and the body when available. Use
   `symbol_relations` for references or to follow calls and FFI bindings.
   Use `source_read` for numbered source and `source_search` for literal text,
   or pass `regex: true` for an RE2 pattern.
   If analysis is in progress, query the same revision and configuration again.
   When a query returns an overview, pass a group's `select` arguments to
   the same tool to focus on its source range.
2. **Apply a focused edit.** Pass `path`, `old_text`, and `new_text` to
   `source_edit`. Copy the source after the line-number marker. Include
   `scope` (for example `src/ui.cpp#render`) when the same text occurs in more
   than one place. Use the `changes` array to commit several edits atomically.
   On `stale_scope`, read the changed scope before retrying. On
   `scope_conflict`, the response names the locked scope and the agent that
   holds it; work elsewhere or retry after it finishes. The plugin retries an
   interrupted write under the same operation number, so it is applied once.
3. **Use the returned `reach` to check the edit.** For `body_only`, use
   `symbol_check` diagnostics and follow relevant callers with
   `symbol_relations`. For `syntax_body_only`, include semantic and test
   coverage for changes to inferred type or behavior. For
   `declaration_touched`, call `symbol_check` with `action: "impact"`,
   `from` and `to` set to the revisions before and after the edit, and
   `changes: ["declaration"]`. For `ffi_boundary_touched`, check
   both endpoints of the binding. Run the relevant build or test with
   `execute` to verify the current source.

## Coordinate with sub-agents

Sub-agents edit the same source. Every committed edit is visible immediately.
Give sub-agents parts of the code that depend on each other as little as
possible; a sub-agent's locks go when it ends. Use `contributions` with action
`history` to see who changed what, and `reverse` to undo one contribution
without touching later unrelated ones.
