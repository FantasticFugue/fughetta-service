import assert from "node:assert/strict";
import { test } from "bun:test";
import { AgentRuntime } from "../fixture";

test("a stale edit identifies the other writer and shows the current scope", async () => {
    const path = "src/answer.cpp";
    const runtime = await AgentRuntime.start({
        files: { [path]: "int answer() { return 1; }\n" },
    });
    const [alice, bob] = await Promise.all([runtime.connect("alice"), runtime.connect("bob")]);
    const before = await bob.read(path);
    await alice.edit(before, "return 1", "return 2");

    await assert.rejects(bob.edit(before, "return 1", "return 3"), {
        code: "stale_scope",
        message: /was last written by alice[\s\S]*int answer\(\) \{ return 2; \}/,
    });
});

test("scope overlaps carry the previous author's prompt and transfer ownership on edit", async () => {
    const runtime = await AgentRuntime.start();
    const holder = await runtime.connect("holder", { prompt: "make the numbers bigger" });
    const taker = await runtime.connect("taker");

    const created = await holder.write("src/locks.cpp", "int one() { return 1; }\nint two() { return 2; }\n");
    const writers = await taker.query("src/locks.cpp");
    assert.match(writers.writers ?? "", /holder/);

    const taken = await taker.edit(created, "return 1", "return 10");
    assert(taken.scope_overlaps.some(line => line.includes("holder") && line.includes("make the numbers bigger")));

    const repeated = await taker.edit(taken, "return 10", "return 11");
    assert.equal(repeated.scope_overlaps.length, 0);

    const inner = await holder.edit(repeated, "return 2", "return 20");
    assert.equal(inner.scope_overlaps.length, 0);

    const holderScopes = await holder.query();
    assert(holderScopes.written.some(s => s.startsWith("src/locks.cpp#two since @")));
    assert(!holderScopes.written.some(s => s.startsWith("src/locks.cpp#one")));

    const takerScopes = await taker.query();
    assert(takerScopes.written.some(s => s.startsWith("src/locks.cpp#one since @")));
    assert(!takerScopes.written.some(s => s.startsWith("src/locks.cpp#two")));

    const mover = await runtime.connect("mover");
    const moved = await mover.move("src/locks.cpp", "src/held.cpp");
    assert(moved.scope_overlaps.some(line => line.includes("taker")));
    assert(moved.scope_overlaps.some(line => line.includes("holder")));

    const followed = await taker.query();
    assert(followed.written.some(s => s.startsWith("src/held.cpp#one since @")));

    const agents = await runtime.agents();
    const takerPresence = agents.find(a => a.handle === "taker");
    assert(takerPresence?.scopes.some(s => s.path === "src/held.cpp#one" && s.since.startsWith("@")));
});

test("contract conflicts trigger on signature edits, moves, and removals, but not private body edits", async () => {
    const runtime = await AgentRuntime.start({
        files: {
            "src/shape.cpp": "int area(int w) { return w * w; }\nint twice(int w) { return area(w) * 2; }\n",
        },
    });
    const [writer, watcher] = await Promise.all([runtime.connect("writer"), runtime.connect("watcher")]);
    const r0 = await watcher.read("src/shape.cpp");

    const quiet = await writer.edit(r0, "w * w", "w * w * 1");
    assert.equal(quiet.contract_conflicts.length, 0);

    const loud = await writer.edit(quiet, "int area(int w)", "int area(long w)");
    assert(loud.contract_conflicts.some(c => c.observer === "watcher" && c.contract.name.includes("area")));

    const moved = await writer.move("src/shape.cpp", "geometry/shape.cpp");
    assert(moved.contract_conflicts.some(c => c.observer === "watcher" && c.contract.module === "src/shape.cpp"));

    await watcher.read("geometry/shape.cpp");
    const removed = await writer.remove("geometry");
    assert(removed.contract_conflicts.some(c => c.observer === "watcher" && c.contract.module === "geometry/shape.cpp"));
});

test("incomplete writes are reported and filtered out of the complete projection until mended", async () => {
    const runtime = await AgentRuntime.start({
        files: {
            "src/shape.cpp": "int area(int w) { return w * w; }\nint twice(int w) { return area(w) * 2; }\n",
        },
    });
    const main = await runtime.connect("main");
    const base = await main.read("src/shape.cpp");

    const half = await main.edit(base, "return area(w) * 2;", "return area((w) * 2;");
    assert(half.incomplete.length > 0);
    assert.equal(half.incomplete[0].revision, half.revision);

    const report = await main.diagnostics("src/shape.cpp");
    assert(report.diagnostics.some(d => d.code === "incomplete_write"));

    const mended = await main.edit(half, "return area((w) * 2;", "return area((w)) * 2;");
    assert.equal(mended.incomplete.length, 0);
});
