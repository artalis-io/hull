-- SPDX-License-Identifier: AGPL-3.0-or-later
-- Idiomatic synchronous AbortController/AbortSignal counterpart for Lua.
local event = require("hull.event")
local dom_exception = require("hull.dom_exception")
local M = {}
local states = setmetatable({}, { __mode = "k" })
local Signal = {}
local Controller = {}

local function weak_dependents()
    return setmetatable({}, { __mode = "k" })
end

local function state(signal)
    local s = states[signal]
    if not s then error("Invalid abort signal", 3) end
    return s
end

local function new_signal()
    local signal = event.target()
    for name, method in pairs(Signal) do signal[name] = method end
    states[signal] = { aborted = false, reason = nil,
        roots = {}, dependents = weak_dependents(), next_order = 0,
        onabort = nil }
    return signal
end

local function reason_or_default(reason)
    return reason == nil and dom_exception.new("", "AbortError") or reason
end

local function signal_abort(signal, reason)
    local s = state(signal)
    if s.aborted then return end
    s.aborted, s.reason = true, reason
    local pending = {}
    for dependent, order in pairs(s.dependents) do
        local child = state(dependent)
        if not child.aborted then
            pending[#pending + 1] = { dependent, order }
        end
    end
    table.sort(pending, function(a, b) return a[2] < b[2] end)
    for _, item in ipairs(pending) do
        local child = state(item[1])
        child.aborted, child.reason = true, reason
    end
    for _, item in ipairs(pending) do
        local dependent = item[1]
        local child = state(dependent)
        for _, root in ipairs(child.roots) do
            state(root).dependents[dependent] = nil
        end
        child.roots = {}
    end
    s.dependents = weak_dependents()
    signal:dispatch(event.event("abort"))
    for _, item in ipairs(pending) do
        item[1]:dispatch(event.event("abort"))
    end
end

function Signal:aborted() return state(self).aborted end
function Signal:reason() return state(self).reason end
function Signal:throw_if_aborted()
    local s = state(self)
    if s.aborted then error(s.reason, 0) end
end
function Signal:set_onabort(callback)
    if callback ~= nil and type(callback) ~= "function" then
        error("onabort must be a function or nil", 2)
    end
    local s = state(self)
    if s.onabort then self:remove_listener("abort", s.onabort) end
    s.onabort = callback
    if callback then self:add_listener("abort", callback) end
end

function M.controller()
    return setmetatable({ signal = new_signal() }, { __index = Controller,
        __metatable = false })
end
function Controller:abort(reason)
    if type(self) ~= "table" or not states[self.signal] then
        error("Invalid abort controller", 2)
    end
    if not state(self.signal).aborted then
        signal_abort(self.signal, reason_or_default(reason))
    end
end
function M.abort(reason)
    local signal = new_signal()
    local s = state(signal)
    s.aborted, s.reason = true, reason_or_default(reason)
    return signal
end
function M.any(signals)
    if type(signals) ~= "table" then error("Signals must be a list", 2) end
    local result = new_signal()
    local r = state(result)
    for _, signal in ipairs(signals) do
        local s = state(signal)
        if s.aborted then
            r.aborted, r.reason = true, s.reason
            return result
        end
    end
    local seen = {}
    for _, signal in ipairs(signals) do
        local s = state(signal)
        local roots = #s.roots > 0 and s.roots or { signal }
        for _, root in ipairs(roots) do
            if not seen[root] then
                seen[root] = true
                r.roots[#r.roots + 1] = root
                local parent = state(root)
                parent.next_order = parent.next_order + 1
                parent.dependents[result] = parent.next_order
            end
        end
    end
    return result
end
function M.is_signal(value) return states[value] ~= nil end
return M
