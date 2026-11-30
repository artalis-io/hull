// An absolute, read-only fs grant (fs_policy.h HL_FS_ROOT_ABSOLUTE).
import { app } from "hull:app";
import { fs } from "hull:fs";
import { env } from "hull:env";
app.manifest({
    modules: ["hull/fs@1", "hull/env@1"],
    env: ["FS_ABS_DIR"],
    fs: { read: ["@@DIR@@/conf/", "@@DIR@@/one.json"], write: ["out/"] },
});
const dec = (b) => typeof b === "string" ? b : String.fromCharCode(...new Uint8Array(b));
function attempt(label, f) {
    try { console.log(`${label}=${f()}`); }
    catch (e) { console.log(`${label}=ERR ${String(e && e.message || e).replace(/\n/g, " ")}`); }
}
app.main(() => {
    const d = env.get("FS_ABS_DIR");
    attempt("conf", () => dec(fs.read(`${d}/conf/a.json`)));
    attempt("one", () => dec(fs.read(`${d}/one.json`)));
    attempt("other", () => dec(fs.read(`${d}/other.json`)));
    attempt("list", () => fs.list(`${d}/conf`).length);
    attempt("write", () => fs.write(`${d}/conf/new.json`, "x"));
    return 0;
});
