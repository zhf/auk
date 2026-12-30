import { Database, Value, decimal } from "aukdb";
async function example(): Promise<Value[][]> {
    const db = await Database.create();
    const c = await db.connect();
    try {
        return await c.transaction(async tx => {
            const p = await tx.prepare("SELECT ?, ?, ?");
            const result = await p.execute([12n, decimal("1.23"), "text"]);
            await p.close();
            return result.getRows();
        });
    } finally {
        await c.close();
        await db.close();
    }
}
void example;

import { Agent, ToolResult } from "aukdb";
async function tool(agent: Agent): Promise<ToolResult> {
    const result = await agent.sql("SELECT 42 AS x", {keepAs: "answer"});
    if (!result.errors) {
        await agent.assert("SELECT x=42 FROM answer");
        await agent.receipt("answer", "answer.receipt");
        await agent.verify("answer.receipt");
        for await (const batch of agent.batches("answer")) {
            const values: Uint8Array = batch.columns[0].buffers[1];
            void values;
        }
    }
    return result;
}
void tool;
