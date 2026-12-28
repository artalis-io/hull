// SPDX-License-Identifier: AGPL-3.0-or-later
// Standalone DOM Event and EventTarget; signal-linked listeners are opt-in.
((ownerTag, ownerFailed) => {
    "use strict";
    const events = new WeakMap();
    const cleanupToken = {};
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
        get isTrusted() { return state(this).trusted; }
    }, "isTrusted").get;
    function option(value, field) {
        return typeof value === "boolean" ? (field === "capture" && value)
            : value == null ? false : bool(value[field]);
    }
    function removeItem(list, item) {
        if (item.removed) return;
        item.removed = true;
        const index = list.indexOf(item);
        if (index >= 0) list.splice(index, 1);
        if (item.signal && item.abortHook)
            nativeRemove.call(item.signal, "abort", item.abortHook);
        item.abortHook = null;
        item.signal = null;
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
                passive: false, trusted: false, initialized: true, timeStamp: Date.now() });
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
    const details = new WeakMap();
    const initEvent = Event.prototype.initEvent;
    class CustomEvent extends Event {
        constructor(type, init = {}) {
            if (!arguments.length) throw new TypeError("Event type is required");
            const name = domString(type);
            if (init != null && typeof init !== "object" && typeof init !== "function")
                throw new TypeError("Invalid CustomEventInit");
            super(name, init);
            const detail = init == null ? null : init.detail;
            details.set(this, detail === undefined ? null : detail);
        }
        get detail() {
            if (!details.has(this)) throw new TypeError("Invalid CustomEvent receiver");
            return details.get(this);
        }
        initCustomEvent(type, bubbles = false, cancelable = false, detail = null) {
            if (!details.has(this)) throw new TypeError("Invalid CustomEvent receiver");
            if (!arguments.length) throw new TypeError("Event type is required");
            const name = domString(type);
            if (state(this).dispatching) return;
            initEvent.call(this, name, bubbles, cancelable);
            details.set(this, detail);
        }
    }
    class EventTarget {
        // QuickJS marks WeakMap values strongly. Keep callback cycles on
        // their target so the cycle collector can release them together.
        #listeners = [];
        addEventListener(type, callback, options = {}) {
            const list = this.#listeners;
            if (arguments.length < 2) throw new TypeError("Listener callback is required");
            const name = domString(type);
            if (callback != null && typeof callback !== "function" && typeof callback !== "object")
                throw new TypeError("Listener must be callable or an object");
            const capture = option(options, "capture");
            const once = option(options, "once");
            const passive = option(options, "passive");
            const signal = options != null && typeof options !== "boolean"
                ? options.signal : undefined;
            if (signal === null) throw new TypeError("Signal must be an AbortSignal");
            if (signal !== undefined) {
                if (typeof globalThis.AbortSignal !== "function")
                    throw new TypeError("AbortSignal listeners are unavailable in this profile");
                const getter = Object.getOwnPropertyDescriptor(AbortSignal.prototype,
                    "aborted").get;
                if (getter.call(signal)) return;
            }
            if (callback == null) return;
            const prior = list.find(x => !x.removed && x.type === name &&
                x.callback === callback && x.capture === capture);
            if (prior) {
                if (prior.owner === null || !ownerFailed(prior.owner)) return;
                removeItem(list, prior);
            }
            const cleanup = arguments.length > 3 && arguments[3] === cleanupToken;
            const item = { type: name, callback, capture, once, passive,
                signal: null, abortHook: null, removed: false,
                owner: cleanup ? null : ownerTag() };
            list.push(item);
            if (signal !== undefined) {
                const hook = () => removeItem(list, item);
                item.signal = signal;
                item.abortHook = hook;
                try { nativeAdd.call(signal, "abort", hook, { once: true }, cleanupToken); }
                catch (error) { removeItem(list, item); throw error; }
            }
        }
        removeEventListener(type, callback, options = {}) {
            const list = this.#listeners;
            if (arguments.length < 2) throw new TypeError("Listener callback is required");
            const name = domString(type);
            if (callback != null && typeof callback !== "function" && typeof callback !== "object")
                throw new TypeError("Listener must be callable or an object");
            const capture = option(options, "capture");
            if (callback == null) return;
            const index = list.findIndex(x => !x.removed && x.type === name &&
                x.callback === callback && x.capture === capture);
            if (index >= 0) removeItem(list, list[index]);
        }
        dispatchEvent(event) {
            const list = this.#listeners;
            const s = state(event);
            if (s.dispatching || !s.initialized) {
                const message = "Event is already dispatching or uninitialized";
                if (typeof DOMException === "function")
                    throw new DOMException(message, "InvalidStateError");
                throw new Error(message);
            }
            s.dispatching = true; s.target = this; s.currentTarget = this;
            s.phase = 2; s.stopped = false; s.immediate = false;
            // Snapshot membership. Removals still take effect; additions wait.
            const snapshot = list.slice();
            try {
                for (const item of snapshot) {
                    if (s.immediate) break;
                    if (item.removed || item.type !== s.type) continue;
                    if (item.owner !== null && ownerFailed(item.owner)) {
                        removeItem(list, item);
                        continue;
                    }
                    if (item.once) {
                        removeItem(list, item);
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
    const nativeAdd = EventTarget.prototype.addEventListener;
    const nativeRemove = EventTarget.prototype.removeEventListener;
    for (const C of [Event, CustomEvent, EventTarget]) {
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
    // Returned only to the native installer; no application-visible token or
    // property can forge a trusted event.
    return type => {
        const event = new Event(type);
        state(event).trusted = true;
        return event;
    };
})
