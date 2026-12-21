-- hull.encoding.blob: synchronous immutable Blob foundation for Lua.
-- SPDX-License-Identifier: AGPL-3.0-or-later
local native = require("hull.encoding._native")
if not native.blob_charge then error("Blob feature disabled", 2) end

local M, methods = {}, {}
local records = setmetatable({}, { __mode = "k" })
local raw_bytes = setmetatable({}, { __mode = "k" })
local MAX_BYTES = 4 * 1024 * 1024
local mt = {
    __metatable = false,
    __index = function(self, key)
        local r = records[self]
        if not r then error("Invalid Blob receiver", 2) end
        if key == "size" then return r.size end
        if key == "type" then return r.type end
        return methods[key]
    end,
    __newindex = function() error("Blob is immutable", 2) end,
}

local function media(value)
    if value == nil then return "" end
    local s = tostring(value)
    for i = 1, #s do
        local b = s:byte(i)
        if b < 32 or b > 126 then return "" end
    end
    return s:lower()
end

local function check_text(s)
    if type(s) ~= "string" then error("Expected text", 3) end
    if not utf8.len(s) then error("Invalid UTF-8 text", 3) end
    return s
end

local function from_parts(parts, options)
    if parts == nil then parts = {} end
    if type(parts) ~= "table" then error("Blob parts must be an array", 3) end
    if options ~= nil and type(options) ~= "table" then error("Blob options must be a table", 3) end
    options = options or {}
    local endings = options.endings or "transparent"
    if endings ~= "transparent" and endings ~= "native" then error("Invalid endings", 3) end
    local out, size = {}, 0
    for _, value in ipairs(parts) do
        local owned = records[value]
        if owned then
            for _, p in ipairs(owned.parts) do
                local len = p[3] - p[2]
                if size + len > MAX_BYTES then error("Blob exceeds byte limit", 3) end
                out[#out + 1], size = p, size + len
            end
        else
            local bytes = raw_bytes[value]
            if not bytes then
                bytes = check_text(value)
                if endings == "native" then bytes = bytes:gsub("\r\n", "\n"):gsub("\r", "\n") end
            end
            if size + #bytes > MAX_BYTES then error("Blob exceeds byte limit", 3) end
            native.blob_charge(#bytes)
            out[#out + 1], size = { bytes, 0, #bytes }, size + #bytes
        end
    end
    return { parts = out, size = size, type = media(options.type) }
end

function M.bytes(value)
    if type(value) ~= "string" then error("Expected byte string", 2) end
    local wrapper = {}
    raw_bytes[wrapper] = value
    return setmetatable(wrapper, { __metatable = false })
end

function M.new(parts, options)
    local r = from_parts(parts, options)
    local self = setmetatable({}, mt)
    records[self] = r
    return self
end

-- File objects retain a Blob record as a shared immutable part source.
-- The source must be a live Blob; this does not copy or expose backing bytes.
function M._share_record(target, source)
    local r = records[source]
    if type(target) ~= "table" or not r or records[target] then
        error("Invalid Blob record share", 2)
    end
    records[target] = r
end

-- Internal semantic type check for FormData. It does not expose backing bytes.
function M._is_blob(value)
    return records[value] ~= nil
end

function methods:slice(start, finish, content_type)
    local r = records[self]
    if not r then error("Invalid Blob receiver", 2) end
    local function clamp(x, default)
        if x == nil then return default end
        if type(x) ~= "number" then error("Slice offset must be a number", 3) end
        if x ~= x then x = 0 end
        if x == math.huge then return r.size end
        if x == -math.huge then return 0 end
        x = math.modf(x)
        return math.min(math.max(x < 0 and r.size + x or x, 0), r.size)
    end
    local lo = clamp(start, 0)
    local hi = math.max(lo, clamp(finish, r.size))
    local out, cursor = {}, 0
    for _, p in ipairs(r.parts) do
        local len = p[3] - p[2]
        local a = math.max(lo - cursor, 0)
        local b = math.min(hi - cursor, len)
        if b > a then out[#out + 1] = { p[1], p[2] + a, p[2] + b } end
        cursor = cursor + len
        if cursor >= hi then break end
    end
    local value = setmetatable({}, mt)
    records[value] = { parts = out, size = hi - lo, type = media(content_type) }
    return value
end

function methods:bytes()
    local r = records[self]
    if not r then error("Invalid Blob receiver", 2) end
    native.blob_charge(r.size)
    local chunks = {}
    for i, part in ipairs(r.parts) do
        chunks[i] = part[1]:sub(part[2] + 1, part[3])
    end
    return table.concat(chunks)
end

local new_decoder = require("hull.encoding").utf8.new_decoder
if new_decoder then
    function methods:text()
        return new_decoder():decode(methods.bytes(self))
    end
end

return M
