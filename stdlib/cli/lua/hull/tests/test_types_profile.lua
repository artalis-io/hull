-- SPDX-License-Identifier: AGPL-3.0-or-later
-- Exercise the installer and its ownership ledger without touching the disk.
local install = require("hull.types")
local files, profile, link = {}, nil, nil
local fragment = "out/hull/web/probe.d.ts"
local record = "out/hull/.hull-types"
local count = 0
local function check(value)
    assert(value)
    count = count + 1
end
local function run(check_only)
    return pcall(install, { dir = ".", out = "out", check = check_only, quiet = true })
end
_G.tool = {
    types_files = function()
        return { { name = "hull/core.d.ts", body = "a" },
                 { name = "hull/web/probe.d.ts", body = "b" } }, "test", profile
    end,
    path_kind = function() return "dir" end,
    is_symlink = function(path) return path == link end,
    file_exists = function(path) return files[path] ~= nil end,
    read_file = function(path) return files[path] end,
    sha256_file = function(path) return files[path] end, -- distinct hex fixture bodies
    write_file = function(path, body) files[path] = body; return true end,
    remove_file = function(path) files[path] = nil; return true end,
    mkdir = function() return true end,
    exit = function() error("installer refused") end,
    stderr = function() end,
    escape = tostring
}
check(run())
check(files["out/hull/core.d.ts"] == "a" and files[fragment] == nil)
profile = { id = "test-v1", features = { probe = true } }
check(not run(true))
check(run())
check(files[fragment] == "b" and files[record]:find("profile test-v1", 1, true))
check(run(true))
profile.id = "test-v2"
check(not run(true))
profile.features = { missing = true }
check(not run())
profile = nil
files[fragment] = "c"
check(not run())
check(files[fragment] == "c")
files[fragment] = "b"
link = "out/hull/web"
check(not run())
link = nil
check(run())
check(not files[fragment] and not files[record]:find("profile ", 1, true))
check(run(true))
return { pass = count, fail = 0 }
