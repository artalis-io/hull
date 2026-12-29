-- hull.encoding.file: synchronous File extension for Lua.
-- SPDX-License-Identifier: AGPL-3.0-or-later
local blob = require("hull.encoding.blob")

local time = require("hull.time")
local M, methods = {}, {}
local records = setmetatable({}, { __mode = "k" })
local mt = {
    __metatable = false,
    __index = function(self, key)
        local r = records[self]
        if not r then error("Invalid File receiver", 2) end
        if key == "size" or key == "type" then return r.blob[key] end
        if key == "name" or key == "lastModified" then return r[key] end
        return methods[key]
    end,
    __newindex = function() error("File is immutable", 2) end,
}

function M.new(bits, name, options)
    if type(bits) ~= "table" then error("File bits must be an array", 2) end
    if type(name) ~= "string" or not utf8.len(name) then
        error("File name must be UTF-8 text", 2)
    end
    if options ~= nil and type(options) ~= "table" then
        error("File options must be a table", 2)
    end
    options = options or {}
    local content = blob.new(bits, options)
    local modified = options.lastModified
    if modified == nil then modified = time.now_ms()
    else
        modified = tonumber(modified)
        if not modified then error("Invalid lastModified", 2) end
        if modified ~= modified or modified == math.huge or modified == -math.huge then
            modified = 0
        else modified = math.modf(modified) end
    end
    local self = setmetatable({}, mt)
    records[self] = { blob = content, name = name, lastModified = modified }
    blob._share_record(self, content)
    return self
end

function methods:slice(start, finish, content_type)
    local r = records[self]
    if not r then error("Invalid File receiver", 2) end
    return r.blob:slice(start, finish, content_type)
end

function methods:bytes()
    local r = records[self]
    if not r then error("Invalid File receiver", 2) end
    return r.blob:bytes()
end

if require("hull.encoding").utf8.new_decoder then
    function methods:text()
        local r = records[self]
        if not r then error("Invalid File receiver", 2) end
        return r.blob:text()
    end
end

function M._is_file(value)
    return records[value] ~= nil
end

return M
