import { Database, Value, decimal } from "tealdb";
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
