import type { RequestFn } from "./mcp";
import type {
    ActionMetrics,
    AgentPresence,
    AgentsResponse,
    ConfigDocument,
    LimitsConfig,
    MeView,
    MetricsReport,
    ProjectSettings,
    ServerConfig,
} from "./protocol.generated";
import type { StepRecord } from "./steps";

export type {
    ActionMetrics,
    AgentPresence,
    AgentsResponse,
    ConfigDocument,
    LimitsConfig,
    MeView,
    MetricsReport,
    ProjectSettings,
    ServerConfig,
} from "./protocol.generated";

const ZERO_ACTION: ActionMetrics = {
    demands: 0,
    roots: 0,
    cache_hits: 0,
    validation_reuses: 0,
    candidate_attempts: 0,
    validated_reads: 0,
    shared_reads: 0,
    joined: 0,
    cross_world_reuse: 0,
    executions: 0,
    completed: 0,
    cancelled: 0,
    aborted: 0,
    active: 0,
    diagnostics: 0,
    read_edges: 0,
    immutable_reads: 0,
    result_bytes: 0,
    elapsed_ns: 0,
    run_ns: 0,
    result_store_ns: 0,
    record_store_ns: 0,
    validation_ns: 0,
    peak_active: 0,
    product_count: 0,
    product_bytes: 0,
    reused_declarations: 0,
    demand_ns: 0,
    max_demand_ns: 0,
    invalidated: { inputs: 0, dependencies: 0, missing_results: 0 },
    values: { entries: 0, bytes: 0, hits: 0, misses: 0, evictions: 0 },
    native: { calls: 0, total_ns: 0, busy_ns: 0, longest_ns: 0 },
};

export class MetricsDelta {
    constructor(readonly before: MetricsReport, readonly after: MetricsReport) {}

    get toolCalls(): number {
        return this.after.tool_calls.accepted - this.before.tool_calls.accepted;
    }

    get compilerRuns(): number {
        return this.after.compiler_runs.accepted - this.before.compiler_runs.accepted;
    }

    evaluation(name: string): ActionMetrics {
        const prev = this.before.evaluations[name] ?? ZERO_ACTION;
        const next = this.after.evaluations[name] ?? ZERO_ACTION;
        return {
            demands: next.demands - prev.demands,
            roots: next.roots - prev.roots,
            cache_hits: next.cache_hits - prev.cache_hits,
            validation_reuses: next.validation_reuses - prev.validation_reuses,
            candidate_attempts: next.candidate_attempts - prev.candidate_attempts,
            validated_reads: next.validated_reads - prev.validated_reads,
            shared_reads: next.shared_reads - prev.shared_reads,
            joined: next.joined - prev.joined,
            cross_world_reuse: next.cross_world_reuse - prev.cross_world_reuse,
            executions: next.executions - prev.executions,
            completed: next.completed - prev.completed,
            cancelled: next.cancelled - prev.cancelled,
            aborted: next.aborted - prev.aborted,
            active: next.active,
            diagnostics: next.diagnostics - prev.diagnostics,
            read_edges: next.read_edges - prev.read_edges,
            immutable_reads: next.immutable_reads - prev.immutable_reads,
            result_bytes: next.result_bytes - prev.result_bytes,
            elapsed_ns: next.elapsed_ns - prev.elapsed_ns,
            run_ns: next.run_ns - prev.run_ns,
            result_store_ns: next.result_store_ns - prev.result_store_ns,
            record_store_ns: next.record_store_ns - prev.record_store_ns,
            validation_ns: next.validation_ns - prev.validation_ns,
            peak_active: next.peak_active,
            product_count: next.product_count - prev.product_count,
            product_bytes: next.product_bytes - prev.product_bytes,
            reused_declarations: next.reused_declarations - prev.reused_declarations,
            demand_ns: next.demand_ns - prev.demand_ns,
            max_demand_ns: next.max_demand_ns,
            invalidated: {
                inputs: next.invalidated.inputs - prev.invalidated.inputs,
                dependencies: next.invalidated.dependencies - prev.invalidated.dependencies,
                missing_results: next.invalidated.missing_results - prev.invalidated.missing_results,
            },
            values: {
                entries: next.values.entries,
                bytes: next.values.bytes,
                hits: next.values.hits - prev.values.hits,
                misses: next.values.misses - prev.values.misses,
                evictions: next.values.evictions - prev.values.evictions,
            },
            native: {
                calls: next.native.calls - prev.native.calls,
                total_ns: next.native.total_ns - prev.native.total_ns,
                busy_ns: next.native.busy_ns - prev.native.busy_ns,
                longest_ns: next.native.longest_ns,
            },
        };
    }
}

