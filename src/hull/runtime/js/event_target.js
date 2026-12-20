// SPDX-License-Identifier: AGPL-3.0-or-later
// Standalone synchronous DOM Event and EventTarget. No AbortSignal linkage.
(() => {
    "use strict";
    const events = new WeakMap();
    const targets = new WeakMap();
    const domString = value => "".concat(value);
    const bool = value => !!value;
    const state = value => {
        const s = events.get(value);
        if (!s) throw new TypeError("Invalid Event receiver");
        return s;
    };
    // DOM marks isTrusted [LegacyUnforgeable]: one shared getter is installed
    // as a non-configurable own property on every Event instance.
    const isTrustedGetter = Object.getOwnPropertyDescriptor({
        get isTrusted() { state(this); return false; }
    }, "isTrusted").get;
    const listeners = value => {
        const s = targets.get(value);
        if (!s) throw new TypeError("Invalid EventTarget receiver");
        return s;
    };
    function option(value, field) {
        return typeof value === "boolean" ? (field === "capture" && value)
            : value == null ? false : bool(value[field]);
    }
    class Event {
        constructor(type, init = {}) {
            if (arguments.length === 0) throw new TypeError("Event type is required");
            const name = domString(type);
            const o = init == null ? {} : Object(init);
            const bubbles = bool(o.bubbles);
            const cancelable = bool(o.cancelable);
            const composed = bool(o.composed);
            events.set(this, { type: name, bubbles, cancelable, composed,
                target: null, currentTarget: null, phase: 0, dispatching: false,
                stopped: false, immediate: false, canceled: false,
                passive: false, initialized: true, timeStamp: Date.now() });
            Object.defineProperty(this, "isTrusted", {
                get: isTrustedGetter, enumerable: true, configurable: false
            });
        }
        get type() { return state(this).type; }
        get target() { return state(this).target; }
        get srcElement() { return state(this).target; }
        get currentTarget() { return state(this).currentTarget; }
        get eventPhase() { return state(this).phase; }
        get bubbles() { return state(this).bubbles; }
        get cancelable() { return state(this).cancelable; }
        get composed() { return state(this).composed; }
        get defaultPrevented() { return state(this).canceled; }
        get timeStamp() { return state(this).timeStamp; }
        get cancelBubble() { return state(this).stopped; }
        set cancelBubble(v) { if (bool(v)) state(this).stopped = true; }
        get returnValue() { return !state(this).canceled; }
        set returnValue(v) { if (!bool(v)) this.preventDefault(); }
        composedPath() {
            const s = state(this);
            return s.dispatching ? [s.target] : [];
        }
        stopPropagation() { state(this).stopped = true; }
        stopImmediatePropagation() {
            const s = state(this); s.stopped = true; s.immediate = true;
        }
        preventDefault() {
            const s = state(this);
            if (s.cancelable && !s.passive) s.canceled = true;
        }
        initEvent(type, bubbles = false, cancelable = false) {
            const s = state(this);
            if (arguments.length === 0) throw new TypeError("Event type is required");
            const name = domString(type);
            const newBubbles = bool(bubbles);
            const newCancelable = bool(cancelable);
            if (s.dispatching) return;
            s.type = name;
            s.bubbles = newBubbles; s.cancelable = newCancelable;
            s.target = null; s.currentTarget = null; s.phase = 0;
            s.stopped = false; s.immediate = false; s.canceled = false;
            s.initialized = true;
        }
    }
    for (const [name, value] of Object.entries({ NONE: 0, CAPTURING_PHASE: 1,
        AT_TARGET: 2, BUBBLING_PHASE: 3 })) {
        Object.defineProperty(Event, name, { value, enumerable: true });
        Object.defineProperty(Event.prototype, name, { value, enumerable: true });
    }
    class EventTarget {
        constructor() { targets.set(this, []); }
        addEventListener(type, callback, options = {}) {
            const list = listeners(this);
            if (arguments.length < 2) throw new TypeError("Listener callback is required");
            const name = domString(type);
            if (callback != null && typeof callback !== "function" && typeof callback !== "object")
                throw new TypeError("Listener must be callable or an object");
            const capture = option(options, "capture");
            const once = option(options, "once");
            const passive = option(options, "passive");
            if (options != null && typeof options !== "boolean" && options.signal !== undefined)
                throw new TypeError("AbortSignal listeners are unavailable in this profile");
            if (callback == null) return;
            if (list.some(x => !x.removed && x.type === name &&
                    x.callback === callback && x.capture === capture)) return;
            list.push({ type: name, callback, capture, once, passive, removed: false });
        }
        removeEventListener(type, callback, options = {}) {
            const list = listeners(this);
            if (arguments.length < 2) throw new TypeError("Listener callback is required");
            const name = domString(type);
            if (callback != null && typeof callback !== "function" && typeof callback !== "object")
                throw new TypeError("Listener must be callable or an object");
            const capture = option(options, "capture");
            if (callback == null) return;
            const index = list.findIndex(x => !x.removed && x.type === name &&
                x.callback === callback && x.capture === capture);
            if (index >= 0) { list[index].removed = true; list.splice(index, 1); }
        }
        dispatchEvent(event) {
            const list = listeners(this);
            const s = state(event);
            if (s.dispatching || !s.initialized)
                throw new Error("Event is already dispatching or uninitialized");
            s.dispatching = true; s.target = this; s.currentTarget = this;
            s.phase = 2; s.stopped = false; s.immediate = false;
            // Snapshot membership. Removals still take effect; additions wait.
            const snapshot = list.slice();
            try {
                for (const item of snapshot) {
                    if (s.immediate) break;
                    if (item.removed || item.type !== s.type) continue;
                    if (item.once) {
                        item.removed = true;
                        const index = list.indexOf(item);
                        if (index >= 0) list.splice(index, 1);
                    }
                    s.passive = item.passive;
                    try {
                        if (typeof item.callback === "function") item.callback.call(this, event);
                        else {
                            const method = item.callback.handleEvent;
                            if (typeof method === "function") method.call(item.callback, event);
                        }
                    } catch (error) {
                        // DOM reports listener exceptions without aborting dispatch.
                        console.error(error);
                    } finally { s.passive = false; }
                }
            } finally {
                s.currentTarget = null; s.phase = 0; s.dispatching = false;
            }
            return !s.canceled;
        }
    }
    for (const C of [Event, EventTarget]) {
        for (const name of Object.getOwnPropertyNames(C.prototype)) {
            if (name === "constructor") continue;
            const descriptor = Object.getOwnPropertyDescriptor(C.prototype, name);
            Object.defineProperty(C.prototype, name, { ...descriptor, enumerable: true });
        }
        Object.defineProperty(C.prototype, Symbol.toStringTag,
            { value: C.name, configurable: true });
        Object.defineProperty(globalThis, C.name,
            { value: C, configurable: true, writable: true });
    }
})();
