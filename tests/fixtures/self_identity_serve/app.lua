-- app.binary() under the serve.c runner (a route is registered); main
-- prints the hash and returns 3, so the process exits without serving.
app.manifest({ name = "self-identity-serve", modules = { "hull/http-server@1" } })
app.get("/ping", function(_req, res) res:text("pong") end)
app.main(function(ctx)
    ctx.stdout:write("sha256=" .. tostring(app.binary().sha256) .. "\n")
    ctx.stdout:flush()
    return 3
end)
