import assert from "node:assert/strict";
import { toEditPair, type AnchorChange } from "./anchors";
import type { Fields, InflightCall, McpSession, ToolInfo, ToolResult } from "./mcp";
import type { AgentPresence, BuildTask, ToolOutputs } from "./protocol.generated";
import type { AgentRuntime } from "./runtime";
import type { Worldline } from "./worldline";

export type { BuildTask } from "./protocol.generated";

export interface ConnectOptions {
    worldline?: Worldline;
    parent?: Agent;
    role?: string;
    prompt?: string;
}

export interface FileRevision {
    worldline: Worldline;
    path: string;
    revision: number;
}

export type ReadResult = Omit<ToolOutputs["read"], "revision"> & FileRevision;
export type GrepResult = Omit<ToolOutputs["grep"], "revision"> & { revision: number };
export type QueryResult = Omit<ToolOutputs["query"], "revision"> & { revision: number };
export type ChangeResult = Omit<ToolOutputs["edit"], "revision"> & FileRevision;
export type ActivationResult = Omit<ToolOutputs["undo"], "revision"> & { worldline: Worldline; revision: number };
export type DiagnosticReport = ToolOutputs["diagnostics"];
export type UndoTarget = ChangeResult | number | [number, number];

function formatSelect(target: UndoTarget, currentLine: Worldline): string {
    if (typeof target === "number") return `@${target}`;
    if (Array.isArray(target)) return `@${target[0]}..@${target[1]}`;
    assert.equal(target.worldline, currentLine, "Change belongs to another worldline");
    return `@${target.revision}`;
}

export class Agent {
    private line: Worldline;
    prompt?: string;

    constructor(
        readonly runtime: AgentRuntime,
        private readonly session: McpSession,
        readonly handle: string,
        private readonly role: string | undefined,
        readonly parent?: Agent,
        worldline?: Worldline,
        prompt?: string,
    ) {
        this.line = worldline ?? parent?.worldline ?? runtime.shared;
        this.prompt = prompt;
        assert(this.line.runtime === runtime, "Worldline belongs to another runtime");
    }

    get worldline(): Worldline {
        return this.line;
    }

    get closed(): boolean {
        return this.session.isClosed;
    }

    bind(worldline: Worldline): this {
        assert(worldline.runtime === this.runtime, "Worldline belongs to another runtime");
        this.line = worldline;
        this.runtime.steps.note(`${this.handle}.bind(${worldline.name})`);
        return this;
    }

    child(handle: string, options: Omit<ConnectOptions, "parent"> = {}): Promise<Agent> {
        return this.runtime.connect(handle, {
            role: this.role,
            worldline: this.line,
            ...options,
            parent: this,
        });
    }

    anotherSession(): Promise<Agent> {
        return this.runtime.connect(this.handle, {
            worldline: this.line,
            parent: this.parent,
            role: this.role,
            prompt: this.prompt,
        });
    }

    close(): Promise<void> {
        return this.session.close();
    }

    async presence(): Promise<AgentPresence | undefined> {
        return (await this.runtime.agents()).find(agent => agent.handle === this.handle);
    }

    listTools(): Promise<ToolInfo[]> {
        return this.runtime.steps.run(`${this.handle}.listTools`, () => this.session.listTools());
    }

    private bindArgs(args: Fields): Fields {
        const merged: Fields = {
            ...args,
            handle: this.handle,
            worldline: this.line.name,
        };
        if (this.parent) merged.parent = this.parent.handle;
        const prompt = this.prompt ?? args.prompt;
        if (prompt !== undefined) merged.prompt = prompt;
        return merged;
    }

    startCall(name: string, args: Fields = {}): InflightCall<ToolResult> {
        return this.session.startCall(name, this.bindArgs(args));
    }

    call<T = Fields>(name: string, args: Fields = {}): Promise<T> {
        const label = `${this.handle}.${name}${typeof args.path === "string" ? `(${args.path})` : ""}`;
        return this.runtime.steps.run(label, () => this.session.callStructured<T>(name, this.bindArgs(args)));
    }

