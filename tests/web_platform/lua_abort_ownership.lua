-- SPDX-License-Identifier: AGPL-3.0-or-later
-- Run from the repository root with the vendored Lua 5.4 test launcher.
package.path = "./stdlib/lua/?.lua;" .. package.path
package.preload["hull.encoding._native"] = function()
    return { dom_exception = true }
end

local abort = require("hull.abort")
local mode = audit_mode
assert(mode == "rooted" or mode == "control")
local controller = mode == "rooted" and abort.controller() or nil
local root = controller and controller.signal or nil
local order = {}
if root then
    local first = abort.any({ root })
    local second = abort.any({ root })
    local nested = abort.any({ first })
    local other = abort.controller()
    local multi = abort.any({ root, other.signal })
    first:add_listener("abort", function() order[#order + 1] = 1 end)
    second:add_listener("abort", function() order[#order + 1] = 2 end)
    nested:add_listener("abort", function() order[#order + 1] = 3 end)
    multi:add_listener("abort", function() order[#order + 1] = 4 end)
    -- Keep the live dependents through collection and propagation checks.
    _G.audit_live = { first, second, nested, multi, other }
end
collectgarbage("collect")
local before = collectgarbage("count")
for _ = 1, 20000 do
    if root then abort.any({ root }) else abort.any({}) end
end
collectgarbage("collect")
local retained = collectgarbage("count") - before
print(string.format("lua_abort_audit50.discarded_children_collect mode=%s retained_kib=%.1f", mode, retained))
assert(retained < (root and 4096 or 256),
       "lua_abort_audit50.discarded_children_collect: discarded signals remain owned")
if root then
    print("lua_abort_audit50.live_order_and_first_reason")
    controller:abort("stop")
    audit_live[5]:abort("later")
    for i = 1, 4 do
        assert(audit_live[i]:aborted() and audit_live[i]:reason() == "stop",
               "lua_abort_audit50.live_order_and_first_reason: wrong terminal state")
        assert(order[i] == i,
               "lua_abort_audit50.live_order_and_first_reason: delivery order changed")
    end
    assert(#order == 4,
           "lua_abort_audit50.live_order_and_first_reason: delivery order changed")
end
