import { app } from "hull:app";
import { fs } from "hull:fs";
// The JS twin of app.lua (tests/e2e_self_identity.sh): app.main only.
app.manifest({ name: "self-identity", modules: ["hull/fs@1"],
               fs: { read: ["probe.txt"] } });
app.main((ctx) => {
    const b = app.binary();
    const p = app.process();
    const st = fs.stat("probe.txt");
    const out = ctx.stdout;
    out.write(`sha256=${b.sha256}\n`);
    out.write(`version=${b.version}\n`);
    out.write(`uid=${p.uid}\n`);
    out.write(`euid=${p.euid}\n`);
    out.write(`gid=${p.gid}\n`);
    out.write(`egid=${p.egid}\n`);
    out.write(`ngroups=${p.groups.length}\n`);
    out.write(`stat_uid=${st.uid}\n`);
    out.write(`stat_gid=${st.gid}\n`);
    out.write(`again=${app.binary().sha256 === b.sha256}\n`);
    out.flush();
    return 0;
});
