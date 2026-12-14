import assert from "node:assert/strict";
import { test } from "bun:test";
import { AgentRuntime } from "../fixture";

test("an agent follows its bound worldline across edits, rebinding, and undo/redo", async () => {
    const runtime = await AgentRuntime.start();
    const main = await runtime.connect("main");
    const path = "src/answer.cpp";
    await main.write(path, "int answer() { return 1; }\n");

    const branch = await main.fork();
    const child = await main.child("child", { worldline: branch });
    const inherited = await child.read(path);
    const change = await child.edit(inherited, "return 1", "return 2");

    assert.equal((await child.presence())?.worldline, branch.name);
    assert.match((await child.read(path)).text ?? "", /return 2/);

    child.bind(runtime.shared);
    assert.equal((await child.read(path)).text, inherited.text);
    assert.equal((await child.presence())?.worldline, runtime.shared.name);
    assert.equal((await main.read(path)).text, inherited.text);

    main.bind(branch);
    await main.undo(change);
    assert.equal((await main.read(path)).text, inherited.text);
    await main.redo(change);
    assert.match((await main.read(path)).text ?? "", /return 2/);
});

test("runtime can create independent worldlines directly and inspect historical snapshots", async () => {
    const runtime = await AgentRuntime.start({
        files: { "hello.cpp": "int value() { return 10; }\n" },
    });
    const [left, right] = await runtime.worldlines(2);
    const [alice, bob] = await Promise.all([left.connect("alice"), right.connect("bob")]);

    const a0 = await alice.read("hello.cpp");
    const b0 = await bob.read("hello.cpp");
    await alice.edit(a0, "10", "20");
    await bob.edit(b0, "10", "30");

    assert.match((await alice.read("hello.cpp")).text ?? "", /return 20;/);
    assert.match((await bob.read("hello.cpp")).text ?? "", /return 30;/);

    const historical = await left.snapshotAt(0, "hello.cpp");
    assert.match(historical.text ?? "", /return 10;/);
    assert.equal(await runtime.disk.read("hello.cpp"), "int value() { return 10; }\n");
});

test("forked worldline reuses semantic contract lookup while rebuilding changed body", async () => {
    const runtime = await AgentRuntime.start({
        files: { "hello.cpp": "int answer() { return 41; }\n" },
    });
    const main = await runtime.shared.connect("main");
    const initial = await main.diagnostics("hello.cpp#answer", { object: true });
    assert.equal(initial.diagnostics.length, 0);
    assert(initial.object);

    const branch = await runtime.shared.fork();
    const worker = await branch.connect("worker", { parent: main });
    const before = await worker.read("hello.cpp");

    const { result, delta } = await runtime.measure(async () => {
        await worker.edit(before, "41", "42");
        return worker.diagnostics("hello.cpp#answer", { object: true });
    });

    assert.equal(result.diagnostics.length, 0);
    assert(result.object);
    assert.equal(delta.evaluation("semantic.lookup").cache_hits, 1);
    assert.equal(delta.evaluation("llvm.object").completed, 1);
});

test("multi-level worldline tree preserves lineage, isolation, and zero-recompute inheritance", async () => {
    const runtime = await AgentRuntime.start({
        files: { "src/lib.cpp": "int base() { return 1; }\n" },
    });
    const rootAgent = await runtime.shared.connect("root");
    const r0 = await rootAgent.read("src/lib.cpp");
    await rootAgent.edit(r0, "return 1;", "return 10;");
    await rootAgent.diagnostics("src/lib.cpp#base", { object: true });

    const [wlA, wlB] = await runtime.shared.fork(2);
    const wlA1 = await wlA.fork();

    const [agentA, agentA1, agentB] = await Promise.all([
        wlA.connect("agentA"),
        wlA1.connect("agentA1"),
        wlB.connect("agentB"),
    ]);

    const { delta: inherited } = await runtime.measure(async () => {
        const rep = await agentA1.diagnostics("src/lib.cpp#base", { object: true });
        assert.equal(rep.diagnostics.length, 0);
        assert(rep.object);
    });
    assert.equal(inherited.compilerRuns, 0);
    assert.equal(inherited.evaluation("llvm.object").executions, 0);

    const aRead = await agentA.read("src/lib.cpp");
    await agentA.edit(aRead, "return 10;", "return 20;");
    await agentA1.write("src/only_a1.cpp", "int leaf() { return 99; }\n");

    assert.match((await agentA.read("src/lib.cpp")).text ?? "", /return 20;/);
    assert.match((await agentA1.read("src/lib.cpp")).text ?? "", /return 10;/);
    assert.match((await agentB.read("src/lib.cpp")).text ?? "", /return 10;/);
    await assert.rejects(agentA.read("src/only_a1.cpp"), { code: "not_found" });
    await assert.rejects(agentB.read("src/only_a1.cpp"), { code: "not_found" });
});

test("independent worldlines with equivalent edits reuse compilation products by content", async () => {
    const runtime = await AgentRuntime.start({
        files: { "src/calc.cpp": "int calc(int x) { return x + 1; }\n" },
    });
    const [wlA, wlB] = await runtime.worldlines(2);
    const [alice, bob] = await Promise.all([wlA.connect("alice"), wlB.connect("bob")]);

    const [a0, b0] = await Promise.all([alice.read("src/calc.cpp"), bob.read("src/calc.cpp")]);
    await Promise.all([
        alice.edit(a0, "x + 1", "x + 2"),
        bob.edit(b0, "x + 1", "x + 2"),
    ]);

    const first = await alice.diagnostics("src/calc.cpp#calc", { object: true });
    assert.equal(first.diagnostics.length, 0);
    assert(first.object);

    const { result: second, delta } = await runtime.measure(() =>
        bob.diagnostics("src/calc.cpp#calc", { object: true }),
    );
    assert.equal(second.diagnostics.length, 0);
    assert.equal(second.object, first.object);
    assert.equal(delta.compilerRuns, 0);
    assert.equal(delta.evaluation("llvm.object").executions, 0);
});

test("comment and whitespace edits across worldlines reuse both contract and object", async () => {
    const runtime = await AgentRuntime.start({
        files: { "src/fmt.cpp": "int compute() { return 5; }\n" },
    });
    const main = await runtime.shared.connect("main");
    const first = await main.diagnostics("src/fmt.cpp#compute", { object: true });
    assert(first.object);

    const branch = await runtime.shared.fork();
    const worker = await branch.connect("worker");
    const base = await worker.read("src/fmt.cpp");

    const { result: second, delta } = await runtime.measure(async () => {
        await worker.edit(base, "return 5;", "/* note */   return 5;");
        return worker.diagnostics("src/fmt.cpp#compute", { object: true });
    });
    assert.equal(second.diagnostics.length, 0);
    assert.equal(second.object, first.object);
    assert.equal(delta.evaluation("semantic.lookup").cache_hits, 1);
    assert.equal(delta.evaluation("llvm.object").executions, 0);
});
