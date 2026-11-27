---
name: fughetta
description: Find symbols, read and edit source, and run builds and tests in a Fughetta project through MCP.
---

# Working in a Fughetta workspace

Use `symbol_inspect` for signatures, types, definitions, and function bodies.
Use `source_read` for numbered source and `source_edit` for changes. Copy the
source after the line-number marker when passing `old_text`. Use `source_search`
to find literal text in the selected revision, or pass `regex: true` for an RE2 pattern. Set `export_all: true` when
you need every matching line in a JSON report. Your
project-bound connection supplies the project. The agent plugin opens a session on
your first read and carries it on later reads, edits, queries, builds, and tests. For a direct edit without a session, pass
the `observed` revision returned by the target read.

## Read, edit, and verify

1. **Read the target.** Call `symbol_inspect` with a name such as `render` or
   a location such as `src/ui.cpp#render` or `src/ui.cpp:42:8`. A callable
   result includes its signature, one-hop type surface, parameter producers,
   return-value consumers, and the body when available. Use
   `symbol_relations` for references or to follow calls and FFI bindings.
   If analysis is in progress, query the same revision and configuration again.
   When a query returns an overview, pass a group's `select` arguments to
   the same tool to focus on its source range.
   To select a returned declaration, pass its `symbol_id` and `context`
   in `selector.entity` at that revision.
   If preparation returns partial coverage, repeat it with the same revision,
   configuration, and scope. The service resumes matching saved work.
2. **Apply a focused edit.** Pass `path`, `old_text`, and
   `new_text` to `source_edit`. Include `scope` (for example
   `src/ui.cpp#render`) when the same text occurs in more than one place.
   Use the `changes` array to commit several edits atomically. The session
   records the revision of source returned by reads. Supply `observed`
   explicitly when working from a specific revision outside those reads.
   On `stale_scope`, read the changed scope before retrying. On
   `scope_conflict`, use the reported session and scope to coordinate with
   the holder. The plugin supplies a stable operation identifier for writes.
   Direct callers supply an `operation_id` and reuse it with the same request
   to recover the recorded result after an interruption.
3. **Use the returned `reach` to check the edit.** For `body_only`, use
   `symbol_check` diagnostics and follow relevant callers with
   `symbol_relations`. For `syntax_body_only`, include semantic and test
   coverage for changes to inferred type or behavior. For
   `declaration_touched`, call `symbol_check` with `action: "impact"`,
   `from` and `to` set to the revisions before and after the edit, and
   `changes: ["declaration"]`. For `ffi_boundary_touched`, check
   both endpoints of the binding. Run the relevant build or test with
   `execute` to verify the current source. Supply `version` to verify a specific
   recorded revision.

## Coordinate with sub-agents

The plugin opens a child session for each sub-agent using its host ancestry.
Every committed edit is visible immediately. Use `scope(acquire)` with
`path#name`, `path:line`, or `path` to reserve regions before dispatch. Use
`scope(close)` when you finish and `history(receipt)` to retrieve a write receipt.
