---
name: fughetta
description: Work on a Fughetta project with other agents. Use when reading, editing, building or testing source through the Fughetta tools.
---

# Working in Fughetta

Every agent works on one shared history. You never take or release locks; the service learns what you read and holds what you write.

1. **Find, then read.** Use `symbol` for a declaration and `usages` for its users, `grep` for text. `read` a file or `path#symbol` before you change it.
2. **Change.** Use `edit` for a replacement and `write` for a whole file. A refusal names the reason:
   - `stale_scope`: someone changed what you read. Read it again and retry.
   - `scope_conflict`: another agent is writing that scope. Change something else, or `wait_for` the scope to get its new text when it is released.
3. **Check.** `run` a build or test target from `configurations`. A long run returns a job name; `wait_for` it.
4. **Notices.** A line starting with `notice:` at the end of any result means another agent changed something you read. Read it again before you write it.
5. **Undo your own work** with `diff` and `undo`; `redo` restores it. Only the main agent opens directions (`fork`), reads full `history` and changes `configure`.

## Directions (main agent)

To try exclusive approaches in parallel, `fork` a direction and put the line it returns (`Fughetta direction: <name>`) on its own line in the sub-agent's prompt; that sub-agent then works on the main line plus the direction. Compare with `diff select <name>`, adopt with `redo select <name>`, withdraw with `undo select <name>`. Hosts that cannot read the prompt keep a sub-agent on its parent's direction.
