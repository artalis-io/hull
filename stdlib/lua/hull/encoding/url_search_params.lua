-- SPDX-License-Identifier: AGPL-3.0-or-later
-- Ordered, standalone application/x-www-form-urlencoded parameter list.

local M, methods = {}, {}
local states = setmetatable({}, { __mode = "k" })
local MAX_ITEMS, MAX_UNITS = 4096, 65536
local replacement = utf8.char(0xfffd)

local function tostring_idl(value)
    local kind = type(value)
    if kind == "string" then return value end
    if kind == "number" or kind == "boolean" then return tostring(value) end
    if kind == "nil" then return "null" end
    error("Query field must be a scalar value", 3)
end

local function utf8_replace(raw)
    local out, point, needed, seen, lo, hi = {}, 0, 0, 0, 0x80, 0xbf
    local i = 1
    while i <= #raw do
        local b = raw:byte(i)
        if needed == 0 then
            if b <= 0x7f then out[#out + 1] = string.char(b)
            elseif b >= 0xc2 and b <= 0xdf then
                point, needed, seen = b & 0x1f, 1, 0
            elseif b >= 0xe0 and b <= 0xef then
                point, needed, seen = b & 0x0f, 2, 0
                lo, hi = b == 0xe0 and 0xa0 or 0x80, b == 0xed and 0x9f or 0xbf
            elseif b >= 0xf0 and b <= 0xf4 then
                point, needed, seen = b & 0x07, 3, 0
                lo, hi = b == 0xf0 and 0x90 or 0x80, b == 0xf4 and 0x8f or 0xbf
            else out[#out + 1] = replacement end
            i = i + 1
        elseif b < lo or b > hi then
            out[#out + 1] = replacement
            point, needed, seen, lo, hi = 0, 0, 0, 0x80, 0xbf
            -- Reprocess the current byte as a possible leading byte.
        else
            point, seen, lo, hi = (point << 6) | (b & 0x3f), seen + 1, 0x80, 0xbf
            if seen == needed then
                out[#out + 1] = utf8.char(point)
                point, needed, seen = 0, 0, 0
            end
            i = i + 1
        end
    end
    if needed ~= 0 then out[#out + 1] = replacement end
    return table.concat(out)
end

local function units(s)
    local n = 0
    for _, point in utf8.codes(s) do n = n + (point > 0xffff and 2 or 1) end
    return n
end

local function check(list)
    if #list > MAX_ITEMS then error("Too many query parameters", 3) end
    local n = 0
    for _, pair in ipairs(list) do
        n = n + units(pair[1]) + units(pair[2])
        if n > MAX_UNITS then error("Query too large", 3) end
    end
end

local function pct_decode(raw)
    raw = raw:gsub("%+", " "):gsub("%%(%x%x)", function(hex)
        return string.char(tonumber(hex, 16))
    end)
    return utf8_replace(raw)
end

local function parse(raw)
    if raw:sub(1, 1) == "?" then raw = raw:sub(2) end
    local list = {}
    for part in (raw .. "&"):gmatch("(.-)&") do
        if part ~= "" then
            local equal = part:find("=", 1, true)
            local name = equal and part:sub(1, equal - 1) or part
            local value = equal and part:sub(equal + 1) or ""
            list[#list + 1] = {pct_decode(name), pct_decode(value)}
            if #list > MAX_ITEMS then error("Too many query parameters", 3) end
        end
    end
    check(list)
    return list
end

local function form(s)
    return (s:gsub(".", function(b)
        local n = b:byte()
        if n >= 0x30 and n <= 0x39 or n >= 0x41 and n <= 0x5a or
           n >= 0x61 and n <= 0x7a or b == "*" or b == "-" or
           b == "." or b == "_" then return b end
        if b == " " then return "+" end
        return string.format("%%%02X", n)
    end))
end

local function encode(list)
    local out = {}
    for _, pair in ipairs(list) do
        out[#out + 1] = form(pair[1]) .. "=" .. form(pair[2])
    end
    return table.concat(out, "&")
end

local function state(self)
    local s = states[self]
    if not s then error("Invalid URLSearchParams receiver", 3) end
    return s
end

local function commit(s, list)
    check(list)
    s.list, s.version = list, s.version + 1
end

local function utf16_before(a, b)
    local aa, bb = {}, {}
    for _, point in utf8.codes(a) do
        if point > 0xffff then
            point = point - 0x10000
            aa[#aa + 1], aa[#aa + 2] = 0xd800 + (point >> 10), 0xdc00 + (point & 0x3ff)
        else aa[#aa + 1] = point end
    end
    for _, point in utf8.codes(b) do
        if point > 0xffff then
            point = point - 0x10000
            bb[#bb + 1], bb[#bb + 2] = 0xd800 + (point >> 10), 0xdc00 + (point & 0x3ff)
        else bb[#bb + 1] = point end
    end
    for i = 1, math.min(#aa, #bb) do
        if aa[i] ~= bb[i] then return aa[i] < bb[i] end
    end
    return #aa < #bb
end

function M.new(init)
    local list = {}
    if init == nil then init = "" end
    if type(init) ~= "table" then
        list = parse(tostring_idl(init))
    elseif states[init] then
        for _, pair in ipairs(states[init].list) do
            list[#list + 1] = {pair[1], pair[2]}
        end
    elseif #init > 0 then
        for _, pair in ipairs(init) do
            if type(pair) ~= "table" or #pair ~= 2 then error("Expected pair", 2) end
            list[#list + 1] = {utf8_replace(tostring_idl(pair[1])), utf8_replace(tostring_idl(pair[2]))}
        end
    else
        local keys = {}
        for key in pairs(init) do keys[#keys + 1] = key end
        table.sort(keys, function(a, b) return tostring(a) < tostring(b) end)
        for _, key in ipairs(keys) do
            list[#list + 1] = {utf8_replace(tostring_idl(key)), utf8_replace(tostring_idl(init[key]))}
        end
    end
    check(list)
    local self = setmetatable({}, {__index = methods, __tostring = function(x) return methods.to_string(x) end})
    states[self] = {list = list, version = 0}
    return self
end

function methods:size() return #state(self).list end

function methods:append(name, value)
    if value == nil then error("Missing argument", 2) end
    local s = state(self)
    local list = {table.unpack(s.list)}
    list[#list + 1] = {utf8_replace(tostring_idl(name)), utf8_replace(tostring_idl(value))}
    commit(s, list)
end

function methods:delete(name, value)
    local s, list = state(self), {}
    name = utf8_replace(tostring_idl(name))
    if value ~= nil then value = utf8_replace(tostring_idl(value)) end
    for _, pair in ipairs(s.list) do
        if pair[1] ~= name or value ~= nil and pair[2] ~= value then list[#list + 1] = pair end
    end
    commit(s, list)
end

function methods:get(name)
    name = utf8_replace(tostring_idl(name))
    for _, pair in ipairs(state(self).list) do
        if pair[1] == name then return pair[2] end
    end
    return nil
end

function methods:get_all(name)
    name = utf8_replace(tostring_idl(name))
    local out = {}
    for _, pair in ipairs(state(self).list) do
        if pair[1] == name then out[#out + 1] = pair[2] end
    end
    return out
end

function methods:has(name, value)
    name = utf8_replace(tostring_idl(name))
    if value ~= nil then value = utf8_replace(tostring_idl(value)) end
    for _, pair in ipairs(state(self).list) do
        if pair[1] == name and (value == nil or pair[2] == value) then return true end
    end
    return false
end

function methods:set(name, value)
    if value == nil then error("Missing argument", 2) end
    local s, list, found = state(self), {}, false
    name, value = utf8_replace(tostring_idl(name)), utf8_replace(tostring_idl(value))
    for _, pair in ipairs(s.list) do
        if pair[1] ~= name then list[#list + 1] = pair
        elseif not found then list[#list + 1] = {name, value}; found = true end
    end
    if not found then list[#list + 1] = {name, value} end
    commit(s, list)
end

function methods:sort()
    local s, list = state(self), {}
    for i, pair in ipairs(s.list) do list[i] = {pair = pair, index = i} end
    table.sort(list, function(a, b)
        if a.pair[1] == b.pair[1] then return a.index < b.index end
        return utf16_before(a.pair[1], b.pair[1])
    end)
    local ordered = {}
    for i, entry in ipairs(list) do ordered[i] = entry.pair end
    commit(s, ordered)
end

function methods:to_string() return encode(state(self).list) end

function methods:entries()
    local s, index = state(self), 0
    return function()
        index = index + 1
        local pair = s.list[index]
        if pair then return pair[1], pair[2] end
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
