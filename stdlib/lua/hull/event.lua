-- Synchronous standalone event dispatch for Lua. No cancellation linkage.
-- SPDX-License-Identifier: AGPL-3.0-or-later
local M = {}
local event_records = setmetatable({}, { __mode = "k" })
local target_records = setmetatable({}, { __mode = "k" })
local Event, Target = {}, {}

local function event_state(value)
    local state = event_records[value]
    if not state then error("Invalid event", 3) end
    return state
end

local function target_state(value)
    local state = target_records[value]
    if not state then error("Invalid event target", 3) end
    return state
end

function M.event(kind, options)
    if type(kind) ~= "string" then error("Event type must be text", 2) end
    options = options or {}
    if type(options) ~= "table" then error("Event options must be a table", 2) end
    local value = setmetatable({}, { __index = Event, __metatable = false })
    event_records[value] = {
        type = kind, bubbles = not not options.bubbles,
        cancelable = not not options.cancelable, canceled = false,
        stopped = false, immediate = false, dispatching = false,
    }
    return value
end

function Event:type() return event_state(self).type end
function Event:target() return event_state(self).target end
function Event:current_target() return event_state(self).current end
function Event:default_prevented() return event_state(self).canceled end
function Event:prevent_default()
    local state = event_state(self)
    if state.cancelable and not state.passive then state.canceled = true end
end
function Event:stop_propagation() event_state(self).stopped = true end
function Event:stop_immediate_propagation()
    local state = event_state(self)
    state.stopped, state.immediate = true, true
end

function M.target()
    local value = setmetatable({}, { __index = Target, __metatable = false })
    target_records[value] = {}
    return value
end

function Target:add_listener(kind, callback, options)
    local list = target_state(self)
    if type(kind) ~= "string" or type(callback) ~= "function" then
        error("Listener requires a type and function", 2)
    end
    options = options or {}
    if type(options) ~= "table" then error("Listener options must be a table", 2) end
    if options.signal ~= nil then error("AbortSignal listeners are unavailable", 2) end
    local capture = not not options.capture
    for _, item in ipairs(list) do
        if item.type == kind and item.callback == callback and item.capture == capture then
            return
        end
    end
    list[#list + 1] = { type = kind, callback = callback, capture = capture,
        once = not not options.once, passive = not not options.passive }
end

function Target:remove_listener(kind, callback, options)
    local list = target_state(self)
    options = options or {}
    if type(options) ~= "table" then error("Listener options must be a table", 2) end
    local capture = not not options.capture
    for i, item in ipairs(list) do
        if item.type == kind and item.callback == callback and item.capture == capture then
            item.removed = true
            table.remove(list, i)
            return
        end
    end
end

-- Returns the uncanceled result and any listener errors, preserving dispatch.
function Target:dispatch(event)
    local list, state = target_state(self), event_state(event)
    if state.dispatching then error("Event is already dispatching", 2) end
    state.dispatching, state.target, state.current = true, self, self
    state.immediate, state.stopped = false, false
    local snapshot, errors = {}, {}
    for i, item in ipairs(list) do snapshot[i] = item end
    for _, item in ipairs(snapshot) do
        if state.immediate then break end
        if not item.removed and item.type == state.type then
            if item.once then self:remove_listener(item.type, item.callback,
                { capture = item.capture }) end
            state.passive = item.passive
            local ok, err = pcall(item.callback, event)
            state.passive = false
            if not ok then errors[#errors + 1] = err end
        end
    end
    state.current, state.dispatching = nil, false
    return not state.canceled, errors
end

return M
