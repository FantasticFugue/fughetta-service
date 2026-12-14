import assert from "node:assert/strict";
import { spawn, type ChildProcess } from "node:child_process";
import { createHash, randomBytes } from "node:crypto";
import { existsSync } from "node:fs";
import { mkdir, mkdtemp, readFile, rm, writeFile } from "node:fs/promises";
import { dirname, join, resolve, sep } from "node:path";
import { createInterface } from "node:readline";
import { applyAnchorChange, type AnchorChange } from "./anchors";
import { McpSession, type RequestFn } from "./mcp";
import type { LimitsConfig, TestHookReply, TestHookRequest } from "./protocol.generated";
import type { StepRecord } from "./steps";

export interface TokenSpec {
    name: string;
    role: "owner" | "member";
}

export interface ServiceOptions {
    files?: Record<string, string>;
    project?: string;
    limits?: LimitsConfig;
    disabledTools?: string[];
    writeThrough?: boolean;
    tokens?: TokenSpec[];
    expectErrors?: RegExp[];
    env?: Record<string, string>;
}

export class Disk {
    constructor(readonly root: string, private readonly steps: StepRecord) {}

    private resolve(relativePath: string): string {
        const target = resolve(this.root, relativePath);
        assert(target === this.root || target.startsWith(this.root + sep), `File outside project: ${relativePath}`);
        return target;
    }

    exists(relativePath: string): boolean {
        return existsSync(this.resolve(relativePath));
    }

    async read(relativePath: string): Promise<string> {
        return this.steps.run(`disk.read ${relativePath}`, () => readFile(this.resolve(relativePath), "utf8"));
    }

    async write(relativePath: string, content: string): Promise<void> {
        await this.steps.run(`disk.write ${relativePath}`, async () => {
            const target = this.resolve(relativePath);
            await mkdir(dirname(target), { recursive: true });
            await writeFile(target, content);
        });
    }

    async edit(relativePath: string, change: AnchorChange): Promise<void> {
        await this.steps.run(`disk.edit ${relativePath}`, async () => {
            const target = this.resolve(relativePath);
            const current = await readFile(target, "utf8");
            const next = applyAnchorChange(current, change, relativePath);
            await writeFile(target, next);
        });
    }

    async remove(relativePath: string): Promise<void> {
        await this.steps.run(`disk.remove ${relativePath}`, () => rm(this.resolve(relativePath), { recursive: true, force: true }));
    }
}

export class HttpError extends Error {
    constructor(readonly status: number, readonly path: string, readonly body: string) {
        super(`${path} returned ${status}: ${body}`);
    }
}

export class ServiceProcess {
    readonly binary: string;
    readonly root: string;
    readonly projectDir: string;
    readonly storageDir: string;
    readonly projectName: string;
    readonly disk: Disk;
    private readonly tokenValues = new Map<string, string>();
    private readonly defaultTokenName: string;
    private readonly stderrLines: string[] = [];
    private readonly expectErrors: RegExp[];
    private baseEnv?: Record<string, string>;
    private child?: ChildProcess;
    private exited?: Promise<{ code: number | null; signal: NodeJS.Signals | null }>;
    private originValue = "";
    private stopping = false;
    private unexpectedExit?: string;
    private hookQueue: ((line: string) => void)[] = [];
    private hookTail: Promise<unknown> = Promise.resolve();

    private constructor(
        binary: string,
        root: string,
        projectName: string,
        defaultTokenName: string,
        tokenValues: Map<string, string>,
        expectErrors: RegExp[],
        private readonly steps: StepRecord,
        env?: Record<string, string>,
    ) {
        this.binary = binary;
        this.root = root;
        this.projectName = projectName;
        this.projectDir = join(root, "project");
        this.storageDir = join(root, "state");
        this.defaultTokenName = defaultTokenName;
        this.tokenValues = tokenValues;
        this.expectErrors = expectErrors;
        this.baseEnv = env;
        this.disk = new Disk(this.projectDir, steps);
    }

    static async create(options: ServiceOptions, steps: StepRecord): Promise<ServiceProcess> {
        const binary = resolve(
            process.env.FUGHETTA_SERVICE ?? join(import.meta.dirname, "../../build/debug/fughetta-service"),
        );
        const root = await mkdtemp(join(dirname(binary), "behavior-"));
        const projectName = options.project ?? "demo";
        const projectDir = join(root, "project");
        await mkdir(projectDir, { recursive: true });

        for (const [name, content] of Object.entries(options.files ?? {})) {
            const target = resolve(projectDir, name);
            assert(target.startsWith(projectDir + sep), `File outside project: ${name}`);
            await mkdir(dirname(target), { recursive: true });
            await writeFile(target, content);
        }

        const specs: TokenSpec[] = options.tokens?.length
            ? options.tokens
            : [{ name: "owner", role: "owner" }];
        const tokenValues = new Map<string, string>();
        const configTokens = specs.map(spec => {
            const secret = randomBytes(32).toString("hex");
            tokenValues.set(spec.name, secret);
            return {
                name: spec.name,
                hash: createHash("sha256").update(secret).digest("hex"),
                role: spec.role,
            };
        });

        const config: Record<string, unknown> = {
            server: {
                http_port: 0,
                storage: "state",
                write_through: options.writeThrough ?? false,
                auth: { tokens: configTokens },
            },
            projects: {
                [projectName]: {
                    root: projectDir,
                    ...(options.disabledTools ? { disabled_tools: options.disabledTools } : {}),
                },
            },
            ...(options.limits ? { limits: options.limits } : {}),
        };
        await writeFile(join(root, "config.json"), JSON.stringify(config, null, 2));

        const service = new ServiceProcess(
            binary,
            root,
            projectName,
            specs[0].name,
            tokenValues,
            options.expectErrors ?? [],
            steps,
            options.env,
        );
        await service.launch();
        return service;
    }

