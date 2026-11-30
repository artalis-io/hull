-- An absolute, read-only fs grant (fs_policy.h HL_FS_ROOT_ABSOLUTE): the
-- directory comes from the environment so the test can place it anywhere.
local fs = require("hull.fs")
local env = require("hull.env")
app.manifest({
    modules = { "hull/fs@1", "hull/env@1" },
    env = { "FS_ABS_DIR" },
    fs = { read = { "@@DIR@@/conf/", "@@DIR@@/one.json" }, write = { "out/" } },
})
-- fs.* return nil, err on a refusal (and may raise): both print ERR.
local function try(label, f)
    local ok, v, e = pcall(f)
    if not ok then v, e = nil, v end
    if v == nil or v == false then
        print(label .. "=ERR " .. (tostring(e or "refused"):gsub("\n", " ")))
    else
        print(label .. "=" .. tostring(v))
    end
end
app.main(function()
    local d = env.get("FS_ABS_DIR")
    try("conf", function() return fs.read(d .. "/conf/a.json") end)
    try("one", function() return fs.read(d .. "/one.json") end)
    try("other", function() return fs.read(d .. "/other.json") end)
    try("list", function() local n = 0 for _ in pairs(fs.list(d .. "/conf")) do n = n + 1 end return n end)
    try("write", function() return fs.write(d .. "/conf/new.json", "x") end)
    return 0
end)
