import assert from "node:assert/strict";
import type { StepRecord } from "./steps";

export type Fields = Record<string, unknown>;

export interface ToolInfo {
    name: string;
    description: string;
    inputSchema: Fields;
}

export interface ToolResult {
    content: { type?: string; text: string }[];
    isError: boolean;
    structuredContent?: Fields;
}

export class ToolError extends Error {
    constructor(readonly code: string, message: string, readonly structured?: Fields) {
        super(message);
    }
}

export class RpcError extends Error {
    constructor(readonly code: number, message: string) {
        super(message);
    }
}

export interface InflightCall<T = ToolResult> {
    readonly id: number;
    readonly promise: Promise<T>;
    cancel(reason?: string): Promise<void>;
}

export type RequestFn = (path: string, init?: RequestInit) => Promise<Response>;

export class McpSession {
    private sequence = 0;
    private closed = false;
    private readonly headers: Headers;

    private constructor(
        private readonly endpoint: string,
        private readonly request: RequestFn,
        private readonly steps: StepRecord,
        headers: Headers,
        readonly sessionId: string,
    ) {
        this.headers = headers;
    }

    static async open(
        endpoint: string,
        request: RequestFn,
        steps: StepRecord,
        clientName = "fughetta-fixture",
    ): Promise<McpSession> {
        return steps.run(`mcp.open ${endpoint}`, async () => {
            const headers = new Headers({
                "content-type": "application/json",
                accept: "application/json",
            });
            const initResponse = await request(endpoint, {
                method: "POST",
                headers,
                body: JSON.stringify({
                    jsonrpc: "2.0",
                    id: 1,
                    method: "initialize",
                    params: {
                        protocolVersion: "2025-06-18",
                        capabilities: {},
                        clientInfo: { name: clientName, version: "1" },
                    },
                }),
            });
            const reply = await initResponse.json();
            if (reply.error) throw new RpcError(reply.error.code, reply.error.message);
            assert.equal(reply.id, 1);
            const sessionId = initResponse.headers.get("mcp-session-id");
            assert(sessionId, "Missing MCP session ID");
            headers.set("mcp-session-id", sessionId);
            headers.set("mcp-protocol-version", reply.result.protocolVersion);
            await request(endpoint, {
                method: "POST",
                headers,
                body: JSON.stringify({ jsonrpc: "2.0", method: "notifications/initialized" }),
            });
            const session = new McpSession(endpoint, request, steps, headers, sessionId);
            session.sequence = 1;
            return session;
        });
    }

    get isClosed(): boolean {
        return this.closed;
    }

    private async rpc(method: string, params: Fields, id: number) {
        assert(!this.closed, "MCP session is closed");
        const response = await this.request(this.endpoint, {
            method: "POST",
            headers: this.headers,
            body: JSON.stringify({ jsonrpc: "2.0", id, method, params }),
        });
        const reply = await response.json();
        if (reply.error) throw new RpcError(reply.error.code, reply.error.message);
        assert.equal(reply.id, id);
        return reply.result;
    }

    async notify(method: string, params: Fields = {}): Promise<void> {
        assert(!this.closed, "MCP session is closed");
        await this.request(this.endpoint, {
            method: "POST",
            headers: this.headers,
            body: JSON.stringify({ jsonrpc: "2.0", method, params }),
        });
    }

    async listTools(): Promise<ToolInfo[]> {
        const id = ++this.sequence;
        const result = await this.rpc("tools/list", {}, id);
        return result.tools as ToolInfo[];
    }

    startCall(name: string, args: Fields = {}): InflightCall<ToolResult> {
        const id = ++this.sequence;
        const promise = this.rpc("tools/call", { name, arguments: { ...args, structured: true } }, id) as Promise<ToolResult>;
        return {
            id,
            promise,
            cancel: (reason?: string) => this.notify("notifications/cancelled", { requestId: id, reason }),
        };
    }

    async call(name: string, args: Fields = {}): Promise<ToolResult> {
        return this.startCall(name, args).promise;
    }

    async callStructured<T>(name: string, args: Fields = {}): Promise<T> {
        const result = await this.call(name, args);
        const data = result.structuredContent;
        if (result.isError) {
            const text = result.content[0]?.text ?? "tool error";
            const code = data?.code ?? text.match(/^error ([a-z_]+):/)?.[1] ?? "failed";
            throw new ToolError(String(code), text, data);
        }
        assert(data, `Missing structured output from ${name}`);
        return data as T;
    }

    async close(): Promise<void> {
        if (this.closed) return;
        this.closed = true;
        await this.steps.run(`mcp.close ${this.sessionId.slice(0, 8)}`, async () => {
            await this.request(this.endpoint, { method: "DELETE", headers: this.headers });
        });
    }
}
