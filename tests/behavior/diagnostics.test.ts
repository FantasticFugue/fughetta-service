import assert from "node:assert/strict";
import { test } from "bun:test";
import { AgentRuntime, type Agent } from "../fixture";

interface LanguageCase {
    label: string;
    path: string;
    dependency: string;
    source: string;
    valid: string;
    invalid: string;
    verify?: (primary: Agent, runtime: AgentRuntime) => Promise<void>;
}

const LANGUAGES: LanguageCase[] = [
    {
        label: "lean",
        path: "Proof.lean",
        dependency: "Proof.lean",
        source: "",
        valid: "theorem «值» : (123 : Nat) = 120 + 3 := rfl\n",
        invalid: "True",
        verify: async primary => {
            const theorem = await primary.read("Proof.lean#值");
            assert.match(theorem.text ?? "", /theorem «值»/);
        },
    },
    {
        label: "rustc",
        path: "src/lib.rs",
        dependency: "src/math.rs",
        source: "mod math; pub fn answer() -> i32 { math::value() }\npub fn identity<T>(value: T) -> T { value }\n",
        valid: "pub fn value() -> i32 { 123 }\n",
        invalid: '"bad"',
        verify: async primary => {
            const instance = await primary.diagnostics("src/lib.rs#identity::<i32>", { object: true });
            assert(instance.symbols.some(s => s.role === "instantiation" && s.name.includes("identity")));
            assert(instance.object);
        },
    },
    {
        label: "csharp",
        path: "src/Use.cs",
        dependency: "src/Value.cs",
        source: "class Use { int Answer() => Value.Number(); }\n",
        valid: "class Value { public static int Number() { int 名 = 0; return 123; } }\n",
        invalid: '"bad"',
        verify: async primary => {
            const selected = await primary.diagnostics("src/Use.cs#Number");
            assert(selected.symbols.some(s => s.role === "definition" && s.name === "Number"));
            assert(selected.symbols.some(s => s.role === "reference" && s.name === "Number"));
        },
    },
    {
        label: "fsharp",
        path: "src/Use.fs",
        dependency: "src/Numbers.fs",
        source: "module Use\nlet answer = Numbers.value ()\n",
        valid: "module Numbers\nlet value () : int = 123\n",
        invalid: '"bad"',
        verify: async primary => {
            const selected = await primary.diagnostics("src/Use.fs#value");
            assert(selected.symbols.some(s => s.role === "definition" && s.name === "value"));
            assert(selected.symbols.some(s => s.role === "reference" && s.name === "value"));
        },
    },
    {
        label: "scala",
        path: "src/Use.scala",
        dependency: "src/Value.scala",
        source: "object Use { def answer: Int = Value.number }\n",
        valid: "object Value { def number: Int = 123 }\n",
        invalid: '"bad"',
        verify: async primary => {
            const selected = await primary.diagnostics("src/Use.scala#number");
            assert(selected.symbols.some(s => s.role === "definition" && s.name === "number"));
            assert(selected.symbols.some(s => s.role === "reference" && s.name === "number"));
        },
    },
    {
        label: "kotlin",
        path: "src/Use.kt",
        dependency: "src/Value.kt",
        source: "fun answer(): Int = value()\nfun label() = spare()\n",
        valid: 'fun value(): Int { val 名 = 0; return 123 }\nfun spare(): String = "x"\n',
        invalid: '"bad"',
        verify: async (primary, runtime) => {
            const consumer = await runtime.connect("consumer");
            const selected = await consumer.diagnostics("src/Use.kt#value");
            assert(selected.symbols.some(s => s.role === "definition" && s.name === "value"));
            assert(selected.symbols.some(s => s.role === "reference" && s.name === "value"));

            const base = { worldline: primary.worldline, path: "src/Value.kt", revision: selected.revision };
            const unrelated = await primary.edit(base, ": String", ": Any");
            assert(!unrelated.contract_conflicts.some(c => c.observer === "consumer"));

            const changed = await primary.edit(unrelated, ": Int", ": Long");
            assert(changed.contract_conflicts.some(c => c.observer === "consumer" && c.current.includes("fun value(): Long")));
        },
    },
];

test("agent diagnostics follow dependency edits and blame across available languages", async () => {
    const runtime = await AgentRuntime.start();
    const primary = await runtime.connect("a1");

    for (const lang of LANGUAGES) {
        try {
            if (lang.path !== lang.dependency) {
                await primary.write(lang.path, lang.source);
            }
            const library = await primary.write(lang.dependency, lang.valid);
            const clean = await primary.diagnostics(lang.path);
            if (clean.scope === "incomplete_writes") continue;

            assert.equal(clean.diagnostics.filter(d => d.severity === "error").length, 0);
            const broken = await primary.edit(library, "123", lang.invalid);
            const failure = await primary.diagnostics(lang.path);
            const blamed = failure.diagnostics.find(
                d =>
                    d.severity === "error" &&
                    d.code === lang.label &&
                    d.path === lang.dependency &&
                    d.writes.some(w => w.revision === broken.revision && w.author === "a1"),
            );
            assert(blamed, `Expected blamed ${lang.label} diagnostic on ${lang.dependency}`);

            await primary.undo(broken);
            const repaired = await primary.diagnostics(lang.path);
            assert.equal(repaired.diagnostics.filter(d => d.severity === "error").length, 0);

            if (lang.verify) await lang.verify(primary, runtime);
        } catch (error) {
            throw new Error(`[${lang.label}] ${error instanceof Error ? error.message : String(error)}`, { cause: error });
        }
    }
});
