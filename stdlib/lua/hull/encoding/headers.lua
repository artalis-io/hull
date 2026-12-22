-- hull.encoding.headers: standalone, opt-in Fetch header list for Lua.
-- SPDX-License-Identifier: AGPL-3.0-or-later

local M, methods = {}, {}
local states = setmetatable({}, { __mode = "k" })
local MAX_FIELD, MAX_ITEMS, MAX_BYTES = 65536, 4096, 262144
local token = "^[!#$%%&'*+%.%^_`|~0-9A-Za-z%-]+$"

local function tostring_idl(value)
    local kind = type(value)
    if kind == "string" then return value end
    if kind == "number" or kind == "boolean" then return tostring(value) end
    if kind == "nil" then return "null" end
    error("Header field must be a scalar value", 3)
end

local function bytes(value)
    local text = tostring_idl(value)
    if #text > MAX_FIELD * 2 then error("Header field too large", 3) end
    local out = {}
    local ok = pcall(function()
        for _, point in utf8.codes(text) do
            if point > 255 then error("Header is not a ByteString") end
            out[#out + 1] = string.char(point)
        end
    end)
    if not ok then error("Header is not a ByteString", 3) end
    if #out > MAX_FIELD then error("Header field too large", 3) end
    return table.concat(out)
end

local function text(raw)
    local out = {}
    for i = 1, #raw do out[i] = utf8.char(raw:byte(i)) end
    return table.concat(out)
end

local function name_of(value)
    local name = bytes(value)
    if not name:match(token) then error("Invalid header name", 3) end
    return name
end

local function value_of(value)
    local normalized = bytes(value):gsub("^[\t\n\r ]+", ""):gsub("[\t\n\r ]+$", "")
    if normalized:find("[\0\n\r]") then error("Invalid header value", 3) end
    return normalized
end

local function state(self)
    local s = states[self]
    if not s then error("Invalid Headers receiver", 3) end
    return s
end

local function commit(s, list)
    if #list > MAX_ITEMS then error("Too many headers", 3) end
    local total = 0
    for _, pair in ipairs(list) do
        total = total + #pair[1] + #pair[2]
        if total > MAX_BYTES then error("Headers too large", 3) end
    end
    s.list, s.total, s.version = list, total, s.version + 1
end

local function append(s, name, value)
    if #s.list >= MAX_ITEMS then error("Too many headers", 3) end
    local total = s.total + #name + #value
    if total > MAX_BYTES then error("Headers too large", 3) end
    -- Only lowercase names are observable through iteration and lookup.
    s.list[#s.list + 1] = {name, value}
    s.total, s.version = total, s.version + 1
end

local function combined(list, key)
    local values = {}
    for _, pair in ipairs(list) do
        if pair[1]:lower() == key then values[#values + 1] = pair[2] end
    end
    if #values == 0 then return nil end
    return table.concat(values, ", ")
end

local function sorted(list)
    local names, groups, out = {}, {}, {}
    for _, pair in ipairs(list) do
        local key = pair[1]:lower()
        if not groups[key] then
            names[#names + 1] = key
            groups[key] = {}
        end
        local values = groups[key]
        values[#values + 1] = pair[2]
    end
    table.sort(names)
    for _, key in ipairs(names) do
        if key == "set-cookie" then
            for _, value in ipairs(groups[key]) do out[#out + 1] = {key, value} end
        else
            out[#out + 1] = {key, table.concat(groups[key], ", ")}
        end
    end
    return out
end

function M.new(init)
    local self = setmetatable({}, { __index = methods })
    local s = { list = {}, total = 0, version = 0 }
    if init ~= nil then
        local other = states[init]
        if other then
            for _, pair in ipairs(sorted(other.list)) do append(s, pair[1], pair[2]) end
        elseif type(init) ~= "table" then
            error("Headers init must be a table", 2)
        elseif #init > 0 then
            for _, pair in ipairs(init) do
                if type(pair) ~= "table" or #pair ~= 2 then error("Expected header pair", 2) end
                append(s, name_of(pair[1]), value_of(pair[2]))
            end
        else
            -- Lua maps do not expose insertion order. Use pair arrays when
            -- constructor order matters; map keys are sorted for stability.
            local keys = {}
            for key in pairs(init) do keys[#keys + 1] = key end
            table.sort(keys, function(a, b) return tostring(a) < tostring(b) end)
            for _, key in ipairs(keys) do append(s, name_of(key), value_of(init[key])) end
        end
    end
    states[self] = s
    return self
end

function methods:append(name, value)
    local s = state(self)
    if value == nil then error("Missing argument", 2) end
    append(s, name_of(name), value_of(value))
end

function methods:delete(name)
    local s, key = state(self), name_of(name):lower()
    local list = {}
    for _, pair in ipairs(s.list) do
        if pair[1]:lower() ~= key then list[#list + 1] = pair end
    end
    commit(s, list)
end

function methods:get(name)
    local raw = combined(state(self).list, name_of(name):lower())
    return raw and text(raw) or nil
end

function methods:get_set_cookie()
    local out = {}
    for _, pair in ipairs(state(self).list) do
        if pair[1]:lower() == "set-cookie" then out[#out + 1] = text(pair[2]) end
    end
    return out
end

function methods:has(name)
    local key = name_of(name):lower()
    for _, pair in ipairs(state(self).list) do
        if pair[1]:lower() == key then return true end
    end
    return false
end

function methods:set(name, value)
    local s = state(self)
    if value == nil then error("Missing argument", 2) end
    name, value = name_of(name), value_of(value)
    local key, list, found = name:lower(), {}, false
    for _, pair in ipairs(s.list) do
        if pair[1]:lower() ~= key then list[#list + 1] = pair
        elseif not found then list[#list + 1] = {pair[1], value}; found = true end
    end
    if not found then list[#list + 1] = {name, value} end
    commit(s, list)
end

function methods:entries()
    local s, index, version, projection = state(self), 0, -1, {}
    return function()
        index = index + 1
        if version ~= s.version then
            projection, version = sorted(s.list), s.version
        end
        local pair = projection[index]
        if pair then return pair[1], text(pair[2]) end
    end
end

function methods:keys()
    local next_pair = self:entries()
    return function() local name = next_pair(); return name end
end

function methods:values()
    local next_pair = self:entries()
    return function() local _, value = next_pair(); return value end
end

function methods:for_each(callback)
    if type(callback) ~= "function" then error("Expected callback", 2) end
    for name, value in self:entries() do callback(value, name, self) end
end

return M
