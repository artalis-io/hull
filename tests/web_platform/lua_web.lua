-- SPDX-License-Identifier: AGPL-3.0-or-later
local count, decoder, headers, params, blob, file, form = ...
local prefix = "hull.encoding"
local modules = {"headers", "url_search_params", "blob", "file", "form_data"}
if count == 0 then
    assert(not pcall(require, prefix))
    for _, name in ipairs(modules) do
        assert(not pcall(require, prefix .. "." .. name), name)
    end
    return
end
if count == 1 then
    assert(not pcall(require, "hull.time"))
    file, form = false, false
end
local enc = require(prefix)
local flags = {headers, params, blob, file, form}
local loaded = {}
for i, name in ipairs(modules) do
    local ok, m = pcall(require, prefix .. "." .. name)
    assert(ok == flags[i], name .. " " .. tostring(m))
    if ok then loaded[name] = m end
end
assert((enc.utf8.new_decoder ~= nil) == decoder)
assert(enc.utf8.decode("\xff") == nil)
assert(not pcall(require, "hull.encoding._native"))

if decoder then
    local bom = "\xef\xbb\xbf"
    local d = enc.utf8.new_decoder()
    local more = {stream=true}
    assert(d:decode("\xef", more) == "")
    assert(d:decode("\xbb\xbf\xe2", more) == "")
    assert(d:decode("\x82\xac") == "€")
    assert(d:decode(bom .. "ok") == "ok")
    assert(enc.utf8.new_decoder({ignore_bom=true}):decode(bom) == bom)
    assert(d:decode("\xf0\x9f", more) == "" and d:decode() == "�")
    assert(d:decode("\xe2(\xa1") == "�(�")
    local strict = enc.utf8.new_decoder({fatal=true})
    assert(strict:decode("\xe0", more) == "")
    local result, reason = strict:decode("\x80", more)
    assert(result == nil and reason == "invalid_utf8")
    assert(strict:decode(bom .. "next") == "next")
    assert(not pcall(strict.decode, {}, ""))
end

if headers then
    local h = loaded.headers.new({{"X-Z", " a "}, {"x-z", "b"}, {"A", "ÿ"}})
    assert(h:get("X-z") == "a, b" and h:get("a") == "ÿ")
    h:append("Set-Cookie", "a=1")
    h:append("set-cookie", "b=2")
    assert(table.concat(h:get_set_cookie(), "|") == "a=1|b=2")
    local iter = h:entries()
    assert(iter() == "a")
    h:set("b", "second")
    assert(iter() == "b")
    assert(not pcall(h.set, h, "x-z", "a\rb"))
    assert(not pcall(h.set, h, "x-z", "€"))
    assert(not pcall(h.append, h, "bad name", "x"))
    assert(h:get("x-z") == "a, b")
    h:set("X-Z", "new")
    assert(h:get("x-z") == "new")
    h:delete("A")
    assert(not h:has("a"))
end

if params then
    local p = loaded.url_search_params.new("?z=a+b&x=%FF&z=%2B&bare")
    assert(p:get("x") == "�" and p:get("bare") == "")
    assert(table.concat(p:get_all("z"), "|") == "a b|+")
    p:sort()
    assert(tostring(p) == "bare=&x=%EF%BF%BD&z=a+b&z=%2B")
    p:delete("z", "+")
    assert(p:size() == 3 and not p:has("z", "+"))
    local u = loaded.url_search_params.new({{"\u{e000}", "1"}, {"😀", "2"}})
    u:sort()
    assert(u:keys()() == "😀")
end

if blob then
    local b = loaded.blob.new({"a", loaded.blob.bytes("\0\xff"), "z"}, {type="TEXT/PLAIN"})
    assert(b.type == "text/plain" and b.size == 4)
    assert(b:slice(1, -1):bytes() == "\0\xff")
    assert(b:bytes() == "a\0\xffz")
    assert(not pcall(loaded.blob.new, {"\xff"}))
    assert((b.text ~= nil) == decoder)
    if decoder then
        assert(b:text() == "a\0�z")
        local raw = loaded.blob.bytes
        assert(loaded.blob.new({raw("\xe2"), raw("\x82\xac")}):text() == "€")
    end
    if file then
        local f = loaded.file.new({b}, "x", {lastModified=17, type=b.type})
        assert(f.lastModified == 17 and f:bytes() == b:bytes())
        assert(f:slice(-1):bytes() == "z")
        if decoder then assert(f:text() == b:text()) end
        local ok, timed = pcall(loaded.file.new, {}, "auto")
        assert(ok and timed.lastModified > 0)
        if form then
            local data = loaded.form_data.new()
            data:append("x", "1")
            data:append("y", f)
            data:append("x", "2")
            assert(table.concat(data:get_all("x")) == "12")
            data:set("x", "3")
            assert(data:get("x") == "3" and data:get("y") == f)
            data:set("y", f, "renamed")
            assert(data:get("y").name == "renamed" and data:get("y").lastModified == 17)
            assert(data:get("y"):bytes() == b:bytes())
            if count == 2 then
                data:append("upload", b)
                assert(data:get("upload").name == "blob")
            end
            data:delete("x")
            assert(not data:has("x"))
        end
    end
end

-- Exercise the bounds once, after all admitted modules are loaded.
if count ~= 2 then return end
if headers then
    local h = loaded.headers.new()
    for i = 1, 4096 do h:append("x", "v") end
    assert(not pcall(h.append, h, "overflow", "v") and not h:has("overflow"))
    h:set("x", "kept")
    assert(not pcall(h.set, h, "x", string.rep("a", 65537)))
    assert(h:get("x") == "kept")
end
if params then
    local p = loaded.url_search_params.new(string.rep("x=1&", 4096))
    assert(not pcall(p.append, p, "overflow", "v") and p:size() == 4096)
    if decoder then
        -- Percent decoding preserves BOM. Compare each possible byte at
        -- several continuation positions with the native UTF-8 reader.
        local d = enc.utf8.new_decoder({ignore_bom=true})
        for _, head in ipairs({"", "\xc2", "\xe0", "\xed", "\xef\xbb", "\xf0", "\xf4"}) do
            for b = 0, 255 do
                local raw = head .. string.char(b) .. "\x80\x80!"
                local encoded = raw:gsub(".", function(c) return string.format("%%%02X", c:byte()) end)
                assert(loaded.url_search_params.new("x=" .. encoded):get("x") == d:decode(raw))
            end
        end
    end
end
if blob then
    local limit = 4 * 1024 * 1024
    local b = loaded.blob.new({loaded.blob.bytes(string.rep("a", limit))})
    assert(b.size == limit and b:slice(-2):bytes() == "aa")
    assert(not pcall(loaded.blob.new, {b, "!"}))
end
