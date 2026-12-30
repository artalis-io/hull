// SPDX-License-Identifier: AGPL-3.0-or-later
// Append only to a private, loopback qualification copy of the notebook.
const metrics = (hull as unknown as {_testLifecycleStats: () => object})._testLifecycleStats;
if (!metrics) throw new Error("HULL_TEST_LIFECYCLE required");
app.get("/stats", (_, r) => r.json({...metrics(), inTransaction: db.inTransaction(),
    databases:db.query("PRAGMA database_list").length}));
app.post("/rollback", hullWebHandler(origin, () => {
    const marker = Error("rollback");
    try {
        db.batch(() => {
            db.exec("INSERT INTO notes(owner,title) VALUES('probe','rollback')");
            throw marker;
        });
    } catch (e) {
        if (e !== marker) throw e;
    }
    if (db.inTransaction() || db.query("SELECT id FROM notes WHERE owner='probe'").length)
        throw Error("rollback failed");
    return new Response(null, {status:204});
}));
app.get("/deadline", hullWebHandler(origin, async () => {
    const signal = AbortSignal.timeout(100);
    try { await fetch(upstream + "/stall", {signal}); }
    catch {
        if (signal.aborted) return new Response(null, {status:504});
    }
    throw Error("deadline expected");
}));
app.get("/tls", hullWebHandler(origin, async () => {
    try { await fetch(upstream.replace("http:", "https:") + "/"); }
    catch { return new Response(null, {status:502}); }
    throw Error("TLS to plaintext unexpectedly succeeded");
}));
app.get("/large", hullWebHandler(origin, () => {
    let count = 0;
    return new Response(new ReadableStream<Uint8Array>({
        pull(c) {
            if (++count <= 128) c.enqueue(new Uint8Array(32768));
            else c.close();
        }
    }));
}));
app.get("/full", hullWebHandler(origin, async () => {
    for (let i=0; i<1024; ++i) setTimeout(()=>{},60000);
    await hull.sleep(3000);
    return new Response(null,{status:204});
}));
app.get("/admission", hullWebHandler(origin, () => {
    try { clearInterval(setTimeout(()=>{},5000)); }
    catch (e) {
        if (e instanceof RangeError) return new Response(null,{status:503});
        throw e;
    }
    return new Response(null,{status:204});
}));
