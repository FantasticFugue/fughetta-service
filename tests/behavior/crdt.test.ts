import assert from "node:assert/strict";
import { test } from "bun:test";
import { AgentRuntime } from "../fixture";

test("concurrent disjoint edits rebase through CRDT and survive restart", async () => {
    const runtime = await AgentRuntime.start({
        files: {
            "src/pair.cpp": "int left() { return 1; }\nint right() { return 2; }\n",
        },
    });
    const wl = await runtime.worldline();
    const [alice, bob] = await Promise.all([wl.connect("alice"), wl.connect("bob")]);

    const base = await alice.read("src/pair.cpp");
    const [first, second] = await Promise.all([
        alice.patch(base, { replace: "return 1", with: "return 11" }),
        bob.patch(base, { replace: "return 2", with: "return 22" }),
    ]);

    const merged = await alice.read("src/pair.cpp");
    assert.match(merged.text ?? "", /return 11;[\s\S]*return 22;/);

    await alice.undo(first);
    const afterUndo = await bob.read("src/pair.cpp");
    assert.match(afterUndo.text ?? "", /return 1;[\s\S]*return 22;/);

    await runtime.restart();

    const observer = await wl.connect("observer");
    assert.equal((await observer.read("src/pair.cpp")).text, afterUndo.text);

    const redone = await observer.redo(first);
    const afterRedo = await observer.read("src/pair.cpp");
    assert.match(afterRedo.text ?? "", /return 11;[\s\S]*return 22;/);
    assert.equal(redone.revision, Math.max(first.revision, second.revision) + 2);
});

test("undo refuses with dependency_conflict when a later write builds on the undone text", async () => {
    const runtime = await AgentRuntime.start({
        files: { "src/seq.cpp": "int f() { return 0; }\n" },
    });
    const main = await runtime.shared.connect("main");
    const r0 = await main.read("src/seq.cpp");
    const c1 = await main.edit(r0, "return 0", "return 100");
    const c2 = await main.edit(c1, "100", "200");

    await assert.rejects(main.undo(c1), { code: "dependency_conflict" });

    await main.undo([c1.revision, c2.revision]);
    assert.match((await main.read("src/seq.cpp")).text ?? "", /return 0;/);
});

test("operationId replays committed writes idempotently and records operation_results", async () => {
    const runtime = await AgentRuntime.start();
    const wl = await runtime.worldline();
    const main = await wl.connect("main");

    const first = await main.write("src/idempotent.cpp", "int ok() { return 1; }\n", {
        operationId: "create-ok",
    });
    assert.equal(first.replayed, false);

    const replay = await main.write("src/idempotent.cpp", "int ok() { return 1; }\n", {
        operationId: "create-ok",
    });
    assert.equal(replay.replayed, true);
    assert.equal(replay.revision, first.revision);
});

test("on-disk mutation after baseline pinning does not alter CRDT state across restart", async () => {
    const runtime = await AgentRuntime.start({
        files: { "src/pinned.cpp": "int base() { return 1; }\n" },
    });
    const wl = await runtime.worldline();
    const main = await wl.connect("main");

    const before = await main.read("src/pinned.cpp");
    const first = await main.edit(before, "return 1", "return 2");

    await runtime.disk.edit("src/pinned.cpp", { replace: "return 1", with: "return 999" });
    const second = await main.edit(first, "return 2", "return 3");
    assert.match((await main.read("src/pinned.cpp")).text ?? "", /return 3;/);
    assert.equal(second.revision, 2);

    await runtime.restart();
    const after = await wl.connect("reader");
    assert.match((await after.read("src/pinned.cpp")).text ?? "", /return 3;/);
});

