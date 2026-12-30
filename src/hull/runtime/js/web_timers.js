// SPDX-License-Identifier: AGPL-3.0-or-later
((schedule, clear, microtask) => {
    "use strict";
    const receiver = globalThis;
    function timer(callback, delay, args, repeat) {
        if (typeof callback !== "function") throw new TypeError("Expected callback");
        return schedule(() => Reflect.apply(callback, receiver, args), delay >> 0, repeat);
    }
    function setTimeout(callback, delay = 0, ...args) {
        return timer(callback, delay, args, false);
    }
    function setInterval(callback, delay = 0, ...args) {
        return timer(callback, delay, args, true);
    }
    function clearTimeout(id = 0) { clear(id >> 0); }
    function clearInterval(id = 0) { clear(id >> 0); }
    function queueMicrotask(callback) {
        if (typeof callback !== "function") throw new TypeError("Expected callback");
        microtask(callback);
    }
    const api = {setTimeout, setInterval, clearTimeout, clearInterval, queueMicrotask};
    for (const [name, value] of Object.entries(api))
        Object.defineProperty(receiver, name, {value});
})
