-- SPDX-License-Identifier: AGPL-3.0-or-later
-- Idiomatic Lua counterpart of the standalone DOMException profile.
local native = require("hull.encoding._native")
if not native.dom_exception then error("DOMException feature disabled", 2) end

local M = {}
local states = setmetatable({}, {__mode = "k"})
local names = {
    "IndexSizeError", false, "HierarchyRequestError", "WrongDocumentError",
    "InvalidCharacterError", false, "NoModificationAllowedError", "NotFoundError",
    "NotSupportedError", "InUseAttributeError", "InvalidStateError", "SyntaxError",
    "InvalidModificationError", "NamespaceError", "InvalidAccessError", false,
    "TypeMismatchError", "SecurityError", "NetworkError", "AbortError",
    "URLMismatchError", "QuotaExceededError", "TimeoutError", "InvalidNodeTypeError",
    "DataCloneError"
}
local codes = {}
for i, name in ipairs(names) do if name then codes[name] = i end end

local prototype = {}
local exception_mt = {
    __index = function(self, key)
        local state = states[self]
        if not state then return nil end
        if key == "message" or key == "name" then return state[key] end
        if key == "code" then return codes[state.name] or 0 end
        return prototype[key]
    end,
    __newindex = function()
        error("DOMException properties are read-only", 2)
    end,
    __tostring = function(self)
        local state = states[self]
        if not state then return "DOMException" end
        if state.name == "" then return state.message end
        if state.message == "" then return state.name end
        return state.name .. ": " .. state.message
    end,
    __metatable = false,
}

local function scalar(value)
    local kind = type(value)
    if kind == "string" then return value end
    if kind == "number" or kind == "boolean" then return tostring(value) end
    error("DOMException field must be a scalar value", 3)
end

function M.new(message, name)
    if message == nil then message = "" end
    if name == nil then name = "Error" end
    local self = setmetatable({}, exception_mt)
    states[self] = {message = scalar(message), name = scalar(name)}
    return self
end

function M.is(value) return states[value] ~= nil end

function M.raise(message, name)
    error(M.new(message, name), 0)
end

return M