test("undo and redo validate selectors, reject double undo without committing, and replay ranges once", async () => {
    const runtime = await AgentRuntime.start();
    const main = await runtime.connect("main");

    await assert.rejects(main.call("history"), { code: "not_found" });
    await assert.rejects(main.call("undo", { select: "newest" }), { code: "invalid_argument" });

    const first = await main.write("src/undo.txt", "alpha\n");
    const second = await main.edit(first, "alpha", "beta");

    const undone = await main.undo(second);
    assert(undone.paths.includes("src/undo.txt"));
    assert.match((await main.read("src/undo.txt")).text ?? "", /alpha/);

    const { delta: doubleUndo } = await runtime.measure(async () => {
        await assert.rejects(main.undo(second), { code: "invalid_argument" });
    });
    assert.equal(doubleUndo.evaluation("edit.commit").completed, 0);

    const { delta: rangeRedo } = await runtime.measure(async () => {
        const redone = await main.redo([first.revision, second.revision]);
        assert(redone.writes.includes(`@${second.revision}`));
    });
    assert.match((await main.read("src/undo.txt")).text ?? "", /beta/);
    assert.equal(rangeRedo.evaluation("edit.commit").completed, 1);
});

test("move and restart preserve CRDT anchors and pre-move historical snapshots", async () => {
    const runtime = await AgentRuntime.start({
        files: { "a.txt": "abcdef" },
    });
    const wl = await runtime.worldline();
    const writer = await wl.connect("writer");

    const base = await writer.read("a.txt");
    const inserted = await writer.edit(base, "cd", "cXYZd", { operationId: "insert-xyz" });
    await writer.move("a.txt", "sub/b.txt");

    await runtime.disk.write("a.txt", "EXTERNALLY_MODIFIED_ON_DISK");
    await runtime.restart();

    const resumed = await wl.connect("writer");
    const replayed = await resumed.edit(base, "cd", "cXYZd", { operationId: "insert-xyz" });
    assert.equal(replayed.replayed, true);
    assert.equal(replayed.revision, inserted.revision);

    const current = await resumed.read("sub/b.txt");
    const second = await resumed.edit(current, "XYZ", "X!Z");
    assert.match((await resumed.read("sub/b.txt")).text ?? "", /abcX!Zdef/);
    assert.equal(second.revision, 3);

    const historical = await wl.snapshotAt(1, "a.txt");
    assert.match(historical.text ?? "", /abcXYZdef/);
});

test("three agents concurrently edit disjoint scopes from the same base revision", async () => {
    const runtime = await AgentRuntime.start({
        files: {
            "src/trio.cpp": [
                "int first() { return 1; }",
                "int second() { return 2; }",
                "int third() { return 3; }",
                "",
            ].join("\n"),
        },
    });
    const wl = await runtime.worldline();
    const [a, b, c] = await Promise.all([wl.connect("a"), wl.connect("b"), wl.connect("c")]);
    const base = await a.read("src/trio.cpp");

    await Promise.all([
        a.edit(base, "return 1", "return 10"),
        b.edit(base, "return 2", "return 20"),
        c.edit(base, "return 3", "return 30"),
    ]);

    const final = (await a.read("src/trio.cpp")).text ?? "";
    assert.match(final, /return 10;/);
    assert.match(final, /return 20;/);
    assert.match(final, /return 30;/);
});

test("edit enforces line-range, symbol-range, replaceAll, ambiguous_match, and empty old_string", async () => {
    const runtime = await AgentRuntime.start({
        files: {
            "src/dup.cpp": [
                "int alpha() { return 1; }",
                "int beta() { return 1; }",
                "",
            ].join("\n"),
        },
    });
    const agent = await runtime.connect("editor");
    const r0 = await agent.read("src/dup.cpp");

    await assert.rejects(agent.edit(r0, "", "x"), { code: "invalid_argument" });
    await assert.rejects(agent.edit(r0, "return 1", "return 9"), { code: "ambiguous_match" });

    const symBase = { worldline: r0.worldline, path: "src/dup.cpp#beta", revision: r0.revision };
    const r1 = await agent.edit(symBase, "return 1", "return 2");
    assert.match((await agent.read("src/dup.cpp")).text ?? "", /alpha\(\) \{ return 1; \}[\s\S]*beta\(\) \{ return 2; \}/);

    const lineBase = { worldline: r1.worldline, path: "src/dup.cpp:1-1", revision: r1.revision };
    const r2 = await agent.edit(lineBase, "return 1", "return 7");
    assert.match((await agent.read("src/dup.cpp")).text ?? "", /alpha\(\) \{ return 7; \}[\s\S]*beta\(\) \{ return 2; \}/);

    const r3 = await agent.edit({ worldline: r2.worldline, path: "src/dup.cpp", revision: r2.revision }, "return", "return ", { replaceAll: true });
    assert.match((await agent.read("src/dup.cpp")).text ?? "", /return  7;[\s\S]*return  2;/);
    assert.equal(r3.revision, 3);
});

