-- hull.encoding.form_data: ordered standalone entries for Lua.
-- SPDX-License-Identifier: AGPL-3.0-or-later
local blob = require("hull.encoding.blob")
local file = require("hull.encoding.file")

local M, methods = {}, {}
local records = setmetatable({}, { __mode = "k" })
local mt = { __metatable = false, __index = methods }

local function text(value)
    if type(value) ~= "string" or not utf8.len(value) then
        error("FormData name and text values must be UTF-8", 3)
    end
    return value
end

local function rows(self)
    local r = records[self]
    if not r then error("Invalid FormData receiver", 3) end
    return r
end

local function entry(name, value, filename)
    name = text(name)
    if blob._is_blob(value) then
        if filename ~= nil then filename = text(filename)
        elseif file._is_file(value) then return { name, value }
        else filename = "blob" end
        local options = { type = value.type }
        if file._is_file(value) then options.lastModified = value.lastModified end
        value = file.new({ value }, filename, options)
    else
        if filename ~= nil then error("Filename requires a Blob", 3) end
        value = text(value)
    end
    return { name, value }
end

function M.new()
    local self = setmetatable({}, mt)
    records[self] = {}
    return self
end

function methods:append(name, value, filename)
    local r = rows(self)
    r[#r + 1] = entry(name, value, filename)
end

function methods:set(name, value, filename)
    local r, e = rows(self), entry(name, value, filename)
    local first
    local i = 1
    while i <= #r do
        if r[i][1] == e[1] then
            if first then table.remove(r, i)
            else first = i; i = i + 1 end
        else i = i + 1 end
    end
    if first then r[first] = e else r[#r + 1] = e end
end

function methods:delete(name)
    local r, key = rows(self), text(name)
    for i = #r, 1, -1 do
        if r[i][1] == key then table.remove(r, i) end
    end
end

function methods:get(name)
    local r, key = rows(self), text(name)
    for _, e in ipairs(r) do if e[1] == key then return e[2] end end
    return nil
end

function methods:get_all(name)
    local r, key, out = rows(self), text(name), {}
    for _, e in ipairs(r) do if e[1] == key then out[#out + 1] = e[2] end end
    return out
end

function methods:has(name)
    return self:get(name) ~= nil
end

function methods:entries()
    local r, index = rows(self), 0
    return function()
        index = index + 1
        if r[index] then return r[index][1], r[index][2] end
    end
end

return M
