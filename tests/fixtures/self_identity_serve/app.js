import { app } from "hull:app";
// app.binary() under the serve.c runner; see app.lua.
app.manifest({ name: "self-identity-serve", modules: ["hull/http-server@1"] });
app.get("/ping", (_req, res) => res.text("pong"));
app.main((ctx) => {
    ctx.stdout.write(`sha256=${app.binary().sha256}\n`);
    ctx.stdout.flush();
    return 3;
});
