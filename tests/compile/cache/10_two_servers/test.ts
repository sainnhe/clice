import { expect } from "vitest";
import { test } from "@clice/tools/testing";

// Two editor windows on one project: the second reads the index the first
// keeps and compiles open documents, without starting another index pass.
test("a second window serves read-only", async (t) => {
    const first = await t.start();
    await first.indexed();
    t.disk.write("header.h", "#pragma once\n\nstruct Shared {\n    int y;\n};\n");
    await t.show("changed", first.errors("main.cpp"));
    // The batch timeout must not refuse the editor's read-only service.
    const second = await t.start({ env: { CLICE_TEST_WRITER_WAIT_MS: "1" } });
    const indexed = second.workspaceSymbols("main");
    expect((await indexed).length).toBeGreaterThan(0);
    await t.show("index", indexed);
    await t.show("diagnostics", second.errors("main.cpp"));
    expect((await second.counts()).index).toBe(0);
    t.disk.edit("header.h", { before: "struct Shared", insert: "struct Later {};\n" });
    await first.sync({ poll: true });
    expect((await first.workspaceSymbols("Later")).length).toBeGreaterThan(0);
    // Cancellation reaches the indefinite lock wait before the holder exits.
    await second.stop();
});

test("a read-only document does not wait for the other writer", async (t) => {
    const first = await t.start({ lastRule: { readonly: "on" } });
    await first.indexed();
    // Reconciliation sees a different command, but the old shard remains
    // positionally usable while no background index can run here.
    t.disk.database({ "main.cpp": ["-DCHANGED"] });
    const second = await t.start({
        lastRule: { readonly: "on" },
        env: { CLICE_TEST_WRITER_WAIT_MS: "1" },
    });
    second.open("main.cpp", { pull: false });
    const symbols = await second.documentSymbols("main.cpp");
    expect(symbols.length).toBeGreaterThan(0);
    await second.stop();
});
