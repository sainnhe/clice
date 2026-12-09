import { expect } from "vitest";
import { test } from "@clice/tools/testing";

// An editor restarting its server may start the new one before the old one
// has saved and gone: the new one follows committed indexes read-only, then
// takes the writer over without a restart.
test("a restart takes the index over", async (t) => {
    const first = await t.start({ lastRule: { skip_function_body: false } });
    await first.indexed();
    const second = await t.start({
        lastRule: { skip_function_body: false },
        env: { CLICE_TEST_WRITER_WAIT_MS: "1" },
    });
    await t.show("while waiting", second.workspaceSymbols("compute"));
    expect(await second.errors("main.cpp")).toEqual([]);
    expect((await second.counts()).index).toBe(0);
    const third = await t.start({
        lastRule: { skip_function_body: false },
        env: { CLICE_TEST_WRITER_WAIT_MS: "1" },
    });
    expect(await third.errors("main.cpp")).toEqual([]);
    expect((await third.counts()).index).toBe(0);

    const secondRefreshed = await second.watch("indexRefreshed");
    const thirdRefreshed = await third.watch("indexRefreshed");
    t.disk.edit("a.h", { before: "struct Animal", insert: "struct NewSymbol {};\n" });
    await first.sync({ poll: true });
    expect((await first.workspaceSymbols("NewSymbol")).length).toBeGreaterThan(0);
    await Promise.all([secondRefreshed.reached(), thirdRefreshed.reached()]);
    const during = second.workspaceSymbols("NewSymbol");
    expect((await during).length).toBeGreaterThan(0);
    await t.show("refreshed", during);
    expect((await third.workspaceSymbols("NewSymbol")).length).toBeGreaterThan(0);
    expect((await second.counts()).index).toBe(0);
    expect((await third.counts()).index).toBe(0);

    const secondReady = await second.watch("writerReady");
    const thirdReady = await third.watch("writerReady");
    const handover = Promise.race([
        secondReady.reached().then(() => second),
        thirdReady.reached().then(() => third),
    ]);
    await first.stop();
    const winner = await handover;
    await winner.sync();

    const reloaded = second.workspaceSymbols("NewSymbol");
    expect((await reloaded).length).toBeGreaterThan(0);
    await t.show("after handover", reloaded);
    expect((await third.workspaceSymbols("NewSymbol")).length).toBeGreaterThan(0);
    expect(await second.errors("main.cpp")).toEqual([]);
    // The reloaded index is fresh; no poll or compensating reindex is needed.
    expect((await second.counts()).index).toBe(0);
    expect((await third.counts()).index).toBe(0);
    await t.cli("index");
});