    fork(): Promise<Worldline>;
    fork(count: number): Promise<Worldline[]>;
    async fork(count?: number): Promise<Worldline | Worldline[]> {
        const { worldlines } = await this.call<ToolOutputs["worldlines"]>(
            "worldlines",
            count === undefined ? {} : { count },
        );
        const created = worldlines.map(name => this.runtime.wrapWorldline(name));
        return count === undefined ? created[0] : created;
    }

    async read(path: string, options: { revision?: number } = {}): Promise<ReadResult> {
        const worldline = this.line;
        const data = await this.call<ToolOutputs["read"]>("read", { path, revision: options.revision });
        return { ...data, revision: Number(data.revision), worldline };
    }

    async grep(pattern: string, options: { path?: string; revision?: number } = {}): Promise<GrepResult> {
        const data = await this.call<ToolOutputs["grep"]>("grep", {
            pattern,
            path: options.path,
            revision: options.revision,
        });
        return { ...data, revision: Number(data.revision) };
    }

    async query(path?: string): Promise<QueryResult> {
        const data = await this.call<ToolOutputs["query"]>("query", path === undefined ? {} : { path });
        return { ...data, revision: Number(data.revision) };
    }

    diagnostics(
        path: string,
        options: { object?: boolean; link?: string[]; revision?: number } = {},
    ): Promise<DiagnosticReport> {
        return this.call<ToolOutputs["diagnostics"]>("diagnostics", {
            path,
            object: options.object,
            link: options.link,
            revision: options.revision,
        });
    }

    build(
        target: string,
        mode: "check" | "object" | "executable",
        tasks: BuildTask[],
    ): Promise<DiagnosticReport> {
        return this.call<ToolOutputs["build"]>("build", { target, mode, tasks });
    }

    async write(
        path: string,
        content: string,
        options: { baseRevision?: number; operationId?: string } = {},
    ): Promise<ChangeResult> {
        const worldline = this.line;
        const data = await this.call<ToolOutputs["write"]>("write", {
            path,
            content,
            base_revision: options.baseRevision,
            operation_id: options.operationId,
        });
        return { ...data, revision: Number(data.revision), worldline };
    }

    async edit(
        base: FileRevision,
        oldString: string,
        newString: string,
        options: { replaceAll?: boolean; operationId?: string } = {},
    ): Promise<ChangeResult> {
        assert.equal(base.worldline, this.line, "Edit base belongs to another worldline");
        const worldline = this.line;
        const data = await this.call<ToolOutputs["edit"]>("edit", {
            path: base.path,
            base_revision: base.revision,
            old_string: oldString,
            new_string: newString,
            replace_all: options.replaceAll,
            operation_id: options.operationId,
        });
        return { ...data, revision: Number(data.revision), worldline };
    }

    patch(
        base: FileRevision,
        change: AnchorChange,
        options: { operationId?: string } = {},
    ): Promise<ChangeResult> {
        const { oldString, newString } = toEditPair(change);
        return this.edit(base, oldString, newString, options);
    }

    async move(from: string, to: string, options: { operationId?: string } = {}): Promise<ChangeResult> {
        const worldline = this.line;
        const data = await this.call<ToolOutputs["move"]>("move", {
            path: from,
            to,
            operation_id: options.operationId,
        });
        return { ...data, revision: Number(data.revision), worldline };
    }

    async remove(path: string, options: { operationId?: string } = {}): Promise<ChangeResult> {
        const worldline = this.line;
        const data = await this.call<ToolOutputs["remove"]>("remove", {
            path,
            operation_id: options.operationId,
        });
        return { ...data, revision: Number(data.revision), worldline };
    }

    undo(target: UndoTarget, options: { operationId?: string } = {}): Promise<ActivationResult> {
        return this.toggle("undo", target, options.operationId);
    }

    redo(target: UndoTarget, options: { operationId?: string } = {}): Promise<ActivationResult> {
        return this.toggle("redo", target, options.operationId);
    }

    private async toggle(
        action: "undo" | "redo",
        target: UndoTarget,
        operationId?: string,
    ): Promise<ActivationResult> {
        const worldline = this.line;
        const select = formatSelect(target, worldline);
        const data = await this.call<ToolOutputs["undo"]>(action, { select, operation_id: operationId });
        return { ...data, revision: Number(data.revision), worldline };
    }
}