    get origin(): string {
        return this.originValue;
    }

    get logs(): readonly string[] {
        return this.stderrLines;
    }

    async launch(): Promise<void> {
        await this.steps.run("service.start", async () => {
            this.stopping = false;
            this.unexpectedExit = undefined;
            const child = spawn(this.binary, [], {
                cwd: this.root,
                env: this.baseEnv ? { ...process.env, ...this.baseEnv } : process.env,
                stdio: ["pipe", "pipe", "pipe"],
            });
            this.child = child;
            this.hookQueue = [];
            createInterface({ input: child.stdout! }).on("line", line => {
                const next = this.hookQueue.shift();
                if (next) next(line);
            });
            this.exited = new Promise(resolveExit => {
                child.once("close", (code, signal) => {
                    if (!this.stopping) {
                        this.unexpectedExit = `fughetta-service exited unexpectedly (${signal ?? code})`;
                    }
                    resolveExit({ code, signal });
                });
            });

            this.originValue = await new Promise<string>((ready, reject) => {
                const timer = setTimeout(() => reject(new Error("Service startup timed out")), 15000);
                let settled = false;
                const done = (fn: () => void) => {
                    if (settled) return;
                    settled = true;
                    clearTimeout(timer);
                    fn();
                };
                child.once("error", error => done(() => reject(error)));
                child.once("close", (code, signal) =>
                    done(() => reject(new Error(`Service exited during startup (${signal ?? code}):\n${this.stderrLines.join("\n")}`))),
                );
                createInterface({ input: child.stderr! }).on("line", line => {
                    this.stderrLines.push(line);
                    const match = line.match(/fughetta-service listening on (http:\/\/127\.0\.0\.1:\d+)/);
                    if (match) done(() => ready(match[1]));
                });
            });
        });
    }

    async hook(request: TestHookRequest): Promise<TestHookReply> {
        const run = async (): Promise<TestHookReply> => {
            return this.steps.run(`hook.${request.method}`, async () => {
                assert(this.child?.stdin, "Service stdio hook is not connected");
                const line = await new Promise<string>((resolveLine, rejectLine) => {
                    const timer = setTimeout(() => rejectLine(new Error(`Hook '${request.method}' timed out`)), 15000);
                    this.hookQueue.push(raw => {
                        clearTimeout(timer);
                        resolveLine(raw);
                    });
                    this.child!.stdin!.write(JSON.stringify(request) + "\n", err => {
                        if (err) {
                            clearTimeout(timer);
                            rejectLine(err);
                        }
                    });
                });
                const reply = JSON.parse(line) as TestHookReply;
                if (!reply.ok) throw new Error(`Hook '${request.method}' failed: ${reply.error ?? "unknown error"}`);
                return reply;
            });
        };
        const result = this.hookTail.then(run, run);
        this.hookTail = result.catch(() => {});
        return result;
    }

    async stop(): Promise<void> {
        if (!this.child || !this.exited) return;
        await this.steps.run("service.stop", async () => {
            this.stopping = true;
            this.child!.stdin?.end();
            this.child!.kill("SIGTERM");
            const timer = setTimeout(() => this.child?.kill("SIGKILL"), 3000);
            await this.exited;
            clearTimeout(timer);
            this.child = undefined;
            this.exited = undefined;
        });
    }

    async restart(options: { env?: Record<string, string> } = {}): Promise<void> {
        await this.steps.run("service.restart", async () => {
            await this.stop();
            if (options.env) this.baseEnv = { ...this.baseEnv, ...options.env };
            await this.launch();
        });
    }

    requestFor(tokenName = this.defaultTokenName): RequestFn {
        const token = this.tokenValues.get(tokenName);
        assert(token, `Unknown token '${tokenName}'`);
        return async (path: string, init: RequestInit = {}) => {
            const headers = new Headers(init.headers);
            headers.set("authorization", `Bearer ${token}`);
            const url = new URL(path, this.originValue);
            assert.equal(url.origin, this.originValue);
            const response = await fetch(url, {
                signal: AbortSignal.timeout(30000),
                ...init,
                headers,
            });
            if (!response.ok) {
                throw new HttpError(response.status, path, await response.text());
            }
            return response;
        };
    }

    openSession(project = this.projectName, tokenName = this.defaultTokenName): Promise<McpSession> {
        return McpSession.open(`/mcp/p/${project}`, this.requestFor(tokenName), this.steps);
    }

    gateLogs(): string[] {
        const failures: string[] = [];
        if (this.unexpectedExit) failures.push(this.unexpectedExit);
        const errorLines = this.stderrLines.filter(line => /\[(error|critical)\]/i.test(line));
        const unmatched = errorLines.filter(line => !this.expectErrors.some(pattern => pattern.test(line)));
        if (unmatched.length > 0) {
            failures.push(`Unexpected service error logs:\n${unmatched.join("\n")}`);
        }
        const unused = this.expectErrors.filter(pattern => !this.stderrLines.some(line => pattern.test(line)));
        if (unused.length > 0) {
            failures.push(`Expected service error logs never occurred: ${unused.map(p => String(p)).join(", ")}`);
        }
        return failures;
    }

    async dispose(): Promise<void> {
        await this.stop();
        await rm(this.root, { recursive: true, force: true, maxRetries: 5, retryDelay: 50 });
    }
}
