import assert from "node:assert/strict";
import { test } from "bun:test";
import { AgentRuntime, HttpError } from "../fixture";

test("a child agent leaves the project when its final MCP session closes", async () => {
    const runtime = await AgentRuntime.start();
    const main = await runtime.connect("main");
    const path = "notes.txt";
    await main.write(path, "shared notes\n");

    const child = await main.child("child");
    const second = await child.anotherSession();
    await Promise.all([child.read(path), second.read(path)]);
    await child.close();

    const active = await second.presence();
    assert.equal(active?.parent, main.handle);
    assert.equal(active?.worldline, runtime.shared.name);

    await second.close();
    assert.deepEqual(await runtime.handles(), new Set(["main"]));
});

test("sub-agents cannot call main-agent-only tools", async () => {
    const runtime = await AgentRuntime.start({
        files: { "a.cpp": "int f() { return 1; }\n" },
    });
    const main = await runtime.connect("main");
    const base = await main.read("a.cpp");
    const change = await main.edit(base, "return 1", "return 2");

    const sub = await main.child("sub");
    await assert.rejects(sub.fork(), { code: "forbidden" });
    await assert.rejects(sub.undo(change), { code: "forbidden" });
    await assert.rejects(sub.redo(change), { code: "forbidden" });
});

test("disabled tools are withheld from tool listings and rejected when called", async () => {
    const runtime = await AgentRuntime.start({
        files: { "a.cpp": "int answer() { return 42; }\n" },
        disabledTools: ["grep"],
    });
    const agent = await runtime.connect("alice");
    const names = new Set((await agent.listTools()).map(t => t.name));
    assert(!names.has("grep"));
    assert(names.has("read"));
    await assert.rejects(agent.grep("answer"), { code: "not_enabled" });
});

test("REST endpoints enforce owner vs member token roles", async () => {
    const runtime = await AgentRuntime.start({
        tokens: [
            { name: "boss", role: "owner" },
            { name: "guest", role: "member" },
        ],
    });
    const ownerInfo = await runtime.apiAs("boss").me();
    const memberInfo = await runtime.apiAs("guest").me();
    assert.equal(ownerInfo.role, "owner");
    assert.equal(memberInfo.role, "member");

    const metrics = await runtime.apiAs("boss").metrics();
    assert(metrics.tool_calls.accepted >= 1);

    await assert.rejects(runtime.apiAs("guest").metrics(), error => {
        assert(error instanceof HttpError);
        assert.equal(error.status, 403);
        return true;
    });
});
