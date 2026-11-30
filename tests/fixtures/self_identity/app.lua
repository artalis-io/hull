-- The process's own identity (app.process, app.binary) and fs.stat's
-- owner / group, printed as key=value lines (tests/e2e_self_identity.sh).
-- app.main only: the serve_cli.c runner in a built binary.
app.manifest({ name = "self-identity", modules = { "hull/fs@1" },
               fs = { read = { "probe.txt" } } })
local fs = require("hull.fs")
app.main(function(ctx)
    local b = app.binary()
    local p = app.process()
    local st = fs.stat("probe.txt")
    local out = ctx.stdout
    out:write("sha256=" .. tostring(b.sha256) .. "\n")
    out:write("version=" .. b.version .. "\n")
    out:write("uid=" .. p.uid .. "\n")
    out:write("euid=" .. p.euid .. "\n")
    out:write("gid=" .. p.gid .. "\n")
    out:write("egid=" .. p.egid .. "\n")
    out:write("ngroups=" .. #p.groups .. "\n")
    out:write("stat_uid=" .. st.uid .. "\n")
    out:write("stat_gid=" .. st.gid .. "\n")
    -- Cached: a second call answers the same.
    out:write("again=" .. tostring(app.binary().sha256 == b.sha256) .. "\n")
    out:flush()
    return 0
end)
