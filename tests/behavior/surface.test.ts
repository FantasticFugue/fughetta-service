import assert from "node:assert/strict";
import { createHash } from "node:crypto";
import { test } from "bun:test";
import { AgentRuntime, HttpError } from "../fixture";

test("MCP tool surface covers read, grep, diagnostics, build, move, remove, and metrics", async () => {
    const runtime = await AgentRuntime.start({
        files: {
            "hello.cpp": "int answer() {\n    return 41;\n}\n",
            "main.cpp": '#include <cstdio>\nint answer(); int main(){std::printf("answer=%d\\n", answer());}\n',
            "templates.cpp": "namespace api { template<class T> T identity(T v) { return v; } }\n",
        },
        limits: { list_max_entries: 1 },
    });
    const primary = await runtime.connect("a1");

    const declared = new Set((await primary.listTools()).map(t => t.name));
    assert(!declared.has("run") && !declared.has("wait_for") && !declared.has("cancel"));

    const r = await primary.read("hello.cpp");
    assert.match(r.text ?? "", /return 41;/);

    const facts = await primary.diagnostics("hello.cpp#answer", { object: true });
    assert(facts.symbols.some(s => s.role === "definition" && s.name === "answer"));
    assert(facts.object);

    const image = await primary.diagnostics("main.cpp", { link: ["hello.cpp"] });
    assert(image.executable, JSON.stringify(image));

    const target = await primary.build("app", "executable", [
        { id: "app", path: "main.cpp", depends_on: ["lib"] },
        { id: "lib", path: "hello.cpp" },
        { id: "unused", path: "not-selected.cpp" },
    ]);
    assert(target.executable);

    const before = await runtime.metrics();
    assert(before.compiler_runs.accepted > 0);
    assert.equal(before.evaluations["semantic.lookup"].completed, 1);
    assert(before.evaluations["llvm.object"].product_count > 0);
    assert(before.evaluations["llvm.object"].product_bytes > 0);
    assert.equal(before.storage, undefined);

    const withStorage = await runtime.metrics({ storage: true });
    assert(withStorage.storage !== undefined);

    const instance = await primary.diagnostics("templates.cpp#::api::identity<int>");
    assert(instance.symbols.some(s => s.role === "instantiation" && s.name.includes("identity")));

    const sym = await primary.read("hello.cpp#answer");
    assert.match(sym.text ?? "", /int answer\(\)/);

    const g = await primary.grep("return [0-9]+");
    assert(g.lines?.some(line => line.startsWith("hello.cpp:2:")));

    await primary.edit(r, "41", "42");
    const r2 = await primary.read("hello.cpp:2-2");
    assert.match(r2.text ?? "", /return 42;/);
    const editedMatch = await primary.grep("return 42;", { path: "hello.cpp" });
    assert(editedMatch.lines?.some(line => line.startsWith("hello.cpp:2:")));
    assert.match(await runtime.disk.read("hello.cpp"), /return 41;/);

    await assert.rejects(primary.remove("."), { code: "invalid_argument" });
    await primary.move("hello.cpp", "src/hello.cpp");
    await primary.write("src/second.cpp", "int left() { return 1; } int right() { return 2; }\n");

    const leftDir = await primary.read("src");
    const rightDir = await primary.read("src/");
    assert.deepEqual(leftDir.entries, rightDir.entries);
    assert.equal(leftDir.more, 1);

    await primary.remove("src/hello.cpp");
    await assert.rejects(primary.read("hello.cpp"), { code: "not_found" });
    await assert.rejects(primary.read("src/hello.cpp"), { code: "not_found" });
    assert(runtime.disk.exists("hello.cpp"));
});

test("MCP rejects missing handle, unknown worldline, and invalid worldline count", async () => {
    const runtime = await AgentRuntime.start({
        files: { "hello.cpp": "int answer() { return 41; }\n" },
    });
    const raw = await runtime.openRawSession();
    await assert.rejects(
        raw.callStructured("read", { worldline: runtime.shared.name, path: "hello.cpp" }),
        { code: "invalid_argument" },
    );
    await assert.rejects(
        raw.callStructured("read", { handle: "", worldline: runtime.shared.name, path: "hello.cpp" }),
        { code: "invalid_argument" },
    );
    await assert.rejects(
        raw.callStructured("read", { handle: "a1", worldline: "never-made", path: "hello.cpp" }),
        { code: "invalid_argument" },
    );

    const agent = await runtime.connect("a1");
    await assert.rejects(agent.fork(17), { code: "invalid_argument" });
});

test("REST router enforces objects CAS, config policy, revision conflicts, and HTTP status codes", async () => {
    const runtime = await AgentRuntime.start();
    const projects = await runtime.api.projects();
    assert(projects.includes("demo"));

    const payload = "shared across machines";
    const digest = createHash("sha256").update(payload).digest("hex");
    await assert.rejects(runtime.api.getObject(digest), err => err instanceof HttpError && err.status === 404);
    await assert.rejects(runtime.api.putObject(digest, "something else"), err => err instanceof HttpError && err.status === 400);
    await runtime.api.putObject(digest, payload);
    const fetched = new TextDecoder().decode(await runtime.api.getObject(digest));
    assert.equal(fetched, payload);
    await assert.rejects(runtime.api.getObject("short"), err => err instanceof HttpError && err.status === 400);

    const server = await runtime.api.getServer();
    const badServer = structuredClone(server);
    (badServer.auth as Record<string, unknown>).gateway = "https://injected.example.com";
    await assert.rejects(runtime.api.putServer(badServer), err => err instanceof HttpError && err.status === 400);
    await assert.rejects(runtime.api.putServer(server, 9999), err => err instanceof HttpError && err.status === 409);

    await assert.rejects(runtime.api.agents("absent"), err => err instanceof HttpError && err.status === 404);
    await assert.rejects(runtime.api.raw("/api/v1/projects", { method: "POST" }), err => err instanceof HttpError && err.status === 405);
    await assert.rejects(runtime.api.raw("/api/v1/nope"), err => err instanceof HttpError && err.status === 404);
});
