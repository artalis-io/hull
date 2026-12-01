import { app } from "hull:app";
import { db } from "hull:db";
// The JS twin of app.lua (sandbox_internal_db.absent_file_no_warn).
app.manifest({
    name: "state-quiet",
    state: { name: "hull-e2e-quiet" },
    modules: ["hull/db@1"],
    databases: { named: { default: "@state/data.db" } },
});
app.main(() => {
    db.default().exec("INSERT INTO notes (body) VALUES ('x')");
    console.log("notes=" + String(db.default().query("SELECT COUNT(*) AS n FROM notes")[0].n));
    return 0;
});
