// SPDX-License-Identifier: AGPL-3.0-or-later
function usv(value) {
    const s = string(value);
    return s.replace(/[\uD800-\uDFFF]/gu, "\uFFFD");
}
function required(args, n) {
    if (args.length < n) throw new TypeError("Missing argument");
}
function form(s) {
    return encodeURIComponent(s).replace(/[!'()~]/g, c =>
        "%" + c.charCodeAt(0).toString(16).toUpperCase()).replace(/%20/g, "+");
}
function serialize(list) {
    return list.map(([k,v]) => form(k) + "=" + form(v)).join("&");
}
function checkList(list) {
    if (list.length > 4096) throw new RangeError("Too many query parameters");
    let n = 0;
    for (const [k,v] of list) n += k.length + v.length;
    if (n > 65536) throw new RangeError("Query too large");
    return list;
}
function parseForm(s) {
    const list = [];
    for (const pair of s.replace(/\+/g, " ").split("&")) {
        if (!pair) continue;
        const i = pair.indexOf("=");
        list.push(i < 0 ? [decode(pair), ""] : [decode(pair.slice(0,i)), decode(pair.slice(i+1))]);
        if (list.length > 4096) throw new RangeError("Too many query parameters");
    }
    return checkList(list);
}
// A live URL list's update callback captures its URL slot, which in
// turn holds this list. Keep the cycle local to the list for QuickJS GC.
let state;
function commit(s,list) {
    checkList(list);
    if (s.update) s.update(serialize(list));
    s.list = list;
}
function* iterate(s, index) {
    for (let i=0; i<s.list.length; i++) {
        const pair = s.list[i];
        yield index === undefined ? pair.slice() : pair[index];
    }
}
class URLSearchParams {
    #state;
    static { state = p => p.#state; }
    constructor(init = "") {
        let list = [];
        let size = 0;
        function add(k,v) {
            size += k.length + v.length;
            if (size > 65536 || list.length >= 4096) throw new RangeError("Query too large");
            list.push([k,v]);
        }
        if (init === null) {
            list = [];
        } else if (typeof init !== "object" && typeof init !== "function") {
            list = parseForm(usv(init).replace(/^\?/, ""));
        } else if (init[Symbol.iterator] != null) {
            for (const item of init) {
                if (Object(item) !== item) throw new TypeError("Expected pair");
                const pair = [];
                for (const v of item) {
                    if (pair.length === 2) throw new TypeError("Expected pair");
                    pair.push(usv(v));
                }
                if (pair.length !== 2) throw new TypeError("Expected pair");
                add(pair[0],pair[1]);
            }
        } else {
            const record = new Map();
            for (const k of Object.keys(init)) record.set(usv(k),usv(init[k]));
            for (const [k,v] of record) add(k,v);
        }
        this.#state = {list};
    }
    get size() { return state(this).list.length; }
    append(name,value) {
        const s = state(this);
        required(arguments,2);
        const pair = [usv(name),usv(value)];
        commit(s,s.list.concat([pair]));
    }
    delete(name,value = undefined) {
        const s = state(this);
        required(arguments,1);
        const k = usv(name), v = value === undefined ? undefined : usv(value);
        commit(s,s.list.filter(p => p[0] !== k || (v !== undefined && p[1] !== v)));
    }
    get(name) {
        const s = state(this);
        required(arguments,1);
        const k = usv(name), pair = s.list.find(p => p[0] === k);
        return pair ? pair[1] : null;
    }
    getAll(name) {
        const s = state(this);
        required(arguments,1);
        const k = usv(name);
        return s.list.filter(p => p[0] === k).map(p => p[1]);
    }
    has(name,value = undefined) {
        const s = state(this);
        required(arguments,1);
        const k = usv(name), v = value === undefined ? undefined : usv(value);
        return s.list.some(p => p[0] === k && (v === undefined || p[1] === v));
    }
    set(name,value) {
        const s = state(this);
        required(arguments,2);
        const k = usv(name), v = usv(value), list = [];
        let found = false;
        for (const p of s.list) {
            if (p[0] !== k) list.push(p);
            else if (!found) { list.push([k,v]); found = true; }
        }
        if (!found) list.push([k,v]);
        commit(s,list);
    }
    sort() {
        const s = state(this);
        commit(s,s.list.slice().sort((a,b) => a[0]<b[0] ? -1 : a[0]>b[0] ? 1 : 0));
    }
    toString() { return serialize(state(this).list); }
    entries() { return iterate(state(this)); }
    keys() { return iterate(state(this),0); }
    values() { return iterate(state(this),1); }
    forEach(callback, thisArg = undefined) {
        const s = state(this);
        if (typeof callback !== "function") throw new TypeError("Expected callback");
        for (const [k,v] of iterate(s)) Reflect.apply(callback,thisArg,[v,k,this]);
    }
}
Object.defineProperty(URLSearchParams.prototype, Symbol.iterator,
    {value: URLSearchParams.prototype.entries, writable: true, configurable: true});
expose(URLSearchParams);
