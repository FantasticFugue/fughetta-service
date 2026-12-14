import type { Agent, ConnectOptions, ReadResult } from "./agent";
import type { AgentRuntime } from "./runtime";

export class Worldline {
    constructor(readonly runtime: AgentRuntime, readonly name: string) {}

    fork(): Promise<Worldline>;
    fork(count: number): Promise<Worldline[]>;
    async fork(count?: number): Promise<Worldline | Worldline[]> {
        if (count === undefined) {
            const [created] = await this.runtime.createWorldlines(this.name, 1);
            return created;
        }
        return this.runtime.createWorldlines(this.name, count);
    }

    connect(handle: string, options: Omit<ConnectOptions, "worldline"> = {}): Promise<Agent> {
        return this.runtime.connect(handle, { ...options, worldline: this });
    }

    async snapshotAt(revision: number, path: string): Promise<ReadResult> {
        const reader = await this.connect("__snapshot__");
        try {
            return await reader.read(path, { revision });
        } finally {
            await reader.close();
        }
    }
}
