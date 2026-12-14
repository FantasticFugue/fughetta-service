import assert from "node:assert/strict";
import { test } from "bun:test";
import { AgentRuntime } from "../fixture";

test("stdio hook suspends and resumes a project with its agents and contract subscriptions", async () => {
    const runtime = await AgentRuntime.start({
        files: { "src/other.cpp": "int other() { return 0; }\n" },
    });
    const [writer, watcher] = await Promise.all([runtime.connect("writer"), runtime.connect("watcher")]);

    const made = await writer.write(
        "src/kept.cpp",
        "int kept(int v) { return v; }\nint twice(int v) { return kept(v) * 2; }\n",
        { operationId: "create-kept" },
    );
    const quiet = await writer.edit(made, "return v;", "return v + 0;");
    assert.match((await watcher.read("src/kept.cpp")).text ?? "", /return v \+ 0;/);

    assert.equal(await runtime.hooks.suspend(), true);
    assert.deepEqual(await runtime.handles(), new Set(["watcher", "writer"]));

    const loud = await writer.edit(quiet, "int kept(int v)", "int kept(long v)");
    assert(loud.contract_conflicts.some(c => c.observer === "watcher" && c.contract.name.includes("kept")));
});

test("stdio hook adjusts agent_idle so expired observers stop receiving contract conflicts", async () => {
    const runtime = await AgentRuntime.start({
        files: { "src/shape.cpp": "int area(int w) { return w * w; }\n" },
    });
    const [writer, watcher] = await Promise.all([runtime.connect("writer"), runtime.connect("watcher")]);
    const r0 = await watcher.read("src/shape.cpp");

    await runtime.hooks.setAgentIdle(-1);
    const changed = await writer.edit(r0, "int area(int w)", "int area(long w)");
    assert.equal(changed.contract_conflicts.length, 0);
});

test("stdio repetitions hook verifies zero repeated computations across forked worldlines", async () => {
    const runtime = await AgentRuntime.start({
        files: { "src/lib.cpp": "int answer() { return 41; }\n" },
    });
    const main = await runtime.shared.connect("main");
    await main.diagnostics("src/lib.cpp#answer", { object: true });
    await main.diagnostics("src/lib.cpp#answer", { object: true });

    const [wlA, wlB] = await runtime.shared.fork(2);
    const [a, b] = await Promise.all([wlA.connect("a"), wlB.connect("b")]);
    await Promise.all([
        a.diagnostics("src/lib.cpp#answer", { object: true }),
        b.diagnostics("src/lib.cpp#answer", { object: true }),
    ]);

    const rep = await runtime.hooks.repetitions();
    assert(rep.runs > 0);
    assert.equal(rep.repeated_runs, 0);
    assert.equal(rep.repeated_results, 0);
    assert.equal(rep.repeated_products, 0);
    assert.equal(rep.repeated_writes, 0);
    assert.equal(rep.observed, 0);
});
