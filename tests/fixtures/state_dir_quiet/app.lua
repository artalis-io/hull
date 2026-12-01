-- A state-directory app whose modules reach no internal table: Hull makes no
-- <state>/.hull/internal.db for it, and a run from a fresh state directory
-- prints nothing of its own (sandbox_internal_db.absent_file_no_warn).
local hdb = require("hull.db")
app.manifest({
    name = "state-quiet",
    state = { name = "hull-e2e-quiet" },
    modules = { "hull/db@1" },
    databases = { named = { default = "@state/data.db" } },
})
app.main(function()
    hdb.default().exec("INSERT INTO notes (body) VALUES ('x')")
    print("notes=" .. tostring(hdb.default().query("SELECT COUNT(*) AS n FROM notes")[1].n))
    return 0
end)