test("write requires base_revision when overwriting and rejects stale base_revision", async () => {
    const runtime = await AgentRuntime.start({
        files: { "src/doc.cpp": "int v() { return 1; }\n" },
    });
    const [alice, bob] = await Promise.all([runtime.connect("alice"), runtime.connect("bob")]);
    const r0 = await bob.read("src/doc.cpp");

    await assert.rejects(bob.write("src/doc.cpp", "int v() { return 2; }\n"), { code: "observation_required" });
    await alice.edit(r0, "return 1", "return 2");
    await assert.rejects(bob.write("src/doc.cpp", "int v() { return 3; }\n", { baseRevision: r0.revision }), {
        code: "stale_scope",
    });
});

test("historical revisions reject all mutating operations", async () => {
    const runtime = await AgentRuntime.start({
        files: { "src/ro.cpp": "int ro() { return 1; }\n" },
    });
    const agent = await runtime.connect("main");
    const r0 = await agent.read("src/ro.cpp");
    const c1 = await agent.edit(r0, "return 1", "return 2");

    await assert.rejects(
        agent.call("edit", {
            path: "src/ro.cpp",
            base_revision: 0,
            old_string: "return 1",
            new_string: "return 3",
            revision: 0,
        }),
        { code: "invalid_argument" },
    );
    await assert.rejects(
        agent.call("write", { path: "src/new.cpp", content: "int n();\n", revision: 0 }),
        { code: "invalid_argument" },
    );
    await assert.rejects(
        agent.call("move", { path: "src/ro.cpp", to: "src/moved.cpp", revision: 0 }),
        { code: "invalid_argument" },
    );
    await assert.rejects(
        agent.call("remove", { path: "src/ro.cpp", revision: 0 }),
        { code: "invalid_argument" },
    );
    await assert.rejects(
        agent.call("undo", { select: `@${c1.revision}`, revision: 0 }),
        { code: "invalid_argument" },
    );
});

test("undo and redo handle cross-file ranges, refuse moved/removed files, and reject mismatched operationId", async () => {
    const runtime = await AgentRuntime.start({
        files: {
            "src/a.cpp": "int a() { return 1; }\n",
            "src/b.cpp": "int b() { return 2; }\n",
        },
    });
    const main = await runtime.connect("main");
    const a0 = await main.read("src/a.cpp");
    const b0 = await main.read("src/b.cpp");

    const c1 = await main.edit(a0, "return 1", "return 11", { operationId: "op-a" });
    const c2 = await main.edit(b0, "return 2", "return 22");

    await assert.rejects(
        main.edit(a0, "return 1", "return 99", { operationId: "op-a" }),
        { code: "invalid_argument" },
    );

    const undone = await main.undo([c1.revision, c2.revision]);
    assert.equal(undone.writes.length, 2);
    assert.match((await main.read("src/a.cpp")).text ?? "", /return 1;/);
    assert.match((await main.read("src/b.cpp")).text ?? "", /return 2;/);

    const redone = await main.redo([c1.revision, c2.revision]);
    assert.equal(redone.writes.length, 2);
    assert.match((await main.read("src/a.cpp")).text ?? "", /return 11;/);
    assert.match((await main.read("src/b.cpp")).text ?? "", /return 22;/);

    await main.move("src/a.cpp", "src/a_moved.cpp", { operationId: "op-move" });
    await main.remove("src/b.cpp", { operationId: "op-remove" });
    assert.equal((await main.move("src/a.cpp", "src/a_moved.cpp", { operationId: "op-move" })).replayed, true);
    assert.equal((await main.remove("src/b.cpp", { operationId: "op-remove" })).replayed, true);

    await assert.rejects(main.undo(c2), {
        code: "invalid_argument",
        message: /not to be moved or removed since/,
    });
});