export class RestClient {
    constructor(
        private readonly request: RequestFn,
        private readonly steps: StepRecord,
        private readonly defaultProject: string,
    ) {}

    private async json<T>(label: string, path: string, init?: RequestInit): Promise<T> {
        return this.steps.run(label, async () => {
            const response = await this.request(path, init);
            return (await response.json()) as T;
        });
    }

    async healthz(): Promise<{ status: string; lifecycle: string }> {
        return this.json("rest.healthz", "/healthz");
    }

    async me(): Promise<MeView> {
        return this.json("rest.me", "/api/v1/me");
    }

    async config(): Promise<ConfigDocument> {
        return this.json("rest.config", "/api/v1/config");
    }

    async agents(project = this.defaultProject): Promise<AgentPresence[]> {
        const data = await this.json<AgentsResponse>(
            `rest.agents ${project}`,
            `/api/v1/projects/${project}/agents`,
        );
        return data.agents;
    }

    async metrics(options: { storage?: boolean } = {}): Promise<MetricsReport> {
        const query = options.storage ? "?storage=1" : "";
        return this.json("rest.metrics", `/api/v1/metrics${query}`);
    }

    async projects(): Promise<string[]> {
        return this.json("rest.projects", "/api/v1/projects");
    }

    async getProject(project = this.defaultProject): Promise<ProjectSettings> {
        return this.json(`rest.getProject ${project}`, `/api/v1/projects/${project}`);
    }

    async putProject(settings: ProjectSettings, project = this.defaultProject): Promise<ProjectSettings> {
        return this.json(`rest.putProject ${project}`, `/api/v1/projects/${project}`, {
            method: "PUT",
            headers: { "content-type": "application/json" },
            body: JSON.stringify(settings),
        });
    }

    async deleteProject(project = this.defaultProject): Promise<{ deleted: boolean }> {
        return this.json(`rest.deleteProject ${project}`, `/api/v1/projects/${project}`, {
            method: "DELETE",
        });
    }

    async getServer(): Promise<ServerConfig> {
        return this.json("rest.getServer", "/api/v1/config/server");
    }

    async putServer(server: ServerConfig, expectedRevision?: number): Promise<ServerConfig> {
        const headers: Record<string, string> = { "content-type": "application/json" };
        if (expectedRevision !== undefined) headers["if-match"] = `"${expectedRevision}"`;
        return this.json("rest.putServer", "/api/v1/config/server", {
            method: "PUT",
            headers,
            body: JSON.stringify(server),
        });
    }

    async getLimits(): Promise<LimitsConfig> {
        return this.json("rest.getLimits", "/api/v1/config/limits");
    }

    async putLimits(limits: LimitsConfig): Promise<LimitsConfig> {
        return this.json("rest.putLimits", "/api/v1/config/limits", {
            method: "PUT",
            headers: { "content-type": "application/json" },
            body: JSON.stringify(limits),
        });
    }

    async getObject(digest: string): Promise<ArrayBuffer> {
        return this.steps.run(`rest.getObject ${digest.slice(0, 12)}`, async () => {
            const response = await this.request(`/api/v1/objects/${digest}`);
            return response.arrayBuffer();
        });
    }

    async putObject(digest: string, body: string | Uint8Array): Promise<void> {
        await this.steps.run(`rest.putObject ${digest.slice(0, 12)}`, async () => {
            await this.request(`/api/v1/objects/${digest}`, {
                method: "PUT",
                body,
            });
        });
    }

    raw(path: string, init?: RequestInit): Promise<Response> {
        return this.request(path, init);
    }
}
