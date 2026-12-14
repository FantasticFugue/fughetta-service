import assert from "node:assert/strict";
import { test } from "bun:test";
import { AgentRuntime } from "../fixture";

test("complete projection shields downstream callers from another agent's incomplete write", async () => {
    const runtime = await AgentRuntime.start({
        files: {
            "src/math.cpp": "int value() { return 41; }\n",
            "src/app.cpp": "int value();\nint main() { return value() + 1; }\n",
        },
    });
    const [alice, bob] = await Promise.all([runtime.connect("alice"), runtime.connect("bob")]);
    const base = await alice.read("src/math.cpp");

    const cleanBefore = await bob.diagnostics("src/app.cpp", { link: ["src/math.cpp"] });
    assert.equal(cleanBefore.diagnostics.length, 0);

    const half = await alice.edit(base, "return 41;", "return (41;");
    assert(half.incomplete.some(item => item.revision === half.revision));

    const aliceDiag = await alice.diagnostics("src/math.cpp");
    assert(aliceDiag.diagnostics.some(d => d.code === "incomplete_write"));

    const bobDiag = await bob.diagnostics("src/math.cpp");
    assert.equal(bobDiag.diagnostics.filter(d => d.severity === "error").length, 0);

    const bobApp = await bob.diagnostics("src/app.cpp");
    assert.equal(bobApp.diagnostics.filter(d => d.severity === "error").length, 0);

    const mended = await alice.edit(half, "return (41;", "return (42);");
    assert.equal(mended.incomplete.length, 0);

    const afterMend = await alice.diagnostics("src/math.cpp");
    assert.equal(afterMend.diagnostics.length, 0);
});

test("complete projection keeps one agent's complete edit while filtering another agent's incomplete edit", async () => {
    const runtime = await AgentRuntime.start({
        files: {
            "src/pair.cpp": "int left() { return 1; }\nint right() { return 2; }\n",
        },
    });
    const [alice, bob] = await Promise.all([runtime.connect("alice"), runtime.connect("bob")]);
    const base = await alice.read("src/pair.cpp");

    const aliceHalf = await alice.edit(base, "return 1;", "return ((1;");
    assert(aliceHalf.incomplete.some(item => item.revision === aliceHalf.revision));

    const bobComplete = await bob.edit(base, "return 2;", "return 20;");
    assert.equal(bobComplete.incomplete.length, 0);

    const bobCheck = await bob.diagnostics("src/pair.cpp#right", { object: true });
    assert.equal(bobCheck.diagnostics.filter(d => d.severity === "error").length, 0);
    assert(bobCheck.symbols.some(s => s.role === "definition" && s.name === "right"));
    assert(bobCheck.object);

    const aliceCheck = await alice.diagnostics("src/pair.cpp");
    assert(aliceCheck.diagnostics.some(d => d.code === "incomplete_write"));
});

test("undoing an incomplete write removes incomplete_write diagnostics without recompiling unchanged projection", async () => {
    const runtime = await AgentRuntime.start({
        files: { "src/clean.cpp": "int answer() { return 7; }\n" },
    });
    const main = await runtime.connect("main");
    await main.diagnostics("src/clean.cpp#answer", { object: true });

    const base = await main.read("src/clean.cpp");
    const half = await main.edit(base, "return 7;", "return (7;");
    assert(half.incomplete.length > 0);

    const { result: duringHalf, delta: halfDelta } = await runtime.measure(() =>
        main.diagnostics("src/clean.cpp#answer", { object: true }),
    );
    assert(duringHalf.diagnostics.some(d => d.code === "incomplete_write"));
    assert.equal(halfDelta.evaluation("llvm.object").executions, 0);

    await main.undo(half);
    const { result: afterUndo, delta: undoDelta } = await runtime.measure(() =>
        main.diagnostics("src/clean.cpp#answer", { object: true }),
    );
    assert.equal(afterUndo.diagnostics.length, 0);
    assert.equal(undoDelta.evaluation("llvm.object").executions, 0);
});
