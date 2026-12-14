import { onTestFinished } from "bun:test";
import { Agent, type ConnectOptions } from "./agent";
import type { McpSession } from "./mcp";
import type { AgentPresence, MetricsReport, RepetitionsView, ToolOutputs } from "./protocol.generated";
import { MetricsDelta, RestClient } from "./rest";
import { ServiceProcess, type Disk, type ServiceOptions } from "./service";
import { StepRecord } from "./steps";
import { Worldline } from "./worldline";

export type RuntimeOptions = ServiceOptions;

export interface TestHooks {
    suspend(project?: string): Promise<boolean>;
    setAgentIdle(seconds: number): Promise<void>;
    repetitions(): Promise<RepetitionsView>;
}

export class AgentRuntime {
    readonly shared: Worldline;
    readonly disk: Disk;
    readonly api: RestClient;
    readonly hooks: TestHooks;
    readonly steps: StepRecord;
    private readonly sessions = new Set<McpSession>();

    private constructor(
        private readonly service: ServiceProcess,
        steps: StepRecord,
        sharedName: string,
    ) {
        this.steps = steps;
        this.disk = service.disk;
        this.api = new RestClient(service.requestFor(), steps, service.projectName);
        this.hooks = {
            suspend: async project => {
                const reply = await service.hook({ method: "suspend", project: project ?? service.projectName });
                return Boolean(reply.suspended);
            },
            setAgentIdle: async seconds => {
                await service.hook({ method: "set_agent_idle", seconds });
            },
            repetitions: async () => {
                const reply = await service.hook({ method: "repetitions" });
                return reply.repetitions!;
            },
        };
        this.shared = new Worldline(this, sharedName);
    }

    static async start(options: RuntimeOptions = {}): Promise<AgentRuntime> {
        const steps = new StepRecord();
        const service = await ServiceProcess.create(options, steps);
        let runtime: AgentRuntime | undefined;

        onTestFinished(async () => {
            const teardownErrors: string[] = [];
            try {
                if (runtime) await runtime.closeSessions();
            } catch (error) {
                teardownErrors.push(`session close failed: ${error instanceof Error ? error.message : String(error)}`);
            }
            try {
                await service.stop();
                teardownErrors.push(...service.gateLogs());
            } finally {
                await service.dispose();
            }
            if (teardownErrors.length > 0) {
                process.stderr.write(`steps:\n${steps.render()}\n`);
                throw new Error(teardownErrors.join("\n\n"));
            }
        });

        const session = await service.openSession();
        let sharedName: string;
        try {
            const { worldlines } = await session.callStructured<ToolOutputs["worldlines"]>("worldlines", {});
            sharedName = worldlines[0];
        } finally {
            await session.close();
        }
        runtime = new AgentRuntime(service, steps, sharedName);
        return runtime;
    }

    wrapWorldline(name: string): Worldline {
        return new Worldline(this, name);
    }

    async createWorldlines(from?: string, count = 1): Promise<Worldline[]> {
        return this.steps.run(`worldlines(${from ?? "root"}, count=${count})`, async () => {
            const session = await this.service.openSession();
            try {
                const args: Record<string, unknown> = { count };
                if (from !== undefined) args.worldline = from;
                const { worldlines } = await session.callStructured<ToolOutputs["worldlines"]>("worldlines", args);
                return worldlines.map(name => new Worldline(this, name));
            } finally {
                await session.close();
            }
        });
    }

    async worldline(): Promise<Worldline> {
        const [created] = await this.createWorldlines(undefined, 1);
        return created;
    }

    worldlines(count: number): Promise<Worldline[]> {
        return this.createWorldlines(undefined, count);
    }

    apiAs(tokenName: string): RestClient {
        return new RestClient(this.service.requestFor(tokenName), this.steps, this.service.projectName);
    }

    async connect(handle: string, options: ConnectOptions = {}): Promise<Agent> {
        const session = await this.service.openSession(this.service.projectName, options.role);
        this.sessions.add(session);
        return new Agent(
            this,
            session,
            handle,
            options.role,
            options.parent,
            options.worldline,
            options.prompt,
        );
    }

    async openRawSession(tokenName?: string): Promise<McpSession> {
        const session = await this.service.openSession(this.service.projectName, tokenName);
        this.sessions.add(session);
        return session;
    }

    async restart(options: { env?: Record<string, string> } = {}): Promise<void> {
        await this.closeSessions();
        await this.service.restart(options);
    }

    agents(): Promise<AgentPresence[]> {
        return this.api.agents();
    }

    async handles(): Promise<Set<string>> {
        return new Set((await this.agents()).map(agent => agent.handle));
    }

    metrics(options?: { storage?: boolean }): Promise<MetricsReport> {
        return this.api.metrics(options);
    }

    async measure<T>(fn: () => Promise<T>): Promise<{ result: T; delta: MetricsDelta }> {
        const before = await this.metrics();
        const result = await fn();
        const after = await this.metrics();
        return { result, delta: new MetricsDelta(before, after) };
    }

    private async closeSessions(): Promise<void> {
        const open = [...this.sessions].filter(s => !s.isClosed);
        this.sessions.clear();
        await Promise.allSettled(open.map(session => session.close()));
    }
}
