--
-- hull.build - Build a standalone hull application binary
--
-- Usage: hull build [options] [app_dir]
--   --runtime lua|js|both  Runtime to include (default: lua)
--   --sign <key_file>      Sign with Ed25519 private key
--   --compiler system|<path>  Opt into a system C compiler (default: NONE - the
--                             compiler-free object emitter + linker; docs/compiler_free_build.md)
--   --output <path>        Output binary path
--                          (default: app_dir/app, or app_dir/app.com on
--                           Windows - see host_exe_suffix below)
--   --keep-build-artifacts Leave cosmocc's debug sidecars beside the binary
--                          instead of moving them into .hull/build/
--
-- SPDX-License-Identifier: AGPL-3.0-or-later
--

local json = require("hull.json")
local hex = require("hull.encoding").hex
local crypto = require("hull.crypto")
local fcompose = require("hull.feature_compose")

-- App-derived text (a file name from the app's tree) is printed through
-- tool.escape, which keeps it on one line (audit 32). tool.stderr / print
-- escape every control byte but LF / tab themselves since audit 33, and
-- leave tool.escape's output (no control bytes) as it is.
local esc = tool.escape or function(x) return tostring(x) end
-- The per-feature compose registry (single source of truth): { backend, type,
-- hook, cxx, base_group, whole_archive, libs } per --with feature. Hoisted out
-- of main() during the build modularization (docs/build_modularization.md).
local FEATURE_SPECS = require("hull.feature_specs")

-- ── Host-aware artifact naming + command rendering ───────────────────
--
-- The produced binary must be LAUNCHABLE on the host that produced it.
-- On Windows that means it needs an executable extension: Windows will not
-- run an extensionless file, so the APE `hull build` emitted as `app` could
-- not be started at all (`.\app` did nothing; renaming it to `app.com` made
-- it work). ".com" is the APE convention on Windows and is already how the
-- installer names hull itself (hull.com).
--
-- These delegate to ONE C implementation (src/hull/shared/host.c), the same
-- one `hull doctor` consults, rather than scattering per-platform string
-- literals. On a build of hull that predates them, they degrade to POSIX
-- behaviour, which is exactly the previous behaviour.
local function host_exe_suffix()
    if tool.exe_suffix then return tool.exe_suffix() end
    return ""
end

-- "./app" on POSIX, ".\app.com" on Windows. NEITHER PowerShell NOR a POSIX
-- shell searches the current directory, so a bare relative name is never a
-- runnable instruction - every "now run it" line goes through this.
local function render_exec(path)
    if tool.render_exec then return tool.render_exec(path) end
    if path:sub(1, 1) == "/" or path:sub(1, 2) == "./" then return path end
    return "./" .. path
end

-- ── Argument parsing ─────────────────────────────────────────────────

local function parse_args()
    local opts = {
        runtime = "lua",
        sign = nil,
        cc = nil,         -- resolved from tool.cc (set by C, default cosmocc)
        output = nil,
        app_dir = ".",
        aot = true,       -- AOT compile WASM modules (--no-aot to disable)
        trust_prebuilt_aot = false, -- embed AOT committed in the app tree
                          -- (compute/*.aot.*, AOT code saved as .wasm);
                          -- by default only AOT this build compiles is
                          -- embedded (--trust-prebuilt-aot)
        cache = true,     -- Use the AOT artifact cache at
                          -- $HOME/.hull/cache/compute-aot/. --no-cache
                          -- forces a fresh wamrc invocation (still
                          -- writes results back to the cache).
        target = nil,     -- cross-compilation target arch (e.g. "x86_64", "aarch64")
        build_compute = true, -- Auto-rebuild compute/<name>/<name>.c → .wasm
                              -- (--no-build-compute to disable)
        verify_platform = true, -- Cross-check libhull_platform.a SHA-256
                                -- against the embedded signed manifest.
                                -- --no-verify-platform skips it; use for
                                -- dev hulls (no embedded manifest) or
                                -- forks signing with their own platform key.
        no_compiler = true,     -- Compiler-free build (DEFAULT):
                                -- emit app_registry.o (obj_emit) + extract the
                                -- bundled app_main.o / app_feature_registry-<rt>.o
                                -- and link, with no C compiler. Auto-falls back
                                -- to the compiler for --with features / cosmo /
                                -- when no linker is resolvable (see the guard in
                                -- main()). `--compiler[=X]` forces the compiler
                                -- path. docs/compiler_free_build.md
    }

    local i = 1
    while i <= #arg do
        local a = arg[i]
        if a == "--runtime" then
            i = i + 1
            opts.runtime = arg[i]
        elseif a == "--sign" then
            i = i + 1
            opts.sign = arg[i]
        elseif a == "--compiler" then
            i = i + 1
            local comp = arg[i]
            if comp == "tcc" then
                opts.cc = "tcc"
            elseif comp == "system" then
                opts.cc = "system"
            else
                opts.cc = comp
            end
            -- Asking for a specific compiler opts back into the compiler path
            -- (the emit path is now the default).
            opts.no_compiler = false
        elseif a:sub(1, 11) == "--compiler=" then
            opts.cc = a:sub(12)
            opts.no_compiler = false
        elseif a == "--linker" then
            -- Link backend (system | lld | <path>). The tool VM already
            -- selected it (tool.c parses --linker into hl_linker_select and
            -- exposes tool.linker); consume the value so it is not mistaken for
            -- the app dir. docs/toolchain_free_build.md
            i = i + 1
            opts.linker = arg[i]
        elseif a:sub(1, 9) == "--linker=" then
            opts.linker = a:sub(10)
        elseif a == "--output" or a == "-o" then
            i = i + 1
            opts.output = arg[i]
        elseif a == "--no-aot" then
            opts.aot = false
        elseif a == "--trust-prebuilt-aot" then
            opts.trust_prebuilt_aot = true
        elseif a == "--no-cache" then
            opts.cache = false
        elseif a == "--no-build-compute" then
            opts.build_compute = false
        elseif a == "--keep-build-artifacts" then
            -- Opt out of relocating cosmocc's debug sidecars (see
            -- relocate_build_artifacts): leave them beside the binary the
            -- way pre-0.14 builds did.
            opts.keep_build_artifacts = true
        elseif a == "--no-compiler" then
            opts.no_compiler = true
        elseif a == "--target" then
            i = i + 1
            opts.target = arg[i]
        elseif a:sub(1, 9) == "--target=" then
            opts.target = a:sub(10)
        elseif a == "--no-verify-platform" then
            opts.verify_platform = false
        elseif a == "--platform-sig" then
            i = i + 1
            opts.platform_sig = arg[i]
        elseif a:sub(1, 15) == "--platform-sig=" then
            opts.platform_sig = a:sub(16)
        elseif a == "--flavor" then
            i = i + 1
            opts.flavor = arg[i]
        elseif a:sub(1, 9) == "--flavor=" then
            opts.flavor = a:sub(10)
        elseif a == "--with" then
            i = i + 1
            opts.with = opts.with or {}
            for f in tostring(arg[i]):gmatch("[^,]+") do opts.with[f] = true end
        elseif a:sub(1, 7) == "--with=" then
            opts.with = opts.with or {}
            for f in a:sub(8):gmatch("[^,]+") do opts.with[f] = true end
        elseif a:sub(1, 1) ~= "-" then
            opts.app_dir = a
        end
        i = i + 1
    end

    if not opts.output then
        -- Host-aware DEFAULT only. An explicit --output/-o is honoured
        -- verbatim (a user cross-producing an artifact for another host must
        -- stay in control of its name), and on POSIX the suffix is "" so the
        -- default remains exactly `app_dir/app` as it always was.
        opts.output = opts.app_dir .. "/app" .. host_exe_suffix()
    end

    return opts
end

-- ── File utilities ───────────────────────────────────────────────────

local function read_file(path)
    return tool.read_file(path)
end

local function write_file(path, data)
    return tool.write_file(path, data)
end

local function file_exists(path)
    return tool.file_exists(path)
end

-- ── Build-artifact hygiene ───────────────────────────────────────────
--
-- cosmocc emits DEBUG SIDECARS beside the APE it links: an x86_64 ELF with
-- symbols (`<base>.com.dbg`) and the aarch64 ELF (`<base>.aarch64.elf`).
-- Neither is shippable and neither is read after the build - the only in-tree
-- consumer is the post-link `nm` symbol check below, which runs BEFORE this.
-- Leaving them in the project root made it ambiguous which of the three files
-- was the program, so they are moved under `<app_dir>/.hull/build/`.
--
-- Kept deliberately simple and non-destructive:
--   * only files this build just produced: the candidate paths are
--     snapshotted before the link and a candidate is relocated only if
--     it appeared, or its mtime advanced, across it - a pre-existing
--     `app.dbg` a native build never touched is left alone;
--   * a move failure is a warning, never a build failure (the shippable
--     binary is already correct at that point);
--   * `--keep-build-artifacts` restores the old layout for anyone whose
--     packaging expects the sidecars in place.
--
-- The shippable binary itself never moves: signing, `hull verify`, and
-- `hull inspect` all address opts.output, which is untouched.
local BUILD_ARTIFACT_SUFFIXES = { ".com.dbg", ".dbg", ".aarch64.elf" }

-- Every path the linker COULD drop beside opts.output. cosmocc derives
-- sidecar names from the output base with any trailing ".com" removed, so
-- `-o app` and `-o app.com` both yield `app.com.dbg`; probe both spellings
-- rather than encoding a guess about the driver.
local function build_artifact_candidates(opts)
    local bases = { opts.output }
    if opts.output:sub(-4) == ".com" then
        bases[#bases + 1] = opts.output:sub(1, -5)
    end
    local paths, seen = {}, {}
    for _, base in ipairs(bases) do
        for _, sfx in ipairs(BUILD_ARTIFACT_SUFFIXES) do
            local path = base .. sfx
            if path ~= opts.output and not seen[path] then
                seen[path] = true
                paths[#paths + 1] = path
            end
        end
    end
    return paths
end

-- Snapshot the candidates BEFORE the link, so relocation can tell an artifact
-- THIS invocation produced from a same-named file that was already sitting in
-- the project. Without it, a native build (which emits no sidecars at all)
-- would still relocate a developer's own `app.dbg`.
local function snapshot_build_artifacts(opts)
    local snap = {}
    for _, path in ipairs(build_artifact_candidates(opts)) do
        if file_exists(path) then
            -- `false` records "existed, mtime unreadable": treated as
            -- untouched unless it demonstrably changed.
            snap[path] = tool.file_mtime(path) or false
        end
    end
    return snap
end

local function relocate_build_artifacts(opts, snap)
    if opts.keep_build_artifacts then return nil end
    snap = snap or {}

    local found = {}
    for _, path in ipairs(build_artifact_candidates(opts)) do
        if file_exists(path) then
            local before = snap[path]
            local now = tool.file_mtime(path)
            -- Produced by this build if it was not there beforehand, or if it
            -- was and the link rewrote it (mtime advanced). A pre-existing
            -- file we cannot prove we touched stays where its owner put it.
            if before == nil or (before and now and now > before) then
                found[#found + 1] = path
            end
        end
    end
    if #found == 0 then return nil end

    -- Keep the sidecars beside the thing they describe: the directory the
    -- OUTPUT landed in, which is the app dir by default and the caller's
    -- chosen directory under an explicit `-o`.
    local out_dir = opts.output:match("^(.*)[/\\][^/\\]*$") or opts.app_dir
    local dest_dir = out_dir .. "/.hull/build"
    if not tool.mkdir(dest_dir) then
        -- One warning, not one per file. Nothing is broken: the shippable
        -- binary is already correct and the sidecars simply stay put.
        tool.stderr("hull build: warning: could not create " .. dest_dir
                    .. "; leaving debug artifacts in place\n")
        return nil
    end

    local moved = 0
    for _, path in ipairs(found) do
        local name = path:match("([^/\\]+)$") or path
        if tool.rename(path, dest_dir .. "/" .. name) then
            moved = moved + 1
        else
            tool.stderr("hull build: warning: could not move " .. path
                        .. " into " .. dest_dir .. "\n")
        end
    end
    if moved == 0 then return nil end
    return dest_dir, moved
end

-- List .lua files recursively in a directory (using tool.find_files)
local function find_lua_files(dir)
    return tool.find_files(dir, "*.lua")
end

-- List .json data files recursively in a directory (excludes static/ and templates/)
local function find_json_files(dir)
    local all = tool.find_files(dir, "*.json")
    local result = {}
    local static_prefix = dir .. "/static/"
    local tpl_prefix = dir .. "/templates/"
    for _, f in ipairs(all) do
        if f:sub(1, #static_prefix) ~= static_prefix and
           f:sub(1, #tpl_prefix) ~= tpl_prefix then
            result[#result + 1] = f
        end
    end
    return result
end

-- Find wamrc binary. Lookup order is implemented in C by
-- `hl_tools_lookup_path` (see include/hull/tools_install.h):
--   1. $HOME/.hull/tools/wamrc   (canonical install for `hull tools install`)
--   2. dirname(hull_exe)/wamrc   (ejected / portable installs)
--   3. wamrc on $PATH            (system / brew install)
-- Nothing relative to the working directory: a `./build/wamrc` there came
-- from whatever repo is being built (a cloned one could ship its own) and
-- ran as the user. A dev build of wamrc goes beside hull or on PATH.
local function find_wamrc()
    return tool.find_tool("wamrc")
end

-- Round-6 M2: an AOT file is usable only with the stamp Hull's patched wamrc
-- (WAMR patch 0007) writes into the target-info section's `reserved` u64,
-- vouching for the loop-header terminate check the compute timeout relies on.
-- Mirrors include/hull/cap/wasm_aot_stamp.h (the runtime refuses the same
-- files): magic "\0aot" at 0, target-info section (type 0, size 48) at 8, the
-- stamp at 40 - version + flags (u32 LE) then "HULL" (0x48554C4C).
--
-- Audit 31: the stamp's low u32 is the version in its low 16 bits plus flag
-- bits wamrc sets from what it actually generated - 0x10000 memory bounds
-- checks, 0x20000 native-stack bounds checks. Hull's WAMR runtime has no
-- hardware bound check (no guard region past linear memory), so AOT code
-- without software bounds checks would load and store host memory.
local AOT_STAMP_VERSION = 2
local AOT_STAMP_REQUIRED_FLAGS = 0x30000
local function aot_stamp_status_data(data)
    if not data or #data < 64 then return "not an AOT file" end
    local magic, _, sec_type, sec_size = string.unpack("<I4I4I4I4", data, 1)
    if magic ~= 0x746F6100 or sec_type ~= 0 or sec_size ~= 48 then
        return "not an AOT file"
    end
    local low, stamp = string.unpack("<I4I4", data, 41)
    if stamp ~= 0x48554C4C then return "no Hull terminate-check stamp" end
    local version = low & 0xFFFF
    if version ~= AOT_STAMP_VERSION then
        return "stamp version " .. version .. ", expected " .. AOT_STAMP_VERSION
    end
    if low & AOT_STAMP_REQUIRED_FLAGS ~= AOT_STAMP_REQUIRED_FLAGS then
        return "compiled without software bounds checks"
    end
    return nil
end
local function aot_stamp_status(path)
    return aot_stamp_status_data(tool.read_file(path))
end

-- The wamrc flags every compute AOT is compiled with (audit 31). Also folded
-- into the AOT cache key, so an entry compiled under another set is never
-- reused. --bounds-checks=1 / --stack-bounds-checks=1: on a 64-bit target
-- wamrc otherwise drops the memory bounds checks and relies on guard pages
-- Hull's runtime does not reserve (docs/wamr_patches.md, "Bounds checks").
-- --enable-shared-heap: see the comment at the spawn below.
local AOT_WAMRC_FLAGS = {"--enable-shared-heap", "--bounds-checks=1",
                         "--stack-bounds-checks=1"}

-- The flag sets to try, in order, for one target arch (#1311). wamrc targets
-- the generic CPU of an arch by default; on x86-64 that is SSE2, and wamrc
-- refuses a module that uses SIMD128 ("SIMD compatibility check failed"), so
-- such a module shipped interpreter-only. A failed x86-64 compile is retried
-- once with --cpu=x86-64-v2 (SSE4.2, every x86-64 server CPU since 2009 - SIMD
-- code needs SSE4.1 anyway). Modules that compile for the generic CPU keep it:
-- the CPU floor rises only for a module that needs it. aarch64 has NEON in its
-- baseline. Each set is its own AOT cache key (the flags are in it).
local function aot_flag_sets(arch)
    local sets = { AOT_WAMRC_FLAGS }
    if arch == "x86_64" then
        local v2 = {}
        for _, f in ipairs(AOT_WAMRC_FLAGS) do v2[#v2 + 1] = f end
        v2[#v2 + 1] = "--cpu=x86-64-v2"
        sets[2] = v2
    end
    return sets
end

-- WAMR picks its loader by these four bytes ("\0aot"), not by the file name,
-- so AOT code saved as compute/<name>.wasm runs as AOT (round 7).
local function has_aot_magic_data(data)
    return data ~= nil and #data >= 4 and
           string.unpack("<I4", data, 1) == 0x746F6100
end
local function has_aot_magic(path)
    return has_aot_magic_data(tool.read_file(path))
end

-- Detect if a WASM binary uses Memory64 (64-bit memory addressing).
-- Checks the memory section (ID 5) limits flags for bit 2 (0x04).
local function is_memory64_wasm(path)
    local data = tool.read_file(path)
    if not data then return false end
    if #data < 8 then return false end
    -- Skip 8-byte WASM header, then scan sections
    local pos = 9  -- 1-indexed
    while pos <= #data do
        local section_id = data:byte(pos)
        pos = pos + 1
        -- Decode LEB128 section size
        local size = 0
        local shift = 0
        repeat
            if pos > #data then return false end
            local b = data:byte(pos)
            pos = pos + 1
            size = size + ((b % 128) * (2 ^ shift))
            shift = shift + 7
        until b < 128
        if section_id == 5 then  -- Memory section
            -- First byte in section is count (LEB128), then limits flags
            if pos > #data then return false end
            local count_b = data:byte(pos)  -- usually 1
            if count_b < 1 then return false end
            -- Skip count LEB128
            repeat
                if pos > #data then return false end
                local b = data:byte(pos)
                pos = pos + 1
            until b < 128
            -- Now at limits flags byte
            if pos > #data then return false end
            local flags = data:byte(pos)
            return (flags % 8) >= 4  -- bit 2 = Memory64
        end
        pos = pos + size
    end
    return false
end

-- Detect target architecture from compiler toolchain
local function detect_target_arch(cc)
    if cc:find("aarch64") then return "aarch64" end
    if cc:find("arm64") then return "aarch64" end
    if cc:find("x86_64") then return "x86_64" end
    local out = tool.spawn_read({cc, "-dumpmachine"})
    if out then
        if out:find("aarch64") or out:find("arm64") then return "aarch64" end
        if out:find("x86_64") or out:find("amd64") then return "x86_64" end
    end
    return nil
end

-- List .js files recursively in a directory (excludes static/, templates/, node_modules/)
local function find_js_files(dir)
    local all = tool.find_files(dir, "*.js")
    local result = {}
    local static_prefix = dir .. "/static/"
    local tpl_prefix = dir .. "/templates/"
    local nm_prefix = dir .. "/node_modules/"
    for _, f in ipairs(all) do
        if f:sub(1, #static_prefix) ~= static_prefix and
           f:sub(1, #tpl_prefix) ~= tpl_prefix and
           f:sub(1, #nm_prefix) ~= nm_prefix then
            result[#result + 1] = f
        end
    end
    return result
end

-- List .html files recursively in a directory
local function find_html_files(dir)
    return tool.find_files(dir, "*.html")
end

-- An asset directory of the app (templates/, static/, migrations/,
-- compute/, shaders/) must be its own: find_files skips symbolic links below
-- its root but follows the root itself, so a cloned app whose static/ ->
-- ".." had every file under the invocation directory embedded in the signed
-- binary and served (a symlinked migrations/ ran another tree's SQL). The
-- dev server refuses the same layout (audit 20).
local function check_asset_root(dir, tmpdir)
    -- nil (the check was refused) counts as a link: fail closed.
    if tool.is_symlink(dir) ~= false then
        print("hull build: " .. dir .. " is a symbolic link; an app's " ..
              "templates/, static/, migrations/, compute/ and shaders/ " ..
              "directories must be its own (links are not followed)")
        tool.rmdir(tmpdir)
        tool.exit(1)
    end
end

-- List all files recursively in a directory. Used for static-asset
-- enumeration where `static/vendor/htmx.min.js` etc. are legitimate
-- vendored assets that must be embedded - pass include_vendor=true
-- so tool.find_files doesn't skip the vendor/ subdir (its default
-- skip is for source-tree walks).
local function find_all_files(dir)
    return tool.find_files(dir, "*", { include_vendor = true })
end

-- List the top-level .sql files in a migrations directory, sorted: the set
-- `hull dev` / `hull test` / `hull migrate` read (discover_fs_migrations).
-- tool.find_files recurses, so a nested migrations/down/*.sql was embedded
-- and run only in the built binary (audit 25); those are skipped, named.
local function find_sql_files(dir)
    local files, skipped = {}, {}
    local prefix = dir .. "/"
    for _, f in ipairs(tool.find_files(dir, "*.sql")) do
        local rest = f:sub(1, #prefix) == prefix and f:sub(#prefix + 1) or f
        if rest:find("[/\\]") then
            skipped[#skipped + 1] = rest
        else
            files[#files + 1] = f
        end
    end
    table.sort(files)
    if #skipped > 0 then
        table.sort(skipped)
        print("hull build: warning: skipping " .. #skipped .. " .sql file(s) " ..
              "in subdirectories of " .. dir .. " (only top-level " ..
              "migrations run, as in development): " ..
              esc(table.concat(skipped, ", ")))
    end
    return files
end

-- ── xxd in Lua ───────────────────────────────────────────────────────

local function xxd_data(varname, data)
    local lines = {}
    lines[#lines + 1] = "static const unsigned char " .. varname .. "[] = {"
    for i = 1, #data, 12 do
        local chunk = {}
        for j = i, math.min(i + 11, #data) do
            chunk[#chunk + 1] = string.format("0x%02x", data:byte(j))
        end
        lines[#lines + 1] = "  " .. table.concat(chunk, ", ") .. ","
    end
    lines[#lines + 1] = "};"
    return table.concat(lines, "\n")
end

-- ── Build steps ──────────────────────────────────────────────────────

-- Escape a string for a C string literal (shared with eject's codegen
-- tests; audit 29 added `?` against trigraphs).
local c_string_escape = fcompose.c_string_escape

-- Collect the { name = <VFS entry name>, data = <file bytes> } list for the
-- compiler-free build (fed to tool.emit_app_registry). Mirrors the exact
-- entry-naming of generate_app_registry below and sorts by name (the same
-- byte-wise order HlVfs's binary search requires). Kept parallel rather than
-- refactoring the C-emitting path, so the default build is untouched;
-- tests/e2e_compiler_free.sh builds an app both ways and asserts identical
-- runtime behavior, catching any drift.
local function collect_app_entries(app_dir, files)
    local entries = {}
    local function add(path, name)
        local data = read_file(path)
        if not data then
            tool.stderr("hull build: cannot read " .. esc(path) .. "\n"); tool.exit(1)
        end
        entries[#entries + 1] = { name = name, data = data }
    end
    local function rel_of(path) return path:sub(#app_dir + 2) end

    for _, p in ipairs(files.lua or {})     do add(p, "./" .. rel_of(p):gsub("%.lua$", "")) end
    for _, p in ipairs(files.js or {})      do add(p, "./" .. rel_of(p)) end
    for _, p in ipairs(files.json or {})    do add(p, "./" .. rel_of(p)) end
    for _, p in ipairs(files.html or {})    do add(p, rel_of(p)) end   -- templates/…
    for _, p in ipairs(files.static or {})  do add(p, rel_of(p)) end   -- static/…
    for _, p in ipairs(files.sql or {})     do add(p, rel_of(p)) end   -- migrations/…
    for _, p in ipairs(files.compute or {}) do add(p, rel_of(p)) end   -- compute/…
    for _, p in ipairs(files.shaders or {}) do add(p, rel_of(p)) end   -- shaders/…
    for _, item in ipairs(files.compute_aot or {}) do
        local data = read_file(item.path)
        if not data then
            error("hull build: AOT artifact missing or unreadable: " .. item.path)
        end
        entries[#entries + 1] = { name = item.entry_name, data = data }
    end
    -- The pipeline's generated files, in place of the ones they shadow.
    for _, g in ipairs(files.generated or {}) do
        entries[#entries + 1] = { name = g.entry_name, data = g.bytes }
    end
    -- Two files must not embed under one name, as in generate_app_registry:
    -- this (the default, compiler-free) path had no such check, and the
    -- built binary aborted at startup on hl_vfs_init's sorted-order assert
    -- (audit 19).
    local seen_names = {}
    for _, e in ipairs(entries) do
        if seen_names[e.name] then
            tool.stderr("hull build: two files embed under the same name '"
                        .. esc(e.name) .. "' (rename one, e.g. x.json.lua vs x.json)\n")
            tool.exit(1)
        end
        seen_names[e.name] = true
    end
    table.sort(entries, function(a, b) return a.name < b.name end)
    return entries
end

-- H1: the CET (x86-64) / BTI + PAC (aarch64) marking for an object compiled
-- for an ELF target. The linker ANDs the GNU property note over every input, so
-- one unmarked object drops it from the whole app.
local function cf_protection_flag(ts)
    if not ts or ts.fmt ~= "elf" then return nil end
    if ts.arch == "x86_64" then return "-fcf-protection=full" end
    if ts.arch == "aarch64" then return "-mbranch-protection=standard" end
    return nil
end

-- Resolve the build target into { arch, fmt, os, triple } from --target
-- (docs/toolchain_free_build.md). --target accepts an ARCH ("x86_64" /
-- "aarch64", native OS) or a full zig cross triple "<arch>-<os>-<abi>"
-- (e.g. x86_64-linux-gnu, aarch64-macos). triple is nil for a native build.
local function target_spec(opts)
    local pn = tool.platform_name() or ""
    local nat_fmt = (pn:sub(1, 6) == "darwin") and "macho" or "elf"
    local nat_arch = (pn:find("aarch64") or pn:find("arm64")) and "aarch64" or "x86_64"
    local nat_os = (nat_fmt == "macho") and "macos" or "linux"
    local t = opts and opts.target
    if not t or t == "" then
        return { arch = nat_arch, fmt = nat_fmt, os = nat_os, triple = nil }
    end
    if t == "x86_64" or t == "aarch64" or t == "arm64" then
        local a = (t == "arm64") and "aarch64" or t
        local triple = a .. "-" .. (nat_os == "macos" and "macos" or "linux-gnu")
        return { arch = a, fmt = nat_fmt, os = nat_os, triple = triple }
    end
    -- full triple <arch>-<os>[-<abi>]
    local arch = t:match("^([%w_]+)-") or nat_arch
    if arch == "arm64" then arch = "aarch64" end
    -- Validate the arch/os rather than silently defaulting a typo'd triple
    -- (e.g. `amd64-linux` -> arch "amd64" -> emit falls through to x86_64 and
    -- the link fails opaquely). Only the shapes the emitter + a linker support.
    if arch ~= "x86_64" and arch ~= "aarch64" then
        tool.stderr("hull build: unsupported --target arch '" .. arch
            .. "' (expected x86_64 or aarch64, e.g. x86_64-linux-gnu)\n")
        tool.exit(1)
    end
    local osp = t:match("^[%w_]+-([%w_]+)") or nat_os
    if osp ~= "linux" and osp ~= "macos" and osp ~= "darwin" and osp ~= "windows" then
        tool.stderr("hull build: unsupported --target os '" .. osp
            .. "' (expected linux, macos, or windows)\n")
        tool.exit(1)
    end
    local fmt = (osp == "macos" or osp == "darwin") and "macho"
             or (osp == "windows") and "coff" or "elf"
    return { arch = arch, fmt = fmt, os = osp, triple = t }
end

-- (obj_emit format, arch) for the (possibly cross) target.
local function compiler_free_target(opts)
    local s = target_spec(opts)
    return s.fmt, s.arch
end

local function generate_app_registry(app_dir, files)
    local parts = {}
    local entries = {}   -- { name = <raw entry name>, line = <C initializer> }
    -- Numbered, not derived from the name: "a-b" and "a_b" (or "a.b") made
    -- the same identifier, and the build failed to compile.
    local nvar = 0
    local function next_var(prefix)
        nvar = nvar + 1
        return prefix .. "e" .. nvar
    end

    parts[#parts + 1] = "/* Auto-generated unified app registry by hull build - do not edit */"
    parts[#parts + 1] = ""

    -- Helper to embed bytes and add an entry
    local function add_data(data, entry_name, var_prefix)
        local varname = next_var(var_prefix)

        parts[#parts + 1] = xxd_data(varname, data)
        parts[#parts + 1] = ""

        entries[#entries + 1] = { name = entry_name, line = string.format(
            '    { "%s", %s, sizeof(%s) },', c_string_escape(entry_name), varname, varname) }
    end

    -- Helper to embed a file and add an entry
    local function add_file(path, entry_name, var_prefix)
        local data = read_file(path)
        if not data then
            tool.stderr("hull build: cannot read " .. esc(path) .. "\n")
            tool.exit(1)
        end
        add_data(data, entry_name, var_prefix)
    end

    -- The pipeline's generated files, in place of the ones they shadow.
    for _, g in ipairs(files.generated or {}) do
        add_data(g.bytes, g.entry_name, "gen_")
    end

    -- Lua modules: "./path" (no .lua extension)
    for _, path in ipairs(files.lua or {}) do
        local rel = path:sub(#app_dir + 2)
        add_file(path, "./" .. rel:gsub("%.lua$", ""), "app_")
    end

    -- JS modules: "./path.js" (keep extension)
    for _, path in ipairs(files.js or {}) do
        local rel = path:sub(#app_dir + 2)
        add_file(path, "./" .. rel, "app_js_")
    end

    -- JSON data: "./path.json" (keep extension)
    for _, path in ipairs(files.json or {}) do
        local rel = path:sub(#app_dir + 2)
        add_file(path, "./" .. rel, "app_")
    end

    -- Templates: "templates/path" (relative from app_dir)
    for _, path in ipairs(files.html or {}) do
        local rel = path:sub(#app_dir + 2) -- e.g. "templates/base.html"
        add_file(path, rel, "tpl_")
    end

    -- Static files: "static/path" (relative from app_dir)
    for _, path in ipairs(files.static or {}) do
        local rel = path:sub(#app_dir + 2) -- e.g. "static/style.css"
        add_file(path, rel, "static_")
    end

    -- Migrations: "migrations/path" (relative from app_dir)
    for _, path in ipairs(files.sql or {}) do
        local rel = path:sub(#app_dir + 2) -- e.g. "migrations/001_init.sql"
        add_file(path, rel, "migration_")
    end

    -- Compute modules: "compute/path" (relative from app_dir)
    for _, path in ipairs(files.compute or {}) do
        local rel = path:sub(#app_dir + 2) -- e.g. "compute/score.wasm"
        add_file(path, rel, "compute_")
    end

    -- WGSL shaders: "shaders/name.wgsl" (relative from app_dir)
    for _, path in ipairs(files.shaders or {}) do
        local rel = path:sub(#app_dir + 2) -- e.g. "shaders/score.wgsl"
        add_file(path, rel, "shader_")
    end

    -- AOT-compiled compute modules (generated in tmpdir, explicit entry names).
    -- By the time we reach this loop the AOT loop above has either compiled
    -- via wamrc or populated `item.path` from a warm cache hit; in BOTH cases
    -- the file is supposed to exist. A nil read here means the build pipeline
    -- silently lost an artifact (truncated cache hit, race with cleanup, etc.)
    -- - silently omitting the AOT entry from the embedded registry would
    -- produce a binary that boots fine but quietly falls back to the WASM
    -- interpreter for that module. Better to fail the build loudly.
    for _, item in ipairs(files.compute_aot or {}) do
        local data = read_file(item.path)
        if not data then
            error(string.format(
                "hull build: AOT artifact missing or unreadable: %s (entry %s). "
                .. "This indicates a corrupted cache hit or a tmpdir race. "
                .. "Re-run with --no-cache to bypass the AOT cache, or run "
                .. "`hull cache verify --kind=compute-aot --repair` to clear "
                .. "the corrupt entry.",
                item.path, item.entry_name))
        end
        local varname = next_var("aot_")
        parts[#parts + 1] = xxd_data(varname, data)
        parts[#parts + 1] = ""
        entries[#entries + 1] = { name = item.entry_name, line = string.format(
            '    { "%s", %s, sizeof(%s) },', c_string_escape(item.entry_name), varname, varname) }
    end

    -- Two files must not embed under one name: "x.json.lua" and "x.json"
    -- both became "./x.json", and the binary search then served whichever
    -- it landed on (and the signature check could pass for the other).
    local seen_names = {}
    for _, e in ipairs(entries) do
        if seen_names[e.name] then
            tool.stderr("hull build: two files embed under the same name '"
                        .. esc(e.name) .. "' (rename one, e.g. x.json.lua vs x.json)\n")
            tool.exit(1)
        end
        seen_names[e.name] = true
    end

    -- Sort by the RAW entry name for HlVfs's binary search (byte order, as
    -- strcmp). Sorting the escaped C literal put names with escaped bytes
    -- out of order, and the lookup then missed them.
    table.sort(entries, function(a, b) return a.name < b.name end)

    parts[#parts + 1] = '#include "entry.h"'
    parts[#parts + 1] = "const HlEntry hl_app_entries[] = {"
    for _, e in ipairs(entries) do
        parts[#parts + 1] = e.line
    end
    parts[#parts + 1] = "    { 0, 0, 0 }"
    parts[#parts + 1] = "};"

    return table.concat(parts, "\n")
end

-- Execute the app entry to capture its manifest table (or nil). Lua entry
-- runs in this same VM; JS entry runs in a transient HlJS via
-- tool.extract_manifest_js and the JSON result is decoded into the same
-- shape app.get_manifest() returns. Used by sign_app (to persist the
-- resolved module set) and by main (to validate --flavor before building).
-- Memoized per app_dir: running app.lua calls app.manifest(), which is guarded
-- "can only be called once" per tool VM, so a SECOND extraction of the same app
-- fails and returns nil. Several build phases need the manifest (feature
-- inference, --flavor=auto, flavor validation, package.sig), so cache the first
-- result and hand it back on subsequent calls without re-running the entry. The
-- entry (nil-safe) is wrapped so a cached "no manifest" is distinct from
-- "not yet extracted".
-- Manifest extraction lives in hull.feature_compose (shared with eject +
-- plan_mandatory, with the run-app-once cache). Thin local alias keeps the
-- call sites below readable.
local extract_app_manifest = fcompose.extract_manifest

-- On a signing failure, clean up the build tmpdir and remove the already-linked
-- but unsigned output binary, so a failed `hull build --sign` never leaves an
-- unsigned binary in place (nor a stray tmpdir). tmpdir/output are nil-safe.
local function sign_fail(msg, tmpdir, output)
    tool.stderr(msg)
    if tmpdir then tool.rmdir(tmpdir) end
    if output then tool.remove_file(output) end
    tool.exit(1)
end

-- Composed features (--with) as a plain array, for tool.modules_resolve's 3rd
-- arg: admits the build caps those features supply (e.g. gpu -> hull/gpu) so
-- the base build-tool resolver accepts modules the feature fills in the app.
local function with_feature_list(opts)
    local t = {}
    if opts.with then for f in pairs(opts.with) do t[#t + 1] = f end end
    return t
end

local function sign_app(app_dir, key_file, sign_ctx, files, tmpdir, output)
    local key_data = read_file(key_file)
    if not key_data then
        sign_fail("hull build: cannot read key file: " .. key_file .. "\n", tmpdir, output)
    end
    local sk_hex = key_data:match("^(%x+)")
    if not sk_hex or #sk_hex ~= 128 then
        sign_fail("hull build: invalid key file format\n", tmpdir, output)
    end

    -- The public key is the secret key's second half (an Ed25519 secret key
    -- is seed || public key). It used to be read from key_file with ".key"
    -- swapped for ".pub" - and for a key path not ending in ".key" that was
    -- the key file itself, publishing the SECRET key in package.sig.
    local pk_hex = sk_hex:sub(65, 128):lower()

    -- Compute file hashes (all embedded file types)
    local file_hashes = {}
    local all_lists = {
        files.js or {},
        files.json or {},
        files.lua or {},
        files.migrations or {},
        files.static or {},
        files.templates or {},
        -- Compute modules and shaders run too: unsigned, a tampered
        -- compute/*.wasm still verified VALID.
        files.compute or {},
        files.shaders or {},
    }
    for _, list in ipairs(all_lists) do
        for _, path in ipairs(list) do
            local data = read_file(path)
            local rel = path:sub(#app_dir + 2)
            file_hashes[rel] = hex.encode(crypto.sha256(data))
        end
    end
    -- AOT artifacts are native code, made in the build's tmpdir: signed
    -- under their embedded entry name (the verifiers skip one that is not
    -- on disk, as a build artifact never is beside the source).
    for _, item in ipairs(files.compute_aot or {}) do
        local data = read_file(item.path)
        if not data then
            sign_fail("hull build: cannot read AOT artifact " .. item.path .. "\n",
                      tmpdir, output)
        end
        file_hashes[item.entry_name] = hex.encode(crypto.sha256(data))
    end
    -- The pipeline's generated files are signed as embedded (their own
    -- bytes, under the name of the file they shadow), with their provenance:
    -- the plugin and action key that made each, and the hash of the source
    -- file of that name, which a check of the source tree compares instead
    -- (docs/dev_pipeline_generations_design.md §6).
    local generated = nil
    for _, g in ipairs(files.generated or {}) do
        file_hashes[g.name] = hex.encode(crypto.sha256(g.bytes))
        generated = generated or {}
        generated[g.name] = { key = g.origin.key, plugin = g.origin.plugin, source = g.source }
    end

    -- Capture the app's manifest (shared with main's --flavor validation).
    local manifest = extract_app_manifest(app_dir)

    -- Resolve the manifest's modules block against the canonical registry.
    -- The result is the full set of admitted modules (declared + intrinsic
    -- core), persisted into package.sig as `modules_resolved`. Auditors can
    -- then read the bundle and see exactly which first-party module surface
    -- the app shipped with, without executing any code. The signature covers
    -- this field, so tampering invalidates the package.
    local modules_resolved = nil
    if manifest then
        local r = tool.modules_resolve(manifest, sign_ctx.flavor, sign_ctx.features)
        if r.ok then
            modules_resolved = r.modules
        else
            -- Not a warning: signed without modules_resolved, the package
            -- skipped --verify-sig's run-time module-set check altogether.
            sign_fail("hull build: --sign: module resolver failed: "
                      .. tostring(r.error) .. "\n", tmpdir, output)
        end
    end

    -- Read platform.sig (required for --sign)
    local platform = nil
    if sign_ctx.platform_sig_path then
        local psig_data = read_file(sign_ctx.platform_sig_path)
        if psig_data then
            platform = json.decode(psig_data)
        end
    end
    if not platform then
        -- Through sign_fail, as every other --sign failure: a bare exit left
        -- the unsigned binary at the output path (audit 19).
        sign_fail("hull build: cannot read platform.sig (required for --sign)\n"
                  .. "hint: run `hull sign-platform <key>` first\n", tmpdir, output)
    end

    -- ── v0.1.3: embed the gethull-signed platform manifest blob ──
    -- The existing `platform` table from platform.sig is the
    -- developer's local-signing layer (kept for backward compat +
    -- fork-deployable setups). The new `gethull` sub-table is the
    -- release-side signed manifest from the hull binary that's doing
    -- the build. Runtime --verify-sig (C4) will validate the
    -- gethull.signature against HL_PLATFORM_PUBKEY_HEX.
    --
    -- Absent when --no-verify-platform was passed AND this hull has
    -- no embedded blob (purely local dev). Empty arch_hashes when
    -- --no-verify-platform was passed but a blob exists (the manifest
    -- + signature get inherited from the building hull but no per-arch
    -- cross-check was performed).
    -- Only with the cross-check's per-arch hashes: without them the block
    -- bound nothing (the building hull's manifest + signature, verbatim),
    -- yet runtime --verify-sig accepted it. Omitted, runtime verify rejects
    -- the app unless --no-verify-platform is passed there too - what the
    -- build's own warning says.
    if sign_ctx.platform_sig_blob and sign_ctx.platform_arch_hashes and
       next(sign_ctx.platform_arch_hashes) ~= nil then
        platform.gethull = {
            manifest  = sign_ctx.platform_sig_blob.manifest,
            signature = sign_ctx.platform_sig_blob.signature,
            arch_hashes = sign_ctx.platform_arch_hashes or {},
        }

        -- Composed-feature attestation (issue #114, docs/composed_feature_signing.md).
        -- Every archive composed into this app above is recorded here so runtime
        -- --verify-sig can prove each one is a genuine gethull.dev artefact, not just
        -- the base platform lib. Two trust domains:
        --   platform_domain: archives that ship INSIDE hull (runtime / http core /
        --     web bindings / tui bridge). Re-attested by the SAME platform-key
        --     manifest that covers the base lib, so the runtime cross-checks each
        --     recorded hash against gethull.manifest under HL_PLATFORM_PUBKEY_HEX.
        --   release_domain: externally-installed --with/--flavor libs, whose trust
        --     anchor is the release-key hull.sha256 (already re-verified at compose).
        --     Recorded for provenance; covered by the developer app-signature.
        --   local_build: --with archives built from source beside this hull -
        --     under their local name, with no release provenance claimed (they
        --     were recorded under the release asset name, as if downloaded).
        local plat_assets, rel_assets, local_assets = {}, {}, {}
        for _, a in ipairs(sign_ctx.composed_assets or {}) do
            local entry = { name = a.name, sha256 = a.sha256 }
            if a.domain == "release" then
                rel_assets[#rel_assets + 1] = entry
            elseif a.domain == "local" then
                local_assets[#local_assets + 1] = entry
            else
                plat_assets[#plat_assets + 1] = entry
            end
        end
        if #plat_assets > 0 or #rel_assets > 0 or #local_assets > 0 then
            platform.gethull.composed = {
                platform_domain = {
                    manifest  = sign_ctx.platform_sig_blob.manifest,
                    signature = sign_ctx.platform_sig_blob.signature,
                    assets    = plat_assets,
                },
                release_domain = { assets = rel_assets },
            }
            if #local_assets > 0 then
                platform.gethull.composed.local_build = { assets = local_assets }
            end
        end
    end

    -- Capture compiler version
    local cc_version = tool.compiler and tool.compiler.version() or nil

    -- Build the signed payload (canonical JSON key order). The `manifest`
    -- field captures the app's declarations as written; `modules_resolved`
    -- captures the closure (declared + intrinsics) so the signed surface
    -- is unambiguous even across hull-version upgrades.
    local payload_table = {
        binary_hash = sign_ctx.binary_hash,
        build = {
            cc = tool.compiler and tool.compiler.name() or (sign_ctx.cc or "unknown"),
            cc_version = cc_version,
            flags = "-std=c11 -O2",
        },
        files = file_hashes,
        generated = generated,
        manifest = manifest,
        modules_resolved = modules_resolved,
        platform = platform,
        trampoline_hash = sign_ctx.trampoline_hash,
    }
    local payload = require("hull.app_sig").payload(payload_table)
    local sig_hex = hex.encode(crypto.ed25519_sign(payload, hex.decode(sk_hex)))

    -- Write package.sig
    local sig_table = {
        binary_hash = sign_ctx.binary_hash,
        build = payload_table.build,
        files = file_hashes,
        generated = generated,
        manifest = manifest,
        modules_resolved = modules_resolved,
        platform = platform,
        trampoline_hash = sign_ctx.trampoline_hash,
        signature = sig_hex,
        public_key = pk_hex,
    }

    local pkg_sig = json.encode(sig_table)
    -- A write that fails (unveil, I/O, a package.sig that is a symlink -
    -- tool.write_file does not follow one) left the build "signed" with
    -- exit 0 and whatever package.sig was there before (audit 21).
    if not write_file(app_dir .. "/package.sig", pkg_sig .. "\n") then
        sign_fail("hull build: cannot write " .. app_dir .. "/package.sig\n",
                  tmpdir, output)
    end
    print("wrote " .. app_dir .. "/package.sig")
end

-- compose_features: resolve + compose every feature archive this app needs -
-- the --with backends/tui (via FEATURE_SPECS) plus the auto-composed runtime /
-- http / keel / tls / wasm / sqlite / image archives - into the temp build dir.
-- Extracted verbatim from main() (docs/build_modularization.md).
-- Inputs: opts (mutated - opts.with sqlite auto-compose), tmpdir, platform_lib,
-- is_cosmo, compute_files. Returns the four values the link + sign stages read.
local function compose_features(opts, tmpdir, platform_lib, is_cosmo, compute_files)
    -- ── Compose features (--with / inferred) ──
    -- Composable features (docs/features_and_flavors.md): a large optional
    -- subsystem linked in from a signed feature archive rather than compiled
    -- into the base. Each feature fills a base subsystem's WEAK hook with a
    -- STRONG override -- a generated registry .o that displaces the weak default
    -- -- so the base routes to the feature's backend at runtime. Selected with
    -- --with=<name>. (Manifest inference is deliberately NOT done here:
    -- extract_app_manifest EXECUTES app.lua and re-running it corrupts the sign
    -- flow; a side-effect-free manifest read is a tracked follow-up.)
    -- FEATURE_SPECS (the per-feature compose registry) is required at the top
    -- of this file from hull.feature_specs; that module carries the field docs.
    -- SQLite auto-compose (docs/sqlite_feature.md). SQLite is Hull's
    -- DEFAULT backend, so a DB-using app auto-composes libhull_feature-sqlite.a
    -- -- but ONLY when the target base is SQLite-less. A stock base carries the
    -- SQLite backend in-lib; composing it there would double-define the backend,
    -- so we gate on the base NOT already providing hl_db_backend_sqlite. Net:
    -- a no-op on a stock (SQLite-full) base -> byte-identical; on a
    -- HL_SQLITE_FEATURE=1 base a DB app composes SQLite and a DB-free app drops
    -- it. Inferred (not a hand-typed --with=sqlite), like hull/tui.
    if not (opts.with and opts.with.sqlite) then
        local mf = extract_app_manifest(opts.app_dir)
        local needs_sqlite = false
        if mf then
            local r = tool.modules_resolve(mf, opts.flavor, with_feature_list(opts))
            if r.ok and r.needs_sqlite then needs_sqlite = true end
        end
        if needs_sqlite then
            -- Probe the resolved base: a stock base defines hl_db_backend_sqlite,
            -- a SQLite-less (HL_SQLITE_FEATURE=1) base does not. nm may be absent
            -- (or the base unreadable); default to "has sqlite" so we never
            -- wrongly compose onto a SQLite-full base.
            --
            -- MUST mirror fcompose.plan_mandatory's base_lacks() musl short-circuit:
            -- the musl base is always the SLIM base (build_musl_platform.sh runs
            -- `make platform`, which is SQLite-less), and a cross-libc `nm` (a
            -- macOS host reading a Linux/musl ELF archive) is unreliable - it can
            -- return nil/empty and leave base_has_sqlite=true. Without this guard
            -- the per-runtime udf BRIDGE (composed via base_lacks, which DOES
            -- special-case musl) would compose while the ENGINE here would not,
            -- and the app link fails on unresolved sqlite3_*/hl_db_backend_sqlite.
            local base_has_sqlite = true
            if opts.musl_dir then
                base_has_sqlite = false
            else
                local nm_out = tool.spawn_read({ "nm", platform_lib })
                if nm_out and not nm_out:find("hl_db_backend_sqlite", 1, true) then
                    base_has_sqlite = false
                end
            end
            if not base_has_sqlite then
                opts.with = opts.with or {}
                opts.with.sqlite = true
                opts.with_inferred = opts.with_inferred or {}
                opts.with_inferred.sqlite = true
                print("hull build: composing feature 'sqlite' "
                      .. "(SQLite-less base + app uses db)")
            end
        end
    end

    local features_needed = {}
    if opts.with then for f in pairs(opts.with) do features_needed[f] = true end end
    local feature_objs = {}
    local feature_libs = {}
    -- Composed-feature signature attestation (issue #114). Each composed archive
    -- is recorded as { name, sha256, domain } so sign_app can write the
    -- package.sig.gethull.composed block. `domain = "platform"` = an archive that
    -- ships INSIDE hull (runtime / http / web bindings / tui bridge), attested by
    -- the platform-key manifest; `domain = "release"` = an externally-installed
    -- --with / --flavor lib, attested by the release-key hull.sha256. The `name`
    -- must match that manifest's name column. See docs/composed_feature_signing.md.
    local composed_assets = {}
    local function record_composed(name, path, domain)
        -- Only a --sign build writes the attestation; a plain `hull build`
        -- discards composed_assets, so skip the (up to ~127 MB) hash entirely.
        if not opts.sign then return end
        -- Fail CLOSED. A malformed name would record an asset the runtime §5c
        -- can never find in the signed manifest (a signed app that refuses to
        -- boot), and an unhashable archive would silently drop out of the
        -- attestation. Both are build-integrity failures, not to be papered over.
        if type(name) ~= "string" or name == "" or name:find("..", 1, true) then
            tool.stderr("hull build: internal error: malformed composed-asset "
                        .. "name '" .. tostring(name) .. "'\n")
            tool.rmdir(tmpdir); tool.exit(1)
        end
        -- Stream-hash the archive in C (tool.sha256_file) rather than
        -- read_file + crypto.sha256: a --with feature archive can be huge
        -- (~127 MB DuckDB, the wgpu GPU lib) and slurping it into a Lua
        -- string blows the tool VM's 64 MB sandbox allocator.
        local sha = tool.sha256_file(path)
        if not sha then
            tool.stderr("hull build: cannot hash composed archive '" .. path
                        .. "' for signing (" .. name .. ")\n")
            tool.rmdir(tmpdir); tool.exit(1)
        end
        composed_assets[#composed_assets + 1] =
            { name = name, sha256 = sha, domain = domain }
    end
    -- A DB wire feature (postgres/mysql) references base symbols (crypto,
    -- tls_client) that a DB-only app doesn't otherwise pull, so on GNU ld the
    -- platform lib + feature archive must be wrapped in --start-group. Set by
    -- any composed feature with `base_group = true`.
    local needs_base_group = false
    if next(features_needed) then
        local plat = tool.platform_name and tool.platform_name() or nil
        local hull_dir = ""
        if __hull_exe then hull_dir = __hull_exe:match("(.*[/\\])") or "" end

        -- Pass 1: validate + resolve each feature's archive, collect its link
        -- libs, and group backends by the base hook they fill (one hook per
        -- subsystem kind; multiple same-kind features share one hook + array).
        local by_hook = {}       -- hook -> { type = <ctype>, backends = { sym... } }
        local needs_cxx = false
        for fname in pairs(features_needed) do
            local spec = FEATURE_SPECS[fname]
            if not spec then
                tool.stderr("hull build: --with=" .. fname .. ": unknown feature\n")
                tool.rmdir(tmpdir); tool.exit(1)
            end
            if is_cosmo then
                tool.stderr("hull build: the '" .. fname .. "' feature is native-only "
                            .. "(not available for cosmo builds)\n")
                tool.rmdir(tmpdir); tool.exit(1)
            end
            if spec.cxx then needs_cxx = true end
            if spec.base_group then needs_base_group = true end

            -- Resolve libhull_feature-<name>.a via the shared ladder: local
            -- build dirs (`make feature-<name>`), then the signed feature cache
            -- (`hull feature install`, re-verified fail-closed against the
            -- embedded release pubkey).
            local libname = "libhull_feature-" .. fname .. ".a"
            local asset = plat and ("libhull_feature-" .. fname .. "-" .. plat .. ".a") or nil
            local lib, from
            if fname == "sqlite" then
                -- The SQLite engine ships EMBEDDED in an
                -- HL_APP_BASE_SQLITELESS hull, so resolve it embedded-first (like
                -- the wasm core). Falls back to the local build dir / installed
                -- feature cache on a pre-Phase-D hull.
                lib, from = fcompose.resolve_sqlite_lib(tmpdir,
                                                        { hull_dir = hull_dir, plat = plat })
            else
                lib, from = fcompose.resolve_lib(libname, asset,
                                                 { hull_dir = hull_dir, plat = plat })
            end
            if not lib then
                if from == "cache-verify-failed" then
                    tool.stderr("hull build: cached " .. fname .. " feature lib could not "
                        .. "be re-verified; run `hull feature install " .. fname .. "` again\n")
                elseif opts.with_inferred and opts.with_inferred[fname] then
                    -- Auto-inferred from a manifest declaration (e.g. hull/tui):
                    -- frame the error around what the app requires, not a --with
                    -- flag the user never typed.
                    tool.stderr("hull build: this app declares hull/" .. fname
                                .. " but the '" .. fname .. "' feature is not installed\n")
                    tool.stderr("hint: `hull feature install " .. fname .. "` "
                                .. "(the app's manifest requires it), "
                                .. "or build from source: `make feature-" .. fname .. "`\n")
                else
                    tool.stderr("hull build: the '" .. fname .. "' feature lib was not found "
                                .. "(locally or in ~/.hull/feature)\n")
                    tool.stderr("hint: `hull feature install " .. fname .. "`, "
                                .. "or build from source: `make feature-" .. fname .. "`\n")
                end
                tool.rmdir(tmpdir); tool.exit(1)
            end
            local from_cache = (from == "cache")
            local dest = tmpdir .. "/" .. libname
            -- An embedded-resolved engine (resolve_sqlite_lib extracts
            -- straight into tmpdir) is already at `dest`; copying a file onto
            -- itself truncates it to 0 bytes, so guard like the wasm compose.
            if lib ~= dest then tool.copy(lib, dest) end
            -- The copy is what links and what is recorded: verify IT. The
            -- cached original was verified on resolve, then copied - and
            -- could be swapped in between.
            if from_cache and tool.platform_verify and tool.feature_cache_dir then
                local fc = tool.feature_cache_dir()
                if not (fc and asset and tool.platform_verify(fc, asset, dest)) then
                    tool.stderr("hull build: the '" .. fname .. "' feature lib changed "
                                .. "after verification; run `hull feature install "
                                .. fname .. "` again\n")
                    tool.rmdir(tmpdir); tool.exit(1)
                end
            end
            -- Attestation domain (docs/composed_feature_signing.md): an archive
            -- resolved EMBEDDED (the SQLite engine on an
            -- HL_APP_BASE_SQLITELESS hull) ships INSIDE hull, so it is attested by
            -- the platform-key manifest (§5c FATAL) under the embedded-asset name
            -- `libhull_feature-<n>.<arch>.a`, exactly like the runtime/wasm cores.
            -- An externally-installed feature keeps the release domain + its
            -- release-asset name `libhull_feature-<n>-<arch>.a`.
            if from == "embedded" then
                record_composed("libhull_feature-" .. fname .. "."
                                .. (plat or "") .. ".a", dest, "platform")
            elseif from == "local" then
                record_composed(libname, dest, "local")
            else
                record_composed(asset or libname, dest, "release")
            end
            local is_darwin = target_spec(opts).fmt == "macho"  -- target, not host (#4c)

            if spec.whole_archive then
                -- Force-load the whole archive: its strong overrides of the
                -- base weak hooks are spread across several object files with no
                -- single backend symbol to anchor a selective pull.
                for _, f in ipairs(fcompose.whole_archive_flags(dest, is_darwin)) do
                    feature_libs[#feature_libs + 1] = f
                end
                -- tui (issue #114): the cap core above is runtime-agnostic;
                -- the per-runtime bridge (register_lua/_js strong override) lives in
                -- its own archive so the WRONG runtime's bridge is never pulled onto
                -- a single-runtime base. Compose the APP's runtime bridge too
                -- (embedded in hull, resolved embedded-first). Its refs to the
                -- runtime resolve because the runtime archive is composed alongside.
                if fname == "tui" and not is_cosmo then
                    local app_rt = fcompose.detect_app_rt(opts.app_dir)
                    if app_rt then
                        local tb, tfrom = fcompose.resolve_tui_rt_lib(app_rt, tmpdir,
                                          { hull_dir = hull_dir, plat = plat })
                        if not tb then
                            tool.stderr("hull build: the tui bridge for '" .. app_rt
                                .. "' (libhull_feature-tui-" .. app_rt .. ".a) was not found "
                                .. (tfrom == "cache-verify-failed"
                                    and "(cache re-verify failed)\n"
                                    or  "(normally embedded in hull)\n"))
                            tool.rmdir(tmpdir); tool.exit(1)
                        end
                        local tdest = tmpdir .. "/libhull_feature-tui-" .. app_rt .. ".a"
                        if tb ~= tdest then tool.copy(tb, tdest) end
                        -- The per-runtime tui bridge ships INSIDE hull -> platform domain.
                        record_composed("libhull_feature-tui-" .. app_rt .. "."
                                        .. (plat or "") .. ".a", tdest, "platform")
                        for _, f in ipairs(fcompose.whole_archive_flags(tdest, is_darwin)) do
                            feature_libs[#feature_libs + 1] = f
                        end
                        print("hull build: composed tui bridge '" .. app_rt .. "'")
                    end
                end
            else
                -- Backend feature: linked plainly; the generated registry's
                -- extern-&backend reference pulls the backend object.
                feature_libs[#feature_libs + 1] = dest
                by_hook[spec.hook] = by_hook[spec.hook] or { type = spec.type, backends = {} }
                local g = by_hook[spec.hook]
                g.backends[#g.backends + 1] = spec.backend
            end

            -- Per-feature link libs (C++ runtime / native frameworks / -lvulkan).
            local platlibs = is_darwin and (spec.libs.darwin or {})
                                        or  (spec.libs.other or {})
            for _, l in ipairs(platlibs) do feature_libs[#feature_libs + 1] = l end

            print("hull build: composed feature '" .. fname .. "'"
                  .. (from == "embedded" and " (embedded)"
                      or from_cache and " (~/.hull/feature)" or " (local)"))
        end

        -- A C++ feature archive cannot be linked by the embedded TinyCC (it links
        -- no C++ runtime and does not run the archive's static initializers, so a
        -- tcc-linked binary crashes at first use). Require a system compiler.
        if needs_cxx and tool.compiler.name() == "tcc" then
            tool.stderr("hull build: a composable C++ feature cannot be linked by "
                        .. "the embedded TinyCC.\n")
            tool.stderr("hint: build with a system compiler, e.g. "
                        .. "`hull build --compiler=system --with=<name>`\n")
            tool.rmdir(tmpdir); tool.exit(1)
        end

        -- Generate ONE registry filling each aggregating base hook with the
        -- STRONG override returning that kind's composed backends. Only backend
        -- features populate `by_hook`; a compose of only whole_archive features
        -- (e.g. --with=tui alone) needs no registry (its strong overrides come
        -- straight from the force-loaded archive). Self-contained (no <stddef.h>:
        -- these files compile with a bare include path; size_t comes from the
        -- compiler builtin, ABI-exact under tcc/gcc/clang).
        if next(by_hook) then
            local reg = {
                "/* Auto-generated by hull build - do not edit. */",
                "typedef __SIZE_TYPE__ size_t;",
            }
            for hook, g in pairs(by_hook) do
                reg[#reg + 1] = "typedef struct " .. g.type .. " " .. g.type .. ";"
                local addrs = {}
                for i, b in ipairs(g.backends) do
                    reg[#reg + 1] = "extern const " .. g.type .. " " .. b .. ";"
                    addrs[i] = "&" .. b
                end
                local arr = "HL_FEAT_" .. hook
                reg[#reg + 1] = "static const " .. g.type .. " *const " .. arr
                                .. "[] = { " .. table.concat(addrs, ", ") .. " };"
                reg[#reg + 1] = "const " .. g.type .. " *const *" .. hook .. "(size_t *count) {"
                reg[#reg + 1] = "    if (count) *count = " .. #g.backends .. ";"
                reg[#reg + 1] = "    return " .. arr .. ";"
                reg[#reg + 1] = "}"
            end
            reg[#reg + 1] = ""
            write_file(tmpdir .. "/feature_registry.c", table.concat(reg, "\n"))
            if not tool.compiler.compile(tmpdir .. "/feature_registry.c",
                                         tmpdir .. "/feature_registry.o", nil) then
                tool.stderr("hull build: compilation failed (feature_registry.c)\n")
                tool.rmdir(tmpdir); tool.exit(1)
            end
            feature_objs[#feature_objs + 1] = tmpdir .. "/feature_registry.o"
        end
    end

    -- Every produced app needs STRONG hl_stdlib_feature_entries() +
    -- hl_runtime_feature_factories() for its one runtime (see
    -- fcompose.gen_app_registry_c for the full why). The base defaults are weak
    -- and win first from the archive, leaving the app with an empty stdlib and
    -- no runtime; this generated object overrides both. The registry codegen +
    -- the archive-resolution ladder + the whole-archive link fragment are shared
    -- with `hull eject` via hull.feature_compose so the two paths cannot drift.
    do
        local app_rt = fcompose.detect_app_rt(opts.app_dir)
        -- Cosmo has a DUAL base (both runtimes + the toolchain registry embedded
        -- in the fat APE); a cosmo app must NOT get an app_feature_registry (it
        -- would duplicate the base's strong hooks) and does not compose a runtime
        -- archive (features are native-only). Native has a runtime-less base and
        -- composes exactly one runtime here.
        if app_rt and not is_cosmo then
            -- The per-runtime feature registry is invariant code (depends only
            -- on app_rt), so --no-compiler extracts a pre-compiled bundled copy
            -- instead of compiling gen_app_registry_c. Keep the generated .c on
            -- disk either way for provenance / debugging.
            write_file(tmpdir .. "/app_feature_registry.c",
                       fcompose.gen_app_registry_c(app_rt))
            if opts.musl_dir then
                -- Cross-target (audit #4c): the bundled app_feature_registry.o is
                -- host-arch; compile the (self-contained, no-libc-headers)
                -- generated registry FOR the target with zig, exactly like
                -- app_main.o. These are the only two link objects obj_emit can't
                -- produce (compiled C, not an emitted data table).
                local zig = tool.find_tool and tool.find_tool("zig")
                if not zig or zig == "" then
                    tool.stderr("hull build: --target=" .. opts.target
                        .. " needs zig to compile app_feature_registry.o.\n"
                        .. "hint: `hull tools install zig`\n")
                    tool.rmdir(tmpdir); tool.exit(1)
                end
                local triple = target_spec(opts).triple
                local zcache = { ZIG_GLOBAL_CACHE_DIR = tmpdir .. "/zig-cache",
                                 ZIG_LOCAL_CACHE_DIR = tmpdir .. "/zig-cache" }
                local fr_argv = { zig, "cc", "--target=" .. triple, "-O2" }
                local cfp = cf_protection_flag(target_spec(opts))
                if cfp then fr_argv[#fr_argv + 1] = cfp end
                for _, x in ipairs({ "-c", tmpdir .. "/app_feature_registry.c",
                                     "-o", tmpdir .. "/app_feature_registry.o" }) do
                    fr_argv[#fr_argv + 1] = x
                end
                local ok_fr = tool.spawn(fr_argv, zcache)
                if not ok_fr then
                    tool.stderr("hull build: failed to cross-compile "
                        .. "app_feature_registry.o for " .. triple .. " with zig\n")
                    tool.rmdir(tmpdir); tool.exit(1)
                end
            elseif opts.no_compiler then
                local afr = tool.bundled_object("app_feature_registry_" .. app_rt)
                if not afr then
                    tool.stderr("hull build --no-compiler: no bundled app_feature_registry for runtime '"
                                .. app_rt .. "'\n")
                    tool.rmdir(tmpdir); tool.exit(1)
                end
                write_file(tmpdir .. "/app_feature_registry.o", afr)
            elseif not tool.compiler.compile(tmpdir .. "/app_feature_registry.c",
                                             tmpdir .. "/app_feature_registry.o", nil) then
                tool.stderr("hull build: compilation failed (app_feature_registry.c)\n")
                tool.rmdir(tmpdir); tool.exit(1)
            end
            feature_objs[#feature_objs + 1] = tmpdir .. "/app_feature_registry.o"

            -- Compose the mandatory auto-composed archives the app needs (runtime
            -- + http/wasm/sqlite-rt/image/tls/keel). The ORDERED plan is shared
            -- with `hull eject` via fcompose.plan_mandatory so the two paths
            -- cannot drift (build once composed all 8 while eject composed only
            -- runtime+http). Each archive is whole-archived; runtime/tls/keel
            -- additionally need the GNU-ld --start-group with the base lib. The
            -- record_composed names + order are byte-identical to the previous
            -- hand-rolled blocks (verified by e2e_composed_sig).
            local rt_plat = tool.platform_name and tool.platform_name() or nil
            local rt_hull_dir = ""
            if __hull_exe then rt_hull_dir = __hull_exe:match("(.*[/\\])") or "" end
            -- Target format, not host: a musl cross FROM macOS whole-archives
            -- ELF (--whole-archive), not Mach-O (-force_load). Audit #4c.
            local is_darwin = target_spec(opts).fmt == "macho"

            local plan = fcompose.plan_mandatory({
                app_dir = opts.app_dir, app_rt = app_rt, tmpdir = tmpdir,
                hull_dir = rt_hull_dir, plat = rt_plat, platform_lib = platform_lib,
                musl_dir = opts.musl_dir,
                musl_verify = opts.verify_platform ~= false,
                compute_count = #compute_files, with = opts.with, flavor = opts.flavor,
                with_list = with_feature_list(opts),
                on_fail = function(msg)
                    tool.stderr(msg); tool.rmdir(tmpdir); tool.exit(1)
                end,
            })
            for _, d in ipairs(plan.list) do
                local dest = tmpdir .. "/" .. d.lib
                if d.path ~= dest then tool.copy(d.path, dest) end
                record_composed(d.record_name, dest, d.domain or "platform")
                if d.sets_base_group then needs_base_group = true end
                for _, f in ipairs(fcompose.whole_archive_flags(dest, is_darwin)) do
                    feature_libs[#feature_libs + 1] = f
                end
                print("hull build: composed " .. d.label)
            end
            -- Skip notes for the dropped subsystems (grepped by the wasm/tui
            -- feature e2es as over-compose regression guards).
            if not plan.needs_wasm then
                print("hull build: compute-free app (no hull/compute, no "
                    .. "compute/*.wasm) - skipped the WASM feature (~256 KB smaller)")
            end
            if not plan.needs_http then
                print("hull build: HTTP-free app (app.main, no HTTP modules) - "
                    .. "skipped http core + web bindings")
            end
        end

        if app_rt and is_cosmo then
            -- Cosmo composes no runtime archive (features are native-only) and
            -- gets its runtime factory from the fat base's strong
            -- hl_runtime_feature_factories() (which IS pulled). But the base's
            -- strong hl_stdlib_feature_entries() lives in
            -- stdlib_toolchain_registry.o - an archive member SHADOWED by the
            -- weak default in the always-pulled stdlib_feature.o, so plain
            -- archive resolution never pulls it and the produced APE boots with
            -- an empty runtime VFS ("module not found: hull.json", exit 1). Emit
            -- a STDLIB-ONLY strong override as a regular object: it wins over the
            -- weak default (strong-over-weak, no error) and references the base's
            -- hl_stdlib_<rt>_entries so that registry (hull.json et al.) is
            -- pulled. NOT the factory hook - the base already fills it and a
            -- second strong def would be a multiple-definition link error.
            -- Whole-archiving the base instead is WRONG: it force-pulls the
            -- selectively-linked WASM caps whose worker symbols aren't in the
            -- base, breaking the link.
            local reg_src = fcompose.gen_app_registry_c(app_rt, { factory = false })
            -- Cosmo HTTP-bridge force-link (0.13.1 PR#1). The per-runtime HTTP
            -- bridge (routes.o's hl_<rt>_wire_routes_server, http_register.o's
            -- hl_<rt>_register_http_modules) lives as MEMBERS of the fat cosmo
            -- platform archive, alongside the weak no-op stubs (http_weakstub.o /
            -- http_feature.o). On-demand archive resolution satisfies serve.o's
            -- undefined hl_<rt>_wire_routes_server against the WEAK stub (which
            -- returns -1 and aborts serving) and never pulls the strong member,
            -- so a produced cosmo web app exits without listening. Same
            -- weak-shadow class as the stdlib-registry override above. Fix:
            -- reference the selected runtime's unique bridge anchors (no weak
            -- twin) from this already-kept object so the linker force-pulls the
            -- strong members, overriding the weak stubs. A missing bridge/anchor
            -- is then a hard link error (fail closed). Only the SELECTED
            -- runtime's anchors are referenced (never both; never another
            -- serve.o or the full platform archive). Native is unaffected: it
            -- whole-archives libhull_feature-http-<rt>.a instead.
            -- needs_http: the same resolver signal the native branch composes
            -- on (default true so we never under-compose serving; flipped false
            -- for a pure app.main / compute app).
            local needs_http = true
            do
                -- Extraction drives needs_http (which HTTP bridge to force-link),
                -- i.e. it CONTROLS composition; a genuine failure is fatal.
                local mf = fcompose.extract_manifest_or_fatal(opts.app_dir,
                    "hull build",
                    function(msg)
                        tool.stderr(msg); tool.rmdir(tmpdir); tool.exit(1)
                    end)
                if mf then
                    local r = tool.modules_resolve(mf, opts.flavor,
                                                   with_feature_list(opts))
                    if r and r.ok and r.needs_http ~= nil then
                        needs_http = r.needs_http
                    end
                end
            end
            if needs_http then
                reg_src = reg_src .. string.format([[

/* Cosmo HTTP-bridge force-link (0.13.1 PR#1) - see hull/http_feature.h. */
extern int hl_%s_http_bridge_anchor;
extern int hl_%s_http_register_anchor;
__attribute__((used))
void *const hull_cosmo_http_bridge_force[] = {
    &hl_%s_http_bridge_anchor,
    &hl_%s_http_register_anchor,
};
]], app_rt, app_rt, app_rt, app_rt)
            end
            write_file(tmpdir .. "/app_stdlib_registry.c", reg_src)
            if not tool.compiler.compile(tmpdir .. "/app_stdlib_registry.c",
                                         tmpdir .. "/app_stdlib_registry.o", nil) then
                tool.stderr("hull build: compilation failed (app_stdlib_registry.c)\n")
                tool.rmdir(tmpdir); tool.exit(1)
            end
            feature_objs[#feature_objs + 1] = tmpdir .. "/app_stdlib_registry.o"
        end
    end
    return feature_objs, feature_libs, needs_base_group, composed_assets
end

-- detect_instrumented_platform: is the resolved platform archive built with a
-- sanitizer? (issue #295)
--
-- A `make debug` / `make tsan` / `make msan` tree leaves an INSTRUMENTED
-- libhull_platform.a in build/. `hull build` links the app through the
-- compiler-free emitter (or a plain system `cc`) and passes no -fsanitize=...,
-- so the sanitizer runtime is never linked and the link dies at the very last
-- step on a page of undefined __asan_ / __ubsan_ symbols that names neither the
-- cause nor the fix.
--
-- Only reachable in DEVELOPMENT mode: `platform_dir` is non-nil exactly when
-- the archive came from a local build tree. The archive embedded in a released
-- hull is never instrumented.
--
-- Returns a human-readable sanitizer name, or nil.
local function detect_instrumented_platform(platform_lib, platform_dir)
    if not platform_dir then return nil end

    -- Cheap first: `make debug` records DEBUG := 1 next to the archive. No
    -- subprocess, and it works on hosts where nm is missing entirely (Git Bash
    -- on Windows ships no binutils, for one).
    if file_exists(platform_dir .. ".sanitizer.mk") then
        return "ASan+UBSan, from `make debug` (build/.sanitizer.mk)"
    end

    -- Authoritative: probe the archive itself. This is the ONLY route that
    -- catches `make tsan` / `make msan`, which instrument just as thoroughly
    -- but do not write the stamp (Makefile:3111 writes it for `debug` alone).
    --
    -- nm may be absent, or unable to read a cross-arch archive. On no output we
    -- stay silent rather than guess: a false refusal would block a legitimate
    -- build, and the raw linker error is still there as the fallback. Mirrors
    -- the base_has_sqlite probe's "default to not-composing" caution.
    local nm_out = tool.spawn_read({ "nm", platform_lib })
    if not nm_out then return nil end
    -- Ordered, not a table of pairs: ASan and UBSan co-occur under `make debug`
    -- and the first match is the one reported, so the order is the priority.
    -- Substring match also catches the leading-underscore mangling (___asan_).
    local probes = {
        { "__asan_",  "AddressSanitizer"            },
        { "__ubsan_", "UndefinedBehaviorSanitizer"  },
        { "__tsan_",  "ThreadSanitizer"             },
        { "__msan_",  "MemorySanitizer"             },
    }
    for _, p in ipairs(probes) do
        if nm_out:find(p[1], 1, true) then return p[2] end
    end
    return nil
end

-- prepare_platform: extract the platform library into the temp build dir (from
-- the embedded base, a --flavor asset, or the eject dir) and run the platform-sig
-- cross-check. Extracted from main() (docs/build_modularization.md).
-- Inputs: opts, tmpdir, cc, is_cosmo, flavor_asset. Returns the platform archive
-- path, its dir, and the cross-checked sig blob + per-arch hashes (for signing).
-- tool.platform_sig_get() with the signature's trailing newline (sign-release
-- writes one, and release.yml embeds the file as is) stripped, so package.sig
-- records the bare 128 hex characters.
local function platform_sig_get()
    local blob = tool.platform_sig_get()
    if blob and type(blob.signature) == "string" then
        blob.signature = blob.signature:match("^%s*(.-)%s*$")
    end
    return blob
end

local function prepare_platform(opts, tmpdir, cc, is_cosmo, flavor_asset)
    local platform_extracted = false
    local platform_lib = tmpdir .. "/libhull_platform.a"

    -- Musl cross-target (audit #4c): the base comes from the installed musl
    -- archive set (opts.musl_dir, from `hull tools install platform-musl-<arch>`),
    -- NOT the glibc lib embedded in this hull. platform_sig_blob is left nil so
    -- no gethull/composed block is written: the running (glibc) hull's manifest
    -- can't attest a musl archive it doesn't embed, and the musl base is itself
    -- HL_EMBED_PLATFORM_SIG=0, so §5c is present-gated off in the produced app
    -- (trust comes from the release-signed install + the developer app
    -- signature). The feature archives resolve from the same dir via
    -- feature_compose's ctx.musl_dir.
    if opts.musl_dir then
        local src = opts.musl_dir .. "/libhull_platform.a"
        if not file_exists(src) then
            tool.stderr("hull build: musl platform lib not found at " .. src
                .. "\nhint: re-run `hull tools install platform-musl-"
                .. target_spec(opts).arch .. "`\n")
            tool.rmdir(tmpdir)
            tool.exit(1)
        end
        tool.copy(src, platform_lib)
        -- Re-verify the COPY that will be linked against the signed bundle
        -- (install->build TOCTOU, as for --with archives). A locally built,
        -- unsigned bundle (a source checkout staging its own) has no install
        -- record; --no-verify-platform, the existing opt-out for an unsigned
        -- platform archive, skips the check for it.
        local ok, why = true, nil
        if opts.verify_platform ~= false then
            ok, why = tool.bundle_verify(opts.musl_dir, "libhull_platform.a",
                                         platform_lib)
        end
        if not ok then
            tool.stderr("hull build: " .. src .. " could not be re-verified: "
                .. tostring(why) .. "\nhint: re-run `hull tools install platform-musl-"
                .. target_spec(opts).arch .. "`\n")
            tool.rmdir(tmpdir)
            tool.exit(1)
        end
        return platform_lib, nil, nil, nil
    end

    -- --flavor: link a locally-built non-default platform lib instead of the
    -- embedded (full) one. The flavor lib isn't covered by the signed
    -- platform manifest yet, so the platform-sig cross-check is skipped (MVP;
    -- signed fetch is a follow-on phase).
    if flavor_asset then
        local hull_dir = __hull_exe and (__hull_exe:match("(.*[/\\])") or "") or ""
        -- Only the running hull's own directory: ./build, ../build and ""
        -- (the working directory) let wherever `hull build` was started
        -- supply the platform library that is linked into the app.
        local dirs = { hull_dir ~= "" and hull_dir or nil }
        if is_cosmo then
            -- Dual-arch: <asset>.x86_64-cosmo.a + <asset>.aarch64-cosmo.a,
            -- laid out the way cosmocc's apelink expects (.aarch64/ counterpart).
            -- Search local build dirs, then the ~/.hull/platform cache where
            -- `hull flavor install <flavor>` stores the fetched+verified pair
            -- (as <asset>.x86_64-cosmo.a / <asset>.aarch64-cosmo.a).
            local search = {}
            if hull_dir ~= "" then search[1] = hull_dir end   -- see `dirs` above
            local cache = tool.platform_cache_dir and tool.platform_cache_dir()
            if cache then search[#search + 1] = cache .. "/" end
            local x86, arm, from_cache
            for _, d in ipairs(search) do
                local a = d .. flavor_asset .. ".x86_64-cosmo.a"
                local b = d .. flavor_asset .. ".aarch64-cosmo.a"
                if file_exists(a) and file_exists(b) then
                    x86, arm = a, b
                    from_cache = (cache ~= nil and d == cache .. "/")
                    break
                end
            end
            if not (x86 and arm) then
                tool.stderr("hull build: --flavor=" .. opts.flavor .. ": "
                            .. flavor_asset .. ".{x86_64,aarch64}-cosmo.a not found"
                            .. " (locally or in ~/.hull/platform)\n")
                tool.stderr("hint: `hull flavor install " .. opts.flavor
                            .. "`, or build from source: `make platform-cosmo-"
                            .. opts.flavor .. "`\n")
                tool.rmdir(tmpdir)
                tool.exit(1)
            end
            -- A lib pulled from ~/.hull/platform is re-verified against its
            -- signed manifest (embedded release pubkey) before linking; a
            -- lib the developer built locally is trusted as-is.
            -- Copied first, then the COPIES verified: they are what links.
            tool.copy(x86, platform_lib)
            tool.mkdir(tmpdir .. "/.aarch64")
            tool.copy(arm, tmpdir .. "/.aarch64/libhull_platform.a")
            if from_cache and tool.platform_verify then
                if not (tool.platform_verify(cache, flavor_asset .. ".x86_64-cosmo.a",
                                             platform_lib)
                    and tool.platform_verify(cache, flavor_asset .. ".aarch64-cosmo.a",
                                             tmpdir .. "/.aarch64/libhull_platform.a")) then
                    tool.stderr("hull build: --flavor=" .. opts.flavor
                        .. ": cached cosmo platform lib failed re-verification; "
                        .. "run `hull flavor install " .. opts.flavor .. "` again\n")
                    tool.rmdir(tmpdir)
                    tool.exit(1)
                end
            end
        else
            local cand = {}
            for _, d in ipairs(dirs) do cand[#cand + 1] = d .. flavor_asset .. ".a" end
            -- Cached lib from `hull flavor install <flavor>`: stored
            -- platform-qualified (<asset>-<platform>.a) in ~/.hull/platform.
            local cache = tool.platform_cache_dir and tool.platform_cache_dir()
            local cache_asset, cache_path
            if cache and tool.platform_name then
                cache_asset = flavor_asset .. "-" .. tool.platform_name() .. ".a"
                cache_path = cache .. "/" .. cache_asset
                cand[#cand + 1] = cache_path
            end
            local found = nil
            for _, p in ipairs(cand) do
                if file_exists(p) then found = p; break end
            end
            if not found then
                tool.stderr("hull build: --flavor=" .. opts.flavor
                            .. ": platform lib not found (locally or in ~/.hull/platform)\n")
                tool.stderr("hint: `hull flavor install " .. opts.flavor
                            .. "`, or build from source: `make platform-"
                            .. opts.flavor .. "`\n")
                tool.rmdir(tmpdir)
                tool.exit(1)
            end
            -- Re-verify a cache-sourced lib against its signed manifest before
            -- linking (locally-built libs are trusted as-is).
            tool.copy(found, platform_lib)
            if cache_path and found == cache_path and tool.platform_verify then
                if not tool.platform_verify(cache, cache_asset, platform_lib) then
                    tool.stderr("hull build: --flavor=" .. opts.flavor
                        .. ": cached platform lib failed re-verification; "
                        .. "run `hull flavor install " .. opts.flavor .. "` again\n")
                    tool.rmdir(tmpdir)
                    tool.exit(1)
                end
            end
        end
        platform_extracted = true
        opts.verify_platform = false
    end

    -- Try to find platform library in known locations
    -- 1. Check if build_assets has it embedded (multi-arch cosmo)
    if is_cosmo and tool.platform_archs then
        local archs = tool.platform_archs()
        if archs then
            local ok = tool.extract_platform_cosmo(tmpdir)
            if ok then
                platform_extracted = true
            end
        end
    end

    -- 1b. Single-arch embedded extraction
    if not platform_extracted and tool.extract_platform then
        local ok = tool.extract_platform(tmpdir)
        if ok and file_exists(platform_lib) then
            platform_extracted = true
        end
    end

    -- 2. Check build/ directory (development mode)
    local platform_dir = nil
    if not platform_extracted then
        -- Derive hull binary directory from __hull_exe global
        local hull_dir = ""
        if __hull_exe then
            hull_dir = __hull_exe:match("(.*[/\\])") or ""
        end
        -- The running hull's own directory only (a source build keeps
        -- libhull_platform*.a beside build/hull). ./build and ../build were
        -- relative to wherever `hull build` was started.
        local dev_paths = {}
        if hull_dir ~= "" then dev_paths[1] = hull_dir end

        if is_cosmo then
            -- Look for multi-arch cosmo archives
            for _, d in ipairs(dev_paths) do
                local x86 = d .. "libhull_platform.x86_64-cosmo.a"
                local arm = d .. "libhull_platform.aarch64-cosmo.a"
                if file_exists(x86) and file_exists(arm) then
                    tool.copy(x86, tmpdir .. "/libhull_platform.a")
                    tool.mkdir(tmpdir .. "/.aarch64")
                    tool.copy(arm, tmpdir .. "/.aarch64/libhull_platform.a")
                    platform_dir = d
                    platform_extracted = true
                    break
                end
            end
            if not platform_extracted then
                -- Fallback: try single-arch archive (non-fat build)
                for _, d in ipairs(dev_paths) do
                    if file_exists(d .. "libhull_platform.a") then
                        tool.copy(d .. "libhull_platform.a", platform_lib)
                        platform_dir = d
                        platform_extracted = true
                        break
                    end
                end
            end
        else
            -- Single-arch fallback (unchanged)
            for _, d in ipairs(dev_paths) do
                if file_exists(d .. "libhull_platform.a") then
                    tool.copy(d .. "libhull_platform.a", platform_lib)
                    platform_dir = d
                    platform_extracted = true
                    break
                end
            end
        end
    end

    if not platform_extracted then
        if is_cosmo then
            tool.stderr("hull build: cannot find platform archives\n")
            tool.stderr("hint: run `make platform-cosmo` first\n")
        else
            tool.stderr("hull build: cannot find libhull_platform.a\n")
            tool.stderr("hint: run `make platform` first, or use an embedded hull build\n")
        end
        tool.rmdir(tmpdir)
        tool.exit(1)
    end

    -- Refuse an instrumented base rather than letting the app link die on a
    -- page of undefined sanitizer symbols (issue #295). Feature-agnostic and
    -- NOT specific to --with: the instrumented input is the PLATFORM lib, so a
    -- plain `hull build` from a `make debug` tree hits it too. Dev mode only;
    -- platform_dir is nil for the archive embedded in a released hull.
    local sanitizer = detect_instrumented_platform(platform_lib, platform_dir)
    if sanitizer then
        local where = (platform_dir == "" and "./") or platform_dir
        tool.stderr("hull build: the platform library in " .. where
                    .. " is instrumented (" .. sanitizer .. ").\n")
        tool.stderr("  The app link passes no -fsanitize=..., so it would fail at\n")
        tool.stderr("  the final step on undefined sanitizer symbols, naming\n")
        tool.stderr("  neither the cause nor the fix.\n")
        tool.stderr("hint: compose against a non-instrumented tree:\n")
        tool.stderr("        make clean && make\n")
        tool.rmdir(tmpdir)
        tool.exit(1)
    end

    -- ── Platform-sig cross-check ──
    -- Hash the libhull_platform.a we're about to embed and compare
    -- against the gethull-signed manifest baked into this hull binary.
    -- A mismatch means either:
    --   (a) this hull was built locally (no embedded manifest), OR
    --   (b) the .a was modified between hull install and now
    -- (a) is the dev workflow; (b) is what the platform-sig chain is
    -- designed to catch.
    --
    -- The signed manifest blob, signature, and the cross-checked
    -- per-arch hashes get written into package.sig.platform later in
    -- sign_app() for runtime verify (C4 will enforce them).
    local platform_sig_blob = nil    -- {manifest, signature} or nil
    local platform_arch_hashes = nil -- {arch: hex, ...} the cross-checked entries
    if opts.verify_platform then
        platform_sig_blob = platform_sig_get()
        if not platform_sig_blob then
            tool.stderr(
                "hull build: this hull has no embedded platform manifest\n" ..
                "       (built locally or from a release that predates platform-sig).\n" ..
                "       Use --no-verify-platform to build anyway; runtime --verify-sig\n" ..
                "       will reject the resulting app unless it too uses --no-verify-platform.\n")
            tool.rmdir(tmpdir)
            tool.exit(1)
        end

        -- Build the list of arches whose .a hashes we cross-check.
        -- Native: just the running arch. Cosmo: both cosmo arches.
        -- Cross-compile (--target=...) skips with a soft warning since
        -- we don't have the target .a's hash in the running hull's
        -- manifest (target arch may differ from build arch).
        local arches_to_check = {}
        if is_cosmo then
            arches_to_check = {
                { arch = "cosmo-x86_64",  path = tmpdir .. "/libhull_platform.a" },
                { arch = "cosmo-aarch64", path = tmpdir .. "/.aarch64/libhull_platform.a" },
            }
        elseif opts.target then
            tool.stderr(
                "hull build: --target=" .. opts.target ..
                ": skipping platform-sig cross-check (cross-compile target\n" ..
                "       differs from running hull's arch). Use --no-verify-platform\n" ..
                "       to silence this warning.\n")
        else
            arches_to_check = {
                { arch = tool.platform_name(), path = tmpdir .. "/libhull_platform.a" },
            }
        end

        platform_arch_hashes = {}
        for _, entry in ipairs(arches_to_check) do
            if not file_exists(entry.path) then
                tool.stderr("hull build: missing platform archive for cross-check: " .. entry.path .. "\n")
                tool.rmdir(tmpdir)
                tool.exit(1)
            end
            local actual = hex.encode(crypto.sha256(read_file(entry.path)))
            local expected = tool.platform_sig_arch_hash(entry.arch)
            if not expected then
                tool.stderr(
                    "hull build: arch '" .. entry.arch .. "' not in embedded\n" ..
                    "       platform manifest. The hull binary may be older than the\n" ..
                    "       release that publishes this arch, or this is a dev build\n" ..
                    "       with an incomplete manifest. Use --no-verify-platform to skip.\n")
                tool.rmdir(tmpdir)
                tool.exit(1)
            end
            if actual ~= expected then
                tool.stderr(
                    "hull build: libhull_platform.a hash does not match the embedded\n" ..
                    "       signed manifest for arch '" .. entry.arch .. "':\n" ..
                    "         expected: " .. expected .. "\n" ..
                    "         actual:   " .. actual .. "\n" ..
                    "       The platform archive was modified between hull install\n" ..
                    "       and now, OR this hull was rebuilt against a different\n" ..
                    "       libhull_platform.a than CI signed. Use --no-verify-platform\n" ..
                    "       to override (runtime verify will then reject the app).\n")
                tool.rmdir(tmpdir)
                tool.exit(1)
            end
            platform_arch_hashes[entry.arch] = actual
        end
    else
        -- --no-verify-platform: try to fetch the blob anyway so apps
        -- built with this flag still inherit the manifest (just without
        -- the cross-check guarantee). If there's no embedded blob, the
        -- app's package.sig.platform omits the new fields entirely.
        platform_sig_blob = platform_sig_get()
    end

    -- Validate compiler matches platform (cc already resolved above)
    if platform_dir then
        local cc_data = read_file(platform_dir .. "platform_cc")
        if cc_data and opts.cc then
            local platform_cc = cc_data:match("^%s*(.-)%s*$")
            if platform_cc ~= opts.cc then
                tool.stderr("hull build: warning: --compiler " .. opts.cc ..
                    " does not match platform (built with " .. platform_cc .. ")\n")
            end
        end
    end
    return platform_lib, platform_dir, platform_sig_blob, platform_arch_hashes
end

-- discover: find the app’s source/asset files, make the temp build dir, run the
-- stale compute-AOT rebuild, and detect the compiler + cosmo flavor. Returns a
-- ctx table of the discovered state main() threads into the later stages.
-- Extracted from main() (docs/build_modularization.md). The internal
-- *_dir path locals stay private; only the 11 fields main uses downstream return.
-- The build plugin directories hull.build.json names are not part of the app
-- (docs/buildcontext_design.md §9.2): their sources are left out of the
-- binary. hull.build.json itself is left out too (excluded_group).
local function plugin_dir_prefixes(app_dir)
    local root = tool.realpath(app_dir)
    if not root then return {} end
    local paths, err = require("hull.buildctx.registry").plugin_paths(root)
    if not paths then
        tool.stderr("hull build: " .. tostring(err) .. "\n")
        tool.exit(1)
    end
    local out = {}
    for i, p in ipairs(paths) do out[i] = app_dir .. "/" .. p .. "/" end
    return out
end

local function without_plugin_dirs(files, prefixes)
    if #prefixes == 0 then return files end
    local out = {}
    for _, f in ipairs(files) do
        local keep = true
        for _, pre in ipairs(prefixes) do
            if f:sub(1, #pre) == pre then keep = false; break end
        end
        if keep then out[#out + 1] = f end
    end
    return out
end

-- The name a generated entry embeds under: the name the runtime looks the
-- file it shadows up by (a Lua module without .lua, a JS / TypeScript / JSON
-- module "./"-prefixed, an asset bare), or nil for a name hull build does
-- not embed.
local GENERATED_ASSET_DIRS = { templates = true, static = true, migrations = true,
                               compute = true, shaders = true }
local function generated_entry_name(name)
    if name:match("%.lua$") then return "./" .. name:gsub("%.lua$", "") end
    for _, ext in ipairs({ ".js", ".mjs", ".cjs", ".ts", ".mts", ".json" }) do
        if name:sub(-#ext) == ext then return "./" .. name end
    end
    local top = name:match("^([^/]+)/")
    if top and GENERATED_ASSET_DIRS[top] then return name end
    return nil
end

-- An app with pipeline work (build plugins, or a TypeScript entry, whose
-- modules the erasure route makes) is built from its pipeline generation:
-- the generated entries are embedded under the names of the files they
-- shadow, and the manifest is extracted from them
-- (docs/dev_pipeline_generations_design.md §1.1, §6;
-- docs/typescript_design.md §4.4). nil when the app has no pipeline work.
local function pipeline_generation(app_dir)
    local g, err = fcompose.prepare_generation(app_dir, "hull build")
    if not g then
        if err then
            tool.stderr("hull build: " .. tool.escape(err) .. "\n")
            tool.exit(1)
        end
        return nil
    end
    for _, e in ipairs(g.entries) do
        e.entry_name = generated_entry_name(e.name)
        if not e.entry_name then
            tool.stderr("hull build: the pipeline generated " .. esc(e.name) .. ", which hull "
                .. "build does not embed (a module - .lua, .js, .mjs, .cjs, .ts, .mts, "
                .. ".json - or a file under templates/, static/, migrations/, compute/ "
                .. "or shaders/)\n")
            tool.exit(1)
        end
        local src = read_file(app_dir .. "/" .. e.name)
        e.source = src and hex.encode(crypto.sha256(src)) or nil
    end
    if #g.entries > 0 then
        local names = {}
        for _, e in ipairs(g.entries) do names[#names + 1] = e.name end
        print("hull build: " .. #g.entries .. " generated file(s) from the build pipeline: "
              .. esc(table.concat(names, ", ")))
    end
    return g
end

-- The generated files under templates/, static/, migrations/, compute/ and
-- shaders/ get the gates a committed file of the same name gets (audit 49:
-- they were embedded and signed unchecked): only the kinds the directory
-- walks take, top-level migrations only, compute modules under the module
-- name rule and the committed-AOT rule (audit 19). Returns the entries to
-- embed (an excluded AOT file dropped) and the generated shaders, for
-- tool.gpu_shaders_check; exits on a refusal.
local function admit_generated_assets(generated, opts, tmpdir, prebuilt_aot)
    local cbuild = require("hull.compute_build")
    local function refuse(msg)
        tool.stderr("hull build: " .. msg .. "\n")
        tool.rmdir(tmpdir)
        tool.exit(1)
    end
    local out, shaders, skipped_aot, skipped_sql = {}, {}, {}, {}
    for _, e in ipairs(generated) do
        local keep = true
        local top, rest = e.name:match("^([^/]+)/(.+)$")
        local unembedded = "the pipeline generated " .. esc(e.name) .. ", which hull build "
            .. "does not embed (a committed file of that name is not embedded either)"
        if top == "templates" then
            if not rest:match("%.html$") then refuse(unembedded) end
        elseif top == "migrations" then
            if not rest:match("%.sql$") then refuse(unembedded) end
            if rest:find("[/\\]") then
                skipped_sql[#skipped_sql + 1] = e.name
                keep = false
            end
        elseif top == "shaders" then
            if not rest:match("%.wgsl$") then refuse(unembedded) end
            shaders[#shaders + 1] = { name = e.name, data = e.bytes }
        elseif top == "compute" then
            local stem = rest:match("^(.+)%.wasm$")
            local aot_stem = rest:match("^(.+)%.aot%.[^/.]+$")
            local m = stem or aot_stem
            if not m then refuse(unembedded) end
            if not cbuild.valid_module_name(m) then
                refuse(esc(e.name) .. ": " .. cbuild.invalid_name_message(m))
            end
            if aot_stem then
                if not opts.trust_prebuilt_aot then
                    skipped_aot[#skipped_aot + 1] = e.name
                    keep = false
                else
                    local why = aot_stamp_status_data(e.bytes)
                    if why then
                        print("hull build: warning: " .. esc(e.name) .. " is unusable (" ..
                              why .. "): the runtime refuses it and runs the " ..
                              "module's .wasm in the interpreter.")
                    end
                    prebuilt_aot[e.name] = true
                end
            elseif has_aot_magic_data(e.bytes) then
                if not opts.trust_prebuilt_aot then
                    refuse(esc(e.name) .. " (generated) holds AOT code, not WebAssembly "
                           .. "bytecode. A build embeds only the AOT it compiles itself: "
                           .. "generate the module's bytecode as .wasm, or pass "
                           .. "--trust-prebuilt-aot to embed AOT code.")
                end
                local why = aot_stamp_status_data(e.bytes)
                if why then
                    refuse(esc(e.name) .. " (generated) holds AOT code, not WebAssembly "
                           .. "bytecode (" .. why .. "); the runtime refuses it.")
                end
            end
        end
        if keep then out[#out + 1] = e end
    end
    if #skipped_aot > 0 then
        print("hull build: not embedding " .. #skipped_aot .. " generated AOT file(s) ("
              .. esc(table.concat(skipped_aot, ", ")) .. "): a build embeds only the "
              .. "AOT it compiles itself. Pass --trust-prebuilt-aot to embed them.")
    end
    if #skipped_sql > 0 then
        print("hull build: warning: skipping " .. #skipped_sql .. " generated .sql file(s) "
              .. "in subdirectories of migrations/ (only top-level migrations run): "
              .. esc(table.concat(skipped_sql, ", ")))
    end
    return out, shaders
end

-- `files` without the paths a generated entry shadows (its name, under
-- app_dir): the generated bytes are embedded in their place.
local function without_shadowed(files, app_dir, generated)
    if not generated or #generated == 0 then return files end
    local shadowed = {}
    for _, e in ipairs(generated) do shadowed[app_dir .. "/" .. e.name] = true end
    local out = {}
    for _, f in ipairs(files) do
        if not shadowed[f] then out[#out + 1] = f end
    end
    return out
end

-- What hull build leaves out of the binary (hsctl gap 11): the app root's
-- tests/ directory (test files, fixtures, its tsconfig - `hull test` reads
-- them from the source tree, a built binary never does), and the tooling
-- configs at the app root - npm's and TypeScript's, and hull.build.json (the
-- build pipeline runs from source only; a built binary runs its embedded
-- files and never reads it). A file of one of these names deeper in the tree
-- (data/package.json) is the app's and ships. Returns the group a name is
-- counted under ("tests/", or the file name), or nil when it is embedded.
local ROOT_TOOLING = {
    ["package.json"] = true, ["package-lock.json"] = true,
    ["npm-shrinkwrap.json"] = true, ["tsconfig.json"] = true,
    ["jsconfig.json"] = true, ["hull.build.json"] = true,
}
local function excluded_group(rel)
    if rel:sub(1, 6) == "tests/" then return "tests/" end
    if not rel:find("/", 1, true) and
       (ROOT_TOOLING[rel] or rel:match("^tsconfig%..+%.json$")) then
        return rel
    end
    return nil
end

-- `files` (paths under app_dir) without the excluded ones, each recorded in
-- `left_out` (app-relative name -> group).
local function without_excluded(files, app_dir, left_out)
    local prefix = app_dir .. "/"
    local out = {}
    for _, f in ipairs(files) do
        local rel = f:sub(1, #prefix) == prefix and f:sub(#prefix + 1) or f
        local group = excluded_group(rel)
        if group then left_out[rel] = group else out[#out + 1] = f end
    end
    return out
end

-- The app-relative file a relative require / import names, the way the
-- runtimes resolve it (mod_fs.c resolve_module_path, js/runtime.c
-- hl_js_module_normalize): joined to the importing file's directory, `.`
-- and `..` collapsed; a Lua name gets ".lua" unless it ends in .lua or
-- .json, a JS one is taken as written. nil when it escapes the app root
-- (the runtime refuses it).
local function resolve_relative(from_rel, spec, is_lua)
    local dir = from_rel:match("^(.*)/[^/]*$")
    local path = (dir and dir .. "/" or "") .. spec
    if is_lua and not (path:match("%.lua$") or path:match("%.json$")) then
        path = path .. ".lua"
    end
    local parts = {}
    for seg in path:gmatch("[^/]+") do
        if seg == ".." then
            if #parts == 0 then return nil end
            parts[#parts] = nil
        elseif seg ~= "." then
            parts[#parts + 1] = seg
        end
    end
    return table.concat(parts, "/")
end

-- A kept source that requires / imports a left-out file would build and
-- then fail at run time ("module not found"), so the build fails instead,
-- naming both. `sources`: { rel = app-relative name, text = bytes,
-- is_lua = bool }.
local function check_excluded_imports(sources)
    local scan = require("hull.import_scan")
    local bad = {}
    for _, src in ipairs(sources) do
        local _, rel = (src.is_lua and scan.scan_lua or scan.scan_js)(src.text)
        for _, spec in ipairs(rel) do
            local target = resolve_relative(src.rel, spec, src.is_lua)
            if target and excluded_group(target) then
                bad[#bad + 1] = esc(src.rel) .. " " .. (src.is_lua and "requires" or "imports")
                    .. " " .. esc(spec) .. " (" .. esc(target) .. ")"
            end
        end
    end
    if #bad == 0 then return end
    tool.stderr("hull build: the app loads file(s) hull build leaves out of the binary "
        .. "(tests/ and the app root's tooling configs are not embedded):\n")
    for _, b in ipairs(bad) do tool.stderr("  " .. b .. "\n") end
    tool.stderr("  move the code the app uses out of tests/ (e.g. into lib/), or read "
        .. "the data some other way\n")
    tool.exit(1)
end

local function discover(opts)
    local gen = pipeline_generation(opts.app_dir)
    local generated = gen and gen.entries or {}
    local plugin_dirs = plugin_dir_prefixes(opts.app_dir)
    local left_out = {}
    local function kept(files)
        return without_excluded(without_shadowed(without_plugin_dirs(files, plugin_dirs),
                                                 opts.app_dir, generated),
                                opts.app_dir, left_out)
    end
    local lua_files = kept(find_lua_files(opts.app_dir))
    local js_files = kept(find_js_files(opts.app_dir))
    local json_files = kept(find_json_files(opts.app_dir))
    do
        local gen_kept = {}
        for _, e in ipairs(generated) do
            local group = excluded_group(e.name)
            if group then left_out[e.name] = group else gen_kept[#gen_kept + 1] = e end
        end
        generated = gen_kept
    end
    do
        local n, n_tests, roots = 0, 0, {}
        for _, group in pairs(left_out) do
            n = n + 1
            if group == "tests/" then n_tests = n_tests + 1 else roots[#roots + 1] = group end
        end
        if n > 0 then
            table.sort(roots)
            local parts = {}
            if n_tests > 0 then parts[1] = "tests/ (" .. n_tests .. ")" end
            for _, r in ipairs(roots) do parts[#parts + 1] = r end
            print("hull build: excluded " .. n .. " tooling/test file(s): "
                  .. esc(table.concat(parts, ", ")))
        end
    end
    do
        local sources = {}
        local prefix = opts.app_dir .. "/"
        local function add(files, is_lua)
            for _, f in ipairs(files) do
                local text = read_file(f)
                if text then
                    sources[#sources + 1] = {
                        rel = f:sub(1, #prefix) == prefix and f:sub(#prefix + 1) or f,
                        text = text, is_lua = is_lua }
                end
            end
        end
        add(lua_files, true)
        add(js_files, false)
        for _, e in ipairs(generated) do
            local is_lua = e.name:match("%.lua$") ~= nil
            if is_lua or e.name:match("%.[mc]?[jt]s$") then
                sources[#sources + 1] = { rel = e.name, text = e.bytes, is_lua = is_lua }
            end
        end
        check_excluded_imports(sources)
    end

    if #lua_files == 0 and #js_files == 0 and #generated == 0 then
        tool.stderr("hull build: no .lua or .js files found in " .. opts.app_dir .. "\n")
        tool.exit(1)
    end

    if #lua_files > 0 then
        print("hull build: " .. #lua_files .. " Lua file(s) from " .. opts.app_dir)
    end
    if #js_files > 0 then
        print("hull build: " .. #js_files .. " JS file(s) from " .. opts.app_dir)
    end
    if #json_files > 0 then
        print("hull build: " .. #json_files .. " JSON data file(s) from " .. opts.app_dir)
    end

    -- Create temp directory
    local tmpdir = tool.tmpdir()

    -- Write entry.h (shared type definition for all registry files)
    write_file(tmpdir .. "/entry.h", [[
#ifndef HL_ENTRY_H
#define HL_ENTRY_H
typedef struct {
    const char *name;
    const unsigned char *data;
    unsigned int len;
} HlEntry;
#endif
]])

    -- Discover all file types
    local templates_dir = opts.app_dir .. "/templates"
    local html_files = {}
    -- Before the existence test, which follows the link (its target may
    -- be outside the tool grants and read as absent).
    check_asset_root(templates_dir, tmpdir)
    if file_exists(templates_dir) then
        html_files = find_html_files(templates_dir)
    end
    if #html_files > 0 then
        print("hull build: " .. #html_files .. " template(s) from " .. templates_dir)
    end

    local static_dir = opts.app_dir .. "/static"
    local static_files = {}
    check_asset_root(static_dir, tmpdir)
    if file_exists(static_dir) then
        static_files = find_all_files(static_dir)
    end
    if #static_files > 0 then
        print("hull build: " .. #static_files .. " static file(s) from " .. static_dir)
    end

    local migrations_dir = opts.app_dir .. "/migrations"
    local migration_files = {}
    check_asset_root(migrations_dir, tmpdir)
    if file_exists(migrations_dir) then
        migration_files = find_sql_files(migrations_dir)
    end
    if #migration_files > 0 then
        print("hull build: " .. #migration_files .. " migration(s) from " .. migrations_dir)
    end

    local compute_dir = opts.app_dir .. "/compute"

    -- Auto-rebuild compute source → .wasm before discovery (so the new
    -- artifacts get picked up in this same build pass).
    --
    -- We invoke the same logic that `hull compute build` uses, gated on
    -- staleness so unchanged sources don't trigger clang. If clang isn't
    -- installed and there's nothing stale, we emit no output at all. If
    -- there IS stale work and clang is missing, we treat that as a build
    -- error - the developer asked for an integrated build but we cannot
    -- produce the artifact they expect.
    if opts.build_compute then
        -- Before anything is compiled into it: a symlinked compute/ had its
        -- sources compiled and its .wasm written through the link, outside
        -- the app, before the root check below refused it (audit 21).
        check_asset_root(compute_dir, tmpdir)
        local cbuild = require("hull.compute_build")
        local r = cbuild.build_all(opts.app_dir, "stale")
        if #r.errors > 0 then
            if r.no_clang then
                tool.stderr("hull build: cannot rebuild compute module(s) - clang not found.\n")
                tool.stderr("  Missing/stale: ")
                local names = {}
                for _, e in ipairs(r.errors) do names[#names + 1] = e.name end
                tool.stderr(esc(table.concat(names, ", ")) .. "\n")
                tool.stderr("  Either install clang with wasm32 target support, run\n")
                tool.stderr("    hull compute build  (on a machine with clang)\n")
                tool.stderr("  and commit the resulting .wasm files, or pass --no-build-compute\n")
                tool.stderr("  to embed the existing .wasm files as-is.\n")
            else
                for _, e in ipairs(r.errors) do
                    tool.stderr("hull build: compute/" .. esc(e.name) .. ": " .. esc(e.err) .. "\n")
                end
            end
            tool.rmdir(tmpdir)
            tool.exit(1)
        end
        if #r.built > 0 then
            print("hull build: compiled " .. #r.built .. " compute source(s): " ..
                  table.concat(r.built, ", "))
        end
    end

    -- AOT committed in the app tree is native code from whoever wrote the
    -- tree (a cloned repository): the stamp only says it CLAIMS to come from
    -- Hull's wamrc (wasm_aot_stamp.h). So by default a build embeds only the
    -- AOT it compiles itself, from the .wasm bytecode, with its own wamrc
    -- (audit 19): a committed compute/*.aot.* is left out (the module still
    -- gets AOT when wamrc is found), and a *.wasm that holds AOT code - it
    -- has no bytecode to compile or fall back to - fails the build.
    -- --trust-prebuilt-aot embeds both as before. Either way the runtime
    -- classifies a module by its bytes and refuses AOT code without the
    -- stamp of Hull's patched wamrc (cap/wasm.c), so the same check runs
    -- here: an unstamped *.aot.* is named (the runtime runs the .wasm
    -- instead), an unstamped AOT *.wasm fails the build.
    local compute_files = {}
    local prebuilt_aot = {}  -- entry names ("compute/x.aot.<arch>") embedded as committed
    check_asset_root(compute_dir, tmpdir)
    if file_exists(compute_dir) then
        local wasm = tool.find_files(compute_dir, "*.wasm")
        for _, f in ipairs(wasm) do
            if has_aot_magic(f) then
                if not opts.trust_prebuilt_aot then
                    tool.stderr("hull build: " .. esc(f) .. " holds AOT code, not " ..
                                "WebAssembly bytecode. A build embeds only the " ..
                                "AOT it compiles itself: ship the module's " ..
                                "bytecode as .wasm, or pass --trust-prebuilt-aot " ..
                                "to embed committed AOT code.\n")
                    tool.rmdir(tmpdir)
                    tool.exit(1)
                end
                local why = aot_stamp_status(f)
                if why then
                    tool.stderr("hull build: " .. esc(f) .. " holds AOT code, not " ..
                                "WebAssembly bytecode (" .. why .. "); the " ..
                                "runtime refuses it. Ship the module's bytecode " ..
                                "as .wasm - hull build compiles the AOT with " ..
                                "Hull's wamrc.\n")
                    tool.rmdir(tmpdir)
                    tool.exit(1)
                end
            end
            compute_files[#compute_files + 1] = f
        end
        local aot = tool.find_files(compute_dir, "*.aot.*")
        local skipped = {}
        for _, f in ipairs(aot) do
            if not opts.trust_prebuilt_aot then
                skipped[#skipped + 1] = f
            else
                local why = aot_stamp_status(f)
                if why then
                    print("hull build: warning: " .. esc(f) .. " is unusable (" ..
                          why .. "): the runtime refuses it and runs the " ..
                          "module's .wasm in the interpreter. Delete it, or " ..
                          "rebuild it with Hull's wamrc (`hull tools install wamrc`).")
                end
                compute_files[#compute_files + 1] = f
                prebuilt_aot[f:sub(#opts.app_dir + 2)] = true
            end
        end
        if #skipped > 0 then
            print("hull build: not embedding " .. #skipped .. " committed AOT " ..
                  "file(s) (" .. esc(table.concat(skipped, ", ")) .. "): a build " ..
                  "embeds only the AOT it compiles itself. Pass " ..
                  "--trust-prebuilt-aot to embed them.")
        end
    end
    if #compute_files > 0 then
        print("hull build: " .. #compute_files .. " compute module(s) from " .. compute_dir)
    end

    local gen_shaders
    generated, gen_shaders = admit_generated_assets(generated, opts, tmpdir, prebuilt_aot)

    local shaders_dir = opts.app_dir .. "/shaders"
    local shader_files = {}
    check_asset_root(shaders_dir, tmpdir)
    if file_exists(shaders_dir) then
        shader_files = tool.find_files(shaders_dir, "*.wgsl")
    end
    if #shader_files > 0 then
        print("hull build: " .. #shader_files .. " shader(s) from " .. shaders_dir)
    end
    -- The embedded set: the files no generated shader shadows, plus those.
    local check_shaders = without_shadowed(shader_files, opts.app_dir, generated)
    for _, g in ipairs(gen_shaders) do check_shaders[#check_shaders + 1] = g end
    if #check_shaders > 0 then
        -- A built binary compiles only these shaders (unless the manifest
        -- sets gpu.dynamic_shaders), so they are checked here: the size cap
        -- and the WGSL pre-check, plus a test compile when this hull has a
        -- GPU backend and the host an adapter (audit convergence §7.3). A
        -- generated one is checked from its bytes (audit 49).
        local compiled, err = tool.gpu_shaders_check(check_shaders)
        if compiled == nil then
            print("hull build: shader check failed: " .. tostring(err))
            tool.rmdir(tmpdir)
            tool.exit(1)
        end
        print("hull build: shader(s) " ..
              (compiled and "pre-checked and test-compiled"
                         or "pre-checked (no GPU to test-compile on)"))
    end

    -- Resolve CC early (needed for AOT arch detection below).
    -- Priority:
    --   1. Explicit --compiler flag (opts.cc).
    --   2. tool.compiler.name() - the new compiler-vtable API,
    --      reports what hull is actually configured to use
    --      (system cc / tcc / cosmocc, matches the running hull's
    --      build target).
    --   3. tool.cc - legacy compile-time HL_DEFAULT_CC (always
    --      "cosmocc"); kept as a last-resort fallback because some
    --      older code paths still set it explicitly.
    -- Bare "cosmocc" fallback removed: it made native (non-cosmo)
    -- hulls misidentify as cosmo and look up cosmo .a hashes in
    -- the platform-sig cross-check.
    local cc = opts.cc
        or (tool.compiler and tool.compiler.name())
        or tool.cc
        or "cc"
    -- is_cosmo detection: must reflect what's EMBEDDED in this hull
    -- binary (cosmo embeds both x86_64+aarch64 .a's, native embeds
    -- one .a), not what compiler the USER has available. The CC
    -- variable above can mislead - a cosmo hull running on a Linux
    -- box may resolve `tool.compiler.name()` to "cc" because tcc
    -- isn't viable on cosmo. The platform_archs table is the
    -- authoritative signal: multiple "cosmo-*" entries → cosmo
    -- build; single non-cosmo entry → native build; nil → unsigned
    -- local build (no embedded platform).
    local is_cosmo = false
    if tool.platform_archs then
        for _, arch in ipairs(tool.platform_archs() or {}) do
            -- The embedded arch names are "<arch>-cosmo" ("x86_64-cosmo",
            -- "aarch64-cosmo"), emitted by the Makefile's
            -- hl_embedded_platforms[] table. This used to test "^cosmo-",
            -- which never matched ANY real entry, so the authoritative signal
            -- was dead and detection always fell through to the compiler-name
            -- heuristic below. A cosmo hull that could not spawn its compiler
            -- then looked native and silently emitted an ELF object for an APE
            -- target. Plain find (no pattern) so either ordering matches.
            if arch:find("cosmo", 1, true) then is_cosmo = true; break end
        end
    end
    -- Last-resort fallback for hull builds where platform_archs
    -- isn't available (very old hulls, mocked test harnesses):
    -- fall back to the compiler name. The cosmocc CC name is a
    -- reliable cosmo signal - a real cosmo build invokes cosmocc.
    -- Only trust this when a real compiler resolved: with NO compiler
    -- available, `cc` above defaults to tool.cc ("cosmocc"), which would
    -- mis-flag a native, compiler-less emit build (e.g. --linker=lld-static
    -- on a box with only ld.lld) as cosmo.
    if not is_cosmo and tool.compiler then
        is_cosmo = cc:find("cosmocc") ~= nil
    end

    -- Auto-compose the tui feature when the app declares hull/tui. TUI migrated
    -- from a base-builtin capability to a composable feature
    -- (docs/features_and_flavors.md): the base platform lib is TUI-free so lean
    -- apps stay lean, but an app that declares hull/tui must still build with a
    -- STOCK hull without the user hand-passing --with=tui. So infer it here
    -- (before flavor resolution, so --flavor=auto sees the composed cap). gpu /
    -- duckdb are NOT inferred: they were always opt-in with no built-in past to
    -- preserve. Skip when the base already provides tui as a build cap -- a
    -- monolithic HL_ENABLE_TUI build, or cosmo (where features are native-only
    -- and TUI is compiled in) -- since composing an archive would be wrong or
    -- unavailable there. An explicit --with=tui is a harmless superset.
    --
    -- Only a REQUIRED hull/tui is inferred. An optional "hull/tui@1?" opts into
    -- graceful fallback (require returns nil when absent), so forcing a compose
    -- -- which hard-errors if the feature isn't installed -- would break that
    -- contract; it's left to the resolver's optional-absent path instead.
    if not (opts.with and opts.with.tui) then
        local base_caps = (tool.build_caps and tool.build_caps()) or {}
        if not base_caps.tui and not is_cosmo then
            local m = extract_app_manifest(opts.app_dir)
            local declares_tui = false
            if m and type(m.modules) == "table" then
                for _, v in pairs(m.modules) do
                    -- Value is the canonical spec in both the array
                    -- (`{"hull/tui@1"}`) and keyed (`{tui="hull/tui@1"}`) forms.
                    -- A trailing "?" marks it optional; strip "@major" and "?"
                    -- for the name compare.
                    if type(v) == "string" then
                        local optional = v:match("%?%s*$") ~= nil
                        local name = v:gsub("@.*$", ""):gsub("%?%s*$", "")
                        if name == "hull/tui" and not optional then
                            declares_tui = true
                            break
                        end
                    end
                end
            end
            if declares_tui then
                opts.with = opts.with or {}
                opts.with.tui = true
                -- Record that this feature was inferred (not hand-passed via
                -- --with) so a missing archive later reports a manifest-framed
                -- "not installed" error instead of a bare --with resolution miss.
                opts.with_inferred = opts.with_inferred or {}
                opts.with_inferred.tui = true
                print("hull build: composing feature 'tui' (app declares hull/tui)")
            end
        end
    end

    -- --flavor=auto: infer the minimal flavor from the app's declared modules
    -- (resolve with full caps, then pick the smallest flavor that still
    -- satisfies them). Resolves to a concrete flavor name the block below
    -- handles. Falls back to "full" if the manifest can't be read.
    if opts.flavor == "auto" then
        local picked = "full"
        local manifest = extract_app_manifest(opts.app_dir)
        if manifest then
            local r = tool.modules_resolve(manifest, nil, with_feature_list(opts))
            if r.ok and r.auto and r.auto.name then
                picked = r.auto.name
            end
        end
        print("hull build: --flavor=auto selected '" .. picked .. "'")
        opts.flavor = picked
    end

    local function unshadowed(files) return without_shadowed(files, opts.app_dir, generated) end
    return {
        lua_files = lua_files, js_files = js_files, json_files = json_files,
        tmpdir = tmpdir, html_files = unshadowed(html_files),
        static_files = unshadowed(static_files),
        migration_files = unshadowed(migration_files), compute_files = unshadowed(compute_files),
        shader_files = unshadowed(shader_files), cc = cc, is_cosmo = is_cosmo,
        prebuilt_aot = prebuilt_aot, generated = generated,
    }
end

local function main()
    local opts = parse_args()

    -- The output must not be a symbolic link: the linker writes THROUGH one
    -- (ld64 / GNU bfd open the path), so a cloned app committing
    -- `app -> ~/.local/bin/git` had `hull build` drop an executable there
    -- (audit 32). The tool layer refuses a dangling link too; this says why.
    if tool.is_symlink(opts.output) == true then
        tool.stderr("hull build: the output " .. esc(opts.output) .. " is a "
            .. "symbolic link; refusing to link through it (remove it, or "
            .. "pass -o PATH)\n")
        tool.exit(1)
    end

    -- Cross-target guard (docs/build_arc_audit.md #2). The emit path can produce
    -- a cross-ARCH app_registry.o, but the platform library + the bundled
    -- app_main.o trampoline are built for the HOST, so a full link to a foreign
    -- (arch, format) target cannot succeed until a target platform lib is
    -- publishable (#4). Only the zig backend even consumes the triple; system /
    -- lld ignore it and hand a cross object to a native driver. Reject a
    -- host-mismatched --target EARLY (before discover/compose/emit) with a clear
    -- message instead of a cryptic downstream "linking failed". A same-arch/
    -- format target (e.g. --target=x86_64-linux-gnu on an x86_64 Linux host) is
    -- native and allowed - it exercises the zig `--target=` path without cross.
    if opts.target and opts.target ~= "" then
        local ts = target_spec(opts)   -- also validates the arch/os shape
        local pn = tool.platform_name() or ""
        local nat_fmt = (pn:sub(1, 6) == "darwin") and "macho" or "elf"
        local nat_arch = (pn:find("aarch64") or pn:find("arm64")) and "aarch64" or "x86_64"
        local is_musl = ts.os == "linux" and opts.target:match("%-musl$") ~= nil
        if is_musl then
            -- Cross-build to musl (audit #4c). Select the installed musl platform
            -- archive set (`hull tools install platform-musl-<arch>` ->
            -- ~/.hull/tools/platform-musl-<arch>/, resolved via the sentinel
            -- bundle_entry). A cross-capable linker does the link: `--linker=zig`
            -- bundles musl libc; `--linker=lld-static` uses the libc-musl floor.
            -- The archive set was release-signed + SHA-256-verified at install
            -- (hull.sha256), so it is trusted; the runtime platform-sig
            -- cross-attest (§5c) is skipped for cross in prepare_platform.
            -- hl_tools_lookup_path returns the bundle DIR for this data-only
            -- bundle: the sentinel (libhull_platform.a) isn't executable, so the
            -- bundle_entry X_OK probe misses and it falls through to the
            -- $HOME/.hull/tools/<name> dir (searchable → X_OK on the dir). So the
            -- returned path IS ~/.hull/tools/platform-musl-<arch>, used as-is.
            local bundle = "platform-musl-" .. ts.arch
            local dir = tool.find_tool and tool.find_tool(bundle)
            if dir and dir ~= "" and file_exists(dir .. "/libhull_platform.a") then
                opts.musl_dir = dir
            end
            if not opts.musl_dir then
                tool.stderr("hull build: --target=" .. opts.target
                    .. " needs the musl platform archives, which are not installed.\n"
                    .. "hint: `hull tools install " .. bundle
                    .. "`  then build with `--linker=zig`.\n")
                tool.exit(1)
            end
        elseif ts.arch ~= nat_arch or ts.fmt ~= nat_fmt then
            tool.stderr("hull build: cross-compilation to '" .. (ts.triple or ts.arch)
                .. "' is not yet supported - the platform library is built for the "
                .. "host (" .. nat_arch .. "/"
                .. (nat_fmt == "macho" and "macos" or "linux") .. "). A target "
                .. "platform lib is a tracked follow-up (docs/build_arc_audit.md "
                .. "#2/#4); native builds only for now.\n")
            tool.exit(1)
        end
    end

    -- Find app source files
    -- Discover app files + toolchain (see discover() above); unpack into locals.
    local ctx = discover(opts)
    local lua_files, js_files, json_files, tmpdir, html_files, static_files,
          migration_files, compute_files, shader_files, cc, is_cosmo =
        ctx.lua_files, ctx.js_files, ctx.json_files, ctx.tmpdir, ctx.html_files,
        ctx.static_files, ctx.migration_files, ctx.compute_files, ctx.shader_files,
        ctx.cc, ctx.is_cosmo
    local prebuilt_aot = ctx.prebuilt_aot
    -- Declared commands (exec): warn about risky shapes. Advisory only; the
    -- broker enforces the shapes whatever this says.
    do
        local mf = extract_app_manifest(opts.app_dir)
        if mf then require("hull.exec_lint").report(mf, "hull build") end
    end
    -- ── Build flavor (--flavor) ──
    -- Validate the requested flavor and (for non-default flavors) check the
    -- app's manifest against the TARGET flavor's caps, aborting if a declared
    -- module needs a subsystem the flavor drops. MVP: the flavor's
    -- libhull_platform-<flavor>.a must be built locally; signed fetch is a
    -- follow-on phase. See docs/build_flavors.md.
    local flavor_asset = nil
    if opts.flavor and opts.flavor ~= "full" then
        local fr = tool.build_flavor(opts.flavor)
        if not fr.ok then
            tool.stderr("hull build: " .. tostring(fr.error) .. "\n")
            tool.rmdir(tmpdir)
            tool.exit(1)
        end
        -- A PRESET flavor (empty asset, e.g. pure-compute) builds on the default
        -- composable base and only enforces its cleared caps below; the compose
        -- steps naturally add nothing for an app with no HTTP/TLS. A pre-built
        -- flavor lib (non-empty asset) overrides the base via flavor_asset.
        if fr.asset and fr.asset ~= "" then flavor_asset = fr.asset end
        local manifest = extract_app_manifest(opts.app_dir)
        if manifest then
            local r = tool.modules_resolve(manifest, opts.flavor, with_feature_list(opts))
            if not r.ok then
                tool.stderr("hull build: --flavor=" .. opts.flavor .. ": "
                            .. tostring(r.error) .. "\n")
                tool.rmdir(tmpdir)
                tool.exit(1)
            end
        end
    end

    -- Guard: a C compiler is needed only when we will actually COMPILE - the
    -- compiler build path, or a --with feature / cosmo target (both force the
    -- compiler path via the fallback below). The default emit path links through
    -- tool.linker and needs no compiler, so an explicit non-cc linker
    -- (--linker=lld-static / lld / zig) can build on a box with no cc at all.
    local will_compile = (not opts.no_compiler)
        or (opts.with and next(opts.with) ~= nil)
        or is_cosmo
    if will_compile and not tool.compiler then
        tool.stderr("hull build: no C compiler available\n")
        -- Name a route that exists on THIS hull, the way doctor does. A cosmo
        -- build can only link with cosmocc - native cc/gcc/clang would emit
        -- ELF/Mach-O against cosmo-format archives - and Hull installs that
        -- itself through the signed `hull tools install` path, so sending a
        -- Windows user to a Unix package manager is the wrong advice there.
        -- The previous hint named HL_ENABLE_TCC=1, a build flag that exists
        -- nowhere in the tree: tcc was retired as a Hull-provided toolchain,
        -- so following it could only fail.
        if is_cosmo then
            tool.stderr("hint: run `hull doctor --fix` (installs cosmocc), "
                        .. "or `hull tools install cosmocc`\n")
        else
            tool.stderr("hint: install gcc or clang, "
                        .. "or point at one with --compiler=<path>\n")
        end
        tool.rmdir(tmpdir)
        tool.exit(1)
    end

    -- AOT compile WASM modules if wamrc is available
    local compute_aot = {} -- {path=..., entry_name=...} for generated AOT files
    local wasm_only = {}
    for _, f in ipairs(compute_files) do
        if f:match("%.wasm$") and not has_aot_magic(f) then
            wasm_only[#wasm_only + 1] = f
        end
    end

    if opts.aot and #wasm_only > 0 then
        local wamrc = find_wamrc()
        if wamrc then
            local targets = {}
            if opts.target then
                -- AOT wants a bare arch; --target may be a full cross triple.
                targets = { target_spec(opts).arch }
            elseif is_cosmo then
                targets = { "x86_64", "aarch64" }
            else
                local arch = detect_target_arch(cc)
                if arch then targets = { arch } end
            end

            if #targets > 0 then
                local aot_cache = require("hull.aot_cache")
                local wamrc_id = aot_cache.wamrc_version(wamrc)
                -- Disambiguate the two reasons the cache might be off:
                -- the user passed --no-cache (opts.cache == false) vs
                -- an env var (HULL_NO_CACHE / HULL_NO_AOT_CACHE). A silent
                -- flag collapse hides "you set HULL_NO_AOT_CACHE=1 in your
                -- shell three months ago and forgot" from CI users
                -- debugging slow builds.
                local cache_enabled = opts.cache and aot_cache.is_enabled()
                if opts.cache and not aot_cache.is_enabled() then
                    print("hull build: AOT cache disabled via " ..
                          "HULL_NO_CACHE / HULL_NO_AOT_CACHE")
                end
                local cache_hits = 0
                local cache_writes = 0
                local unpatched_wamrc = false

                for _, wasm_path in ipairs(wasm_only) do
                    if unpatched_wamrc then break end
                    local rel = wasm_path:sub(#opts.app_dir + 2) -- e.g. "compute/score.wasm"
                    for _, arch in ipairs(targets) do
                        local aot_name = rel:gsub("%.wasm$", ".aot." .. arch) -- "compute/score.aot.x86_64"
                        local aot_path = tmpdir .. "/" .. aot_name
                        -- A committed one embedded under --trust-prebuilt-aot
                        -- takes the name: two entries of one name would not
                        -- start.
                        if prebuilt_aot[aot_name] then goto next_arch end
                        tool.mkdir(tmpdir .. "/compute")

                        local mem64 = is_memory64_wasm(wasm_path)

                        -- Cache lookup. Key folds in wasm content,
                        -- arch, memory64 flag, wamrc identity and the
                        -- flag set - anything that can change the AOT
                        -- bytes. Every flag set this arch may use is
                        -- looked up (a SIMD module is cached under the
                        -- set with --cpu, #1311).
                        local flag_sets = aot_flag_sets(arch)
                        local hit
                        if cache_enabled then
                            for _, fs in ipairs(flag_sets) do
                                local k = aot_cache.key(wasm_path, arch, mem64,
                                                        wamrc_id, fs)
                                if k and aot_cache.lookup(k, aot_path) then
                                    hit = true
                                    break
                                end
                            end
                        end

                        local ok
                        if hit then
                            cache_hits = cache_hits + 1
                            print("hull build: AOT " .. rel ..
                                  " -> " .. arch ..
                                  (mem64 and " (memory64)" or "") ..
                                  " [cache hit]")
                            ok = true
                        else
                            -- --enable-shared-heap: compute plugins that read a
                            -- mapped span or a compute.segment access a WAMR
                            -- shared heap at runtime; without it the AOT cannot
                            -- attach one and those reads come back as zeros
                            -- (the interpreter is unaffected). Safe for plugins
                            -- that use neither -- including Memory64 plugins on
                            -- Hull's 64-bit AOT targets: a heap-less shared-heap
                            -- mem64 AOT is safe (WAMR sets the UINT64_MAX sentinel
                            -- on 64-bit targets), confirmed by #336's isolation
                            -- experiment. So the SAME transparent flag applies to
                            -- wasm32 and mem64 alike.
                            -- Memory64 needs NO wamrc flag: wamrc auto-detects it
                            -- from the module's (memory i64) type. (There is no
                            -- --enable-memory64 flag in the vendored WAMR; passing
                            -- it prints usage and fails -- the #336 bug this fixes.)
                            print("hull build: AOT " .. rel ..
                                  " -> " .. arch ..
                                  (mem64 and " (memory64)" or ""))
                            local used_flags
                            for si, fs in ipairs(flag_sets) do
                                local wamrc_args = {wamrc, "--target=" .. arch}
                                for _, f in ipairs(fs) do
                                    wamrc_args[#wamrc_args + 1] = f
                                end
                                wamrc_args[#wamrc_args + 1] = "-o"
                                wamrc_args[#wamrc_args + 1] = aot_path
                                wamrc_args[#wamrc_args + 1] = wasm_path
                                if si > 1 then
                                    print("hull build: AOT " .. rel .. " -> " .. arch ..
                                          ": retrying with " .. fs[#fs] ..
                                          " (the module needs more than the generic CPU, e.g. SIMD)")
                                end
                                ok = tool.spawn(wamrc_args)
                                if ok then used_flags = fs; break end
                            end
                            -- An unpatched wamrc (no terminate-check stamp),
                            -- an older patched one (stamp version 1), or one
                            -- that ignored the bounds-check flags (audit 31):
                            -- the runtime refuses its code. Stop compiling AOT;
                            -- the modules ship as .wasm (interpreter).
                            local why = ok and aot_stamp_status(aot_path)
                            if why then
                                tool.remove_file(aot_path)
                                print("hull build: warning: " .. wamrc ..
                                      " is not Hull's current patched wamrc (" .. why ..
                                      "); skipping AOT - modules run in the " ..
                                      "interpreter. Install Hull's with " ..
                                      "`hull tools install wamrc` (or `make wamrc`).")
                                unpatched_wamrc = true
                                break
                            end
                            local key = ok and cache_enabled and used_flags and
                                aot_cache.key(wasm_path, arch, mem64, wamrc_id, used_flags)
                            if key then
                                if aot_cache.store(key, aot_path) then
                                    cache_writes = cache_writes + 1
                                end
                            end
                        end

                        -- Never embed an unstamped AOT, from wamrc or the cache.
                        local why = ok and aot_stamp_status(aot_path)
                        if why then
                            tool.remove_file(aot_path)
                            print("hull build: warning: not embedding AOT for " ..
                                  rel .. " (" .. why .. ")")
                            ok = false
                        end

                        if ok then
                            compute_aot[#compute_aot + 1] = {
                                path = aot_path,
                                entry_name = aot_name,
                            }
                        else
                            print("hull build: warning: AOT failed for " .. rel ..
                                  " (target " .. arch .. ")")
                        end
                        ::next_arch::
                    end
                end
                if #compute_aot > 0 then
                    print("hull build: " .. #compute_aot ..
                          " AOT module(s) compiled" ..
                          (cache_hits > 0
                              and (" (" .. cache_hits .. " from cache)")
                              or "") ..
                          (cache_writes > 0
                              and (", " .. cache_writes .. " written to cache")
                              or ""))
                end
            else
                print("hull build: warning: cannot detect target arch, skipping AOT")
            end
        else
            print("hull build: wamrc not found, skipping AOT (install with: make wamrc)")
        end
    end

    -- The compiler-free (emit) path is the default (docs/compiler_free_build.md
    -- "Rollout"). It can't cover every case yet, so auto-fall back to the C
    -- compiler when needed rather than erroring: a --with feature additionally
    -- codegens feature_registry.c (real code, varies by feature combo); cosmo/APE
    -- is a dual-arch link the emitter v1 doesn't drive; and it needs a resolvable
    -- linker. `--compiler[=X]` already forced the compiler path in parse_args.
    if opts.no_compiler then
        -- An unresolvable linker is NOT a fallback reason: both the emit path
        -- and the compiler path link through tool.linker now, so switching to
        -- the compiler can't rescue a missing linker. It's a hard error at the
        -- link step below, which also correctly surfaces an explicit
        -- --linker=<x> that failed to resolve instead of silently using cc.
        local fallback
        if opts.with and next(opts.with) then
            fallback = "a --with feature (needs a generated feature registry)"
        elseif is_cosmo then
            -- Say WHICH layer is dual-arch. `hull doctor` separately reports
            -- how many platform ARCHIVES this hull carries; this line is
            -- about the LINK, which for an APE fuses an x86_64 and an aarch64
            -- image into one file. Users read the two side by side and used to
            -- conclude their install was inconsistent.
            fallback = "a cosmo/APE target - the link fuses x86_64 + aarch64 "
                    .. "into one portable binary"
        end
        if fallback then
            print("hull build: using the C compiler (" .. fallback .. ")")
            opts.no_compiler = false
        end
    end

    local app_files = {
        lua         = lua_files,
        js          = js_files,
        json        = json_files,
        html        = html_files,
        static      = static_files,
        sql         = migration_files,
        compute     = compute_files,
        compute_aot = compute_aot,
        shaders     = shader_files,
        generated   = ctx.generated,
    }

    -- The invariant app_main trampoline source. On the default path it's
    -- written + compiled; on --no-compiler the bundled app_main.o (compiled
    -- from exactly this source) is used instead. Either way this string
    -- defines the sign payload's trampoline_hash (below), so the signature is
    -- byte-identical across both paths.
    local app_main = [[
extern int hl_app_run(int argc, char **argv);
int main(int argc, char **argv) { return hl_app_run(argc, argv); }
]]

    -- app_registry + app_main: either COMPILE them (default) or, with
    -- --no-compiler, EMIT app_registry.o directly and extract the bundled
    -- app_main.o - no C compiler. See docs/compiler_free_build.md.
    local ok
    if opts.no_compiler then
        local entries = collect_app_entries(opts.app_dir, app_files)
        local fmt, arch = compiler_free_target(opts)
        print(string.format("hull build: emitting app_registry.o (%s/%s, %d entries)...",
                             fmt, arch, #entries))
        local obj, emsg = tool.emit_app_registry(entries, fmt, arch)
        if not obj then
            tool.stderr("hull build: app_registry emit failed: " .. tostring(emsg) .. "\n")
            tool.rmdir(tmpdir); tool.exit(1)
        end
        write_file(tmpdir .. "/app_registry.o", obj)

        if opts.musl_dir then
            -- Cross-target (audit #4c): the bundled app_main.o is host-arch
            -- (Mach-O/arm64 or the host ELF), incompatible with the ELF/musl
            -- target - so compile the tiny entry trampoline FOR the target with
            -- the zig linker's zig (`zig cc --target=<triple> -c`). zig bundles
            -- clang + the target crt/libc headers, so no host toolchain and no
            -- second linker is involved. This is the one object obj_emit can't
            -- produce (it's compiled C, not an emitted data table).
            local zig = tool.find_tool and tool.find_tool("zig")
            if not zig or zig == "" then
                tool.stderr("hull build: --target=" .. opts.target
                    .. " compiles the entry trampoline for the target with zig,\n"
                    .. "which was not found. hint: `hull tools install zig`\n")
                tool.rmdir(tmpdir); tool.exit(1)
            end
            write_file(tmpdir .. "/app_main.c", app_main)
            local triple = target_spec(opts).triple
            -- Redirect zig's cache into the build tmpdir (under /tmp, which the
            -- tool-mode sandbox unveils rwcx); zig's default ~/.cache/zig /
            -- ./.zig-cache are NOT sandbox-writable, so a `zig cc -c` under the
            -- build sandbox fails AccessDenied without this. (#4c)
            local zcache = { ZIG_GLOBAL_CACHE_DIR = tmpdir .. "/zig-cache",
                             ZIG_LOCAL_CACHE_DIR = tmpdir .. "/zig-cache" }
            local am_argv = { zig, "cc", "--target=" .. triple, "-O2" }
            local cfp = cf_protection_flag(target_spec(opts))
            if cfp then am_argv[#am_argv + 1] = cfp end
            for _, x in ipairs({ "-c", tmpdir .. "/app_main.c",
                                 "-o", tmpdir .. "/app_main.o" }) do
                am_argv[#am_argv + 1] = x
            end
            local ok_am = tool.spawn(am_argv, zcache)
            if not ok_am then
                tool.stderr("hull build: failed to cross-compile app_main.o for "
                    .. triple .. " with zig\n")
                tool.rmdir(tmpdir); tool.exit(1)
            end
        else
            local am = tool.bundled_object("app_main")
            if not am then
                tool.stderr("hull build --no-compiler: this hull has no bundled app_main.o\n")
                tool.rmdir(tmpdir); tool.exit(1)
            end
            write_file(tmpdir .. "/app_main.o", am)
        end
    else
        -- Generate unified app_registry.c
        local registry_c = generate_app_registry(opts.app_dir, app_files)
        write_file(tmpdir .. "/app_registry.c", registry_c)

        -- app_main.c: hl_app_run is the slim app-runner entry (hull_serve
        -- only); it pulls none of the hull dev CLI, so a produced single-
        -- runtime app stays slim.
        write_file(tmpdir .. "/app_main.c", app_main)
    end

    -- Extract platform library (if embedded)
    -- Extract platform library + sig cross-check: see prepare_platform() above.
    local platform_lib, platform_dir, platform_sig_blob, platform_arch_hashes =
        prepare_platform(opts, tmpdir, cc, is_cosmo, flavor_asset)

    if not opts.no_compiler then
        -- A cosmo build on Windows fails here for one boring reason far more
        -- often than for a real compile error: cosmocc's driver is a
        -- `#!/bin/sh` script, Windows cannot execvp that, and hull reroutes it
        -- through a bundled busybox (src/hull/cap/tool.c). A cosmocc unpacked
        -- straight from cosmo.zip carries none, so every spawn fails and a
        -- bare "compilation failed" names the symptom, not the cause.
        local function compile_hint()
            if not is_cosmo then return end
            if not (tool.host_os and tool.host_os() == "windows") then return end
            tool.stderr("hint: on Windows hull runs cosmocc's #!/bin/sh driver "
                     .. "through a bundled busybox.exe.\n"
                     .. "      A cosmocc unpacked from cosmo.zip does not ship "
                     .. "one. Install the supported bundle:\n"
                     .. "        hull tools install cosmocc\n")
        end

        -- Compile
        print("hull build: compiling with " .. tool.compiler.name() .. "...")
        ok = tool.compiler.compile(tmpdir .. "/app_registry.c",
                                   tmpdir .. "/app_registry.o", tmpdir)
        if not ok then
            tool.stderr("hull build: compilation failed (app_registry.c)\n")
            compile_hint()
            tool.rmdir(tmpdir)
            tool.exit(1)
        end

        ok = tool.compiler.compile(tmpdir .. "/app_main.c",
                                   tmpdir .. "/app_main.o", nil)
        if not ok then
            tool.stderr("hull build: compilation failed (app_main.c)\n")
            compile_hint()
            tool.rmdir(tmpdir)
            tool.exit(1)
        end
    end

    -- Compose features (--with / inferred): see compose_features() above.
    local feature_objs, feature_libs, needs_base_group, composed_assets =
        compose_features(opts, tmpdir, platform_lib, is_cosmo, compute_files)

    -- Link
    print("hull build: linking...")
    -- Record any same-named debug sidecars that were ALREADY present, so the
    -- post-link tidy-up only ever moves what this link produced.
    local artifact_snapshot = snapshot_build_artifacts(opts)
    local platform_a = tmpdir .. "/libhull_platform.a"
    local link_objs = {tmpdir .. "/app_main.o", tmpdir .. "/app_registry.o"}
    for _, o in ipairs(feature_objs) do link_objs[#link_objs + 1] = o end
    -- A DB wire feature's archive references base symbols (tls_client, crypto)
    -- resolved from the platform lib. On GNU ld's one-pass link a later archive
    -- can't pull back into an earlier one, so wrap the platform lib + feature
    -- archives in --start-group/--end-group (ld iterates to a fixed point).
    -- GNU ld / lld only: macOS ld64 rescans archives natively AND rejects
    -- --start-group ("unknown option"), so it's gated off for a darwin target.
    -- Keyed on the TARGET format, not the host: a musl cross-build FROM macOS
    -- links an ELF target that DOES need --start-group (audit #4c).
    local target_is_darwin = target_spec(opts).fmt == "macho"
    local group = needs_base_group and not target_is_darwin
    local link_libs = {}
    if group then link_libs[#link_libs + 1] = "-Wl,--start-group" end
    link_libs[#link_libs + 1] = platform_a
    for _, l in ipairs(feature_libs) do link_libs[#link_libs + 1] = l end
    if group then link_libs[#link_libs + 1] = "-Wl,--end-group" end
    link_libs[#link_libs + 1] = "-lm"
    link_libs[#link_libs + 1] = "-lpthread"
    -- BOTH build paths link through the standalone linker vtable (tool.linker,
    -- a cc/ld driver) - the compiler vtable is compile-only now, so there is one
    -- code path for the `cc -o out objs libs` invocation. Both consume the same
    -- objects + libs.
    if not tool.linker or not tool.linker.is_available() then
        tool.stderr("hull build: no usable linker (need cc/gcc/clang on PATH, "
                    .. "or an installed --linker=<lld|zig|...>)\n")
        tool.rmdir(tmpdir)
        tool.exit(1)
    end
    if opts.no_compiler then
        -- Emit path may cross-target: pass the triple (nil for native) + the
        -- target format; only the zig backend consumes them (--target= + the
        -- format-correct link GC flag). docs/toolchain_free_build.md.
        local ts = target_spec(opts)
        ok = tool.linker.link(opts.output, link_objs, link_libs, ts.triple, ts.fmt)
    else
        -- Compiler path is native-only (--with features + cosmo are native), so
        -- it passes no triple/format.
        ok = tool.linker.link(opts.output, link_objs, link_libs)
    end
    if not ok then
        tool.stderr("hull build: linking failed\n")
        tool.rmdir(tmpdir)
        tool.exit(1)
    end

    -- Post-link verification (0.13.1 PR#1, defense in depth). The force-link
    -- anchor emitted in compose_features is the HARD guarantee (a missing bridge
    -- fails the link). This is a belt-and-suspenders symbol check that a produced
    -- cosmo web app got the STRONG per-runtime route wiring, not the weak no-op
    -- stub. It can never false-fail a good build: nm on the APE output usually
    -- can't parse it, so it prefers the x86_64 .dbg ELF sidecar, and it only
    -- fails the build when nm DEFINITIVELY shows a weak-only wire_routes_server;
    -- an unreadable/absent nm just skips the check.
    if is_cosmo then
        local vrt = fcompose.detect_app_rt(opts.app_dir)
        local vneeds_http = false
        if vrt then
            local mf = fcompose.extract_manifest(opts.app_dir)
            if mf then
                local r = tool.modules_resolve(mf, opts.flavor,
                                               with_feature_list(opts))
                vneeds_http = not (r and r.ok and r.needs_http == false)
            end
        end
        if vrt and vneeds_http then
            local dbg = opts.output .. ".dbg"
            local target = file_exists(dbg) and dbg or opts.output
            local nm_out = tool.spawn_read({ "nm", target })
            if nm_out and #nm_out > 0 then
                local function sym_state(name)  -- "strong" | "weak" | "absent"
                    local st = "absent"
                    for line in nm_out:gmatch("[^\n]+") do
                        local typ = line:match("^%x* ?(%a) " .. name .. "$")
                        if typ == "T" or typ == "t" then return "strong" end
                        if typ == "W" or typ == "w" then st = "weak" end
                    end
                    return st
                end
                local wr = "hl_" .. vrt .. "_wire_routes_server"
                if sym_state(wr) == "weak" then
                    tool.stderr("hull build: FATAL - produced cosmo app linked the "
                        .. "WEAK no-op " .. wr .. " (HTTP route wiring); it would "
                        .. "start but never serve. The HTTP bridge failed to "
                        .. "force-link.\n")
                    tool.rmdir(tmpdir); tool.exit(1)
                end
                if sym_state("hull_serve") == "weak" then
                    tool.stderr("hull build: FATAL - produced app linked the weak "
                        .. "hull_serve (no server loop).\n")
                    tool.rmdir(tmpdir); tool.exit(1)
                end
                local other = (vrt == "lua") and "js" or "lua"
                if sym_state("hl_" .. other .. "_wire_routes_server") == "strong" then
                    tool.stderr("hull build: warning - the opposite-runtime HTTP "
                        .. "bridge (hl_" .. other .. "_wire_routes_server) was also "
                        .. "pulled into a single-runtime app\n")
                end
                print("hull build: verified strong " .. vrt .. " HTTP route wiring")
            end
        end
    end

    -- Tidy the debug sidecars away AFTER the nm check above (which reads the
    -- .dbg ELF in place) so the project root is left holding exactly one
    -- obvious, shippable executable.
    local artifact_dir, artifact_n = relocate_build_artifacts(opts, artifact_snapshot)

    print("hull build: wrote " .. opts.output)
    if artifact_dir then
        print("hull build: moved " .. artifact_n .. " debug artifact(s) to "
              .. artifact_dir .. "/  (--keep-build-artifacts to disable)")
    end
    -- How to actually START it, spelled for THIS host. Neither PowerShell nor
    -- a POSIX shell searches the current directory, so printing the bare path
    -- would not be a runnable instruction.
    print("hull build: run it with  " .. render_exec(opts.output))

    -- Sign if requested
    if opts.sign then
        -- Find platform.sig. Search order:
        --   1. platform_dir - the dir we extracted the .a from
        --      (source-tree workflow: build/ on a hull-from-source).
        --   2. tmpdir/platform.sig - fallback when embedded extraction
        --      put the .a in tmpdir but the user pre-signed there.
        --   3. dirname(hull_exe)/platform.sig - when the user signed
        --      next to the hull binary itself.
        -- An explicit --platform-sig PATH comes first. Nothing relative to the
        -- working directory: ./build/platform.sig and ./platform.sig came
        -- from whatever repo was being built, so a cloned one supplied a
        -- "self-consistent VALID" platform layer under its own key. (A
        -- source-tree hull is build/hull, so build/platform.sig is step 3.)
        local platform_sig_path = opts.platform_sig
        if not platform_sig_path and platform_dir then
            platform_sig_path = platform_dir .. "platform.sig"
        end
        if not platform_sig_path or not file_exists(platform_sig_path) then
            if file_exists(tmpdir .. "/platform.sig") then
                platform_sig_path = tmpdir .. "/platform.sig"
            end
        end
        if not platform_sig_path or not file_exists(platform_sig_path) then
            local hull_dir = ""
            if __hull_exe then
                hull_dir = __hull_exe:match("(.*/)" ) or ""
            end
            if hull_dir ~= "" and file_exists(hull_dir .. "platform.sig") then
                platform_sig_path = hull_dir .. "platform.sig"
            end
        end

        local sign_ctx = {
            cc = cc,
            flavor = opts.flavor,
            features = with_feature_list(opts),
            binary_hash = nil,
            trampoline_hash = hex.encode(crypto.sha256(app_main)),
            platform_sig_path = platform_sig_path,
            -- v0.1.3 platform-sig chain. Populated by the cross-check
            -- block above. nil when --no-verify-platform was passed AND
            -- this hull has no embedded blob; an empty table when the
            -- flag was passed but a blob is available; populated when
            -- the cross-check actually ran.
            platform_sig_blob   = platform_sig_blob,
            platform_arch_hashes = platform_arch_hashes,
            -- Composed-feature attestations (issue #114): every archive
            -- whole-archived / linked into this app above, tagged by domain.
            -- sign_app groups these into package.sig.gethull.composed.
            composed_assets = composed_assets,
        }

        -- Compute binary_hash (SHA256 of the linked output binary), streamed
        -- in C: the binary can exceed the tool VM's 64 MB heap (a
        -- --with=duckdb app), which reading it whole would need.
        sign_ctx.binary_hash = tool.sha256_file(opts.output)
        -- Unhashed, package.sig had no binary_hash: the legacy shape with the
        -- new fields, which every reader refuses (audit 21).
        if type(sign_ctx.binary_hash) ~= "string" or sign_ctx.binary_hash == "" then
            sign_fail("hull build --sign: cannot hash " .. opts.output .. "\n",
                      tmpdir, opts.output)
        end

        -- Under pcall: an error raised inside (json.decode of a malformed
        -- platform.sig, a hash of a file that could not be read) skipped
        -- sign_fail and left the linked but unsigned binary at the output
        -- path - what #789 set out to stop, for its "cannot read" branch
        -- only (audit 20). sign_fail's own tool.exit is exit(): pcall does
        -- not catch it.
        local sok, serr = pcall(sign_app, opts.app_dir, opts.sign, sign_ctx, {
            js = js_files,
            json = json_files,
            lua = lua_files,
            migrations = migration_files,
            static = static_files,
            templates = html_files,
            compute = compute_files,
            shaders = shader_files,
            compute_aot = compute_aot,
            generated = ctx.generated,
        }, tmpdir, opts.output)
        if not sok then
            sign_fail("hull build --sign: " .. tostring(serr), tmpdir, opts.output)
        end
    end

    -- Cleanup
    tool.rmdir(tmpdir)
end

-- The tool dispatcher (src/hull/tool.c) invokes the returned main() only when
-- this module is the entry command it was asked to run. A module that is
-- require()'d as a dependency (e.g. by an app during manifest extraction in
-- the tool VM) hands its main() back but is never called, so it can't run
-- against the wrong argv.
return main
