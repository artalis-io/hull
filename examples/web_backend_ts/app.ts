// SPDX-License-Identifier: AGPL-3.0-or-later
// Loopback demonstration. Sessions identify independent guest notebooks.
import {app} from "hull:app";
import {db as database} from "hull:db";
import {session} from "hull:web:middleware:session";
import {cookie} from "hull:web:cookie";

app.manifest({
    modules:["hull/http-server@1", "hull/http-client@1", "hull/db@1",
             "hull/web/middleware/session@1", "hull/web/cookie@1",
             "hull/crypto@1", "hull/time@1"],
    hosts:["127.0.0.1"]
});
const db = database.default();
session.init({ttl:1800});
db.exec("CREATE TABLE IF NOT EXISTS notes (id INTEGER PRIMARY KEY, owner TEXT NOT NULL, title TEXT NOT NULL)");
const origin = "http://127.0.0.1:8080";
const upstream = "http://127.0.0.1:17863";
app.post("/session", (_req, res) => {
    const id = session.create({guest:true});
    res.header("Set-Cookie", "notebook=" + id + "; HttpOnly; SameSite=Strict; Path=/");
    res.status(201).json({ready:true});
});
app.use("*", "/*", (req, res) => {
    if (req.path === "/session") return 0;
    const id = cookie.parse(req.headers.cookie || "").notebook;
    if (!id || !session.load(id)) {
        res.status(401).json({error:"session required"});
        return 1;
    }
    req.ctx.notebook = id;
    return 0;
});
app.post("/notes", hullWebHandler(origin, async (request, {ctx}) => {
    let data: unknown;
    try { data = await request.json(); }
    catch { return new Response(null, {status:400}); }
    if (!data || typeof data !== "object" || !("title" in data) ||
        typeof data.title !== "string" || data.title.length > 200)
        return new Response(null, {status:422});
    db.exec("INSERT INTO notes(owner,title) VALUES(?,?)", [ctx.notebook, data.title]);
    return Response.json({created:true}, {status:201});
}));
app.get("/notes/:id", hullWebHandler(origin, (_request, {params, ctx}) => {
    const row = db.query("SELECT id,title FROM notes WHERE id=? AND owner=?",
                         [params.id, ctx.notebook])[0];
    return row ? Response.json(row) : new Response(null, {status:404});
}));
app.post("/upload", async (req, res) => {
    let bytes = 0;
    try {
        for await (const part of req.multipart())
            for await (const chunk of part.chunks()) bytes += chunk.byteLength;
    } catch {
        res.status(400).json({error:"invalid multipart upload"});
        return;
    }
    if (bytes > 65536) res.status(413).json({error:"upload exceeds 64 KiB"});
    else res.json({bytes});
}, {multipart:{maxPartSize:98304, maxTotalSize:131072, maxParts:4}});
app.get("/export", hullWebHandler(origin, async request => {
    try {
        const response = await fetch(upstream + "/export", {signal:request.signal});
        if (response.ok) return new Response(response.body, {
            headers:{"content-type":"application/octet-stream"}
        });
        await response.body?.cancel();
    } catch { request.signal.throwIfAborted(); }
    return new Response(null, {status:502});
}));
