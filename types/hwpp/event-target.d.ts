// SPDX-License-Identifier: AGPL-3.0-or-later
/** Opt-in synchronous standalone Event and EventTarget profile. */
interface EventInit {
    bubbles?: boolean;
    cancelable?: boolean;
    composed?: boolean;
}
interface Event {
    readonly NONE: 0;
    readonly CAPTURING_PHASE: 1;
    readonly AT_TARGET: 2;
    readonly BUBBLING_PHASE: 3;
    readonly type: string;
    readonly target: EventTarget | null;
    readonly srcElement: EventTarget | null;
    readonly currentTarget: EventTarget | null;
    readonly eventPhase: number;
    readonly bubbles: boolean;
    readonly cancelable: boolean;
    readonly composed: boolean;
    readonly defaultPrevented: boolean;
    readonly isTrusted: boolean;
    readonly timeStamp: number;
    cancelBubble: boolean;
    returnValue: boolean;
    composedPath(): EventTarget[];
    stopPropagation(): void;
    stopImmediatePropagation(): void;
    preventDefault(): void;
    initEvent(type: string, bubbles?: boolean, cancelable?: boolean): void;
}
declare var Event: {
    readonly prototype: Event;
    new(type: string, eventInitDict?: EventInit): Event;
    readonly NONE: 0;
    readonly CAPTURING_PHASE: 1;
    readonly AT_TARGET: 2;
    readonly BUBBLING_PHASE: 3;
};
interface EventListenerOptions { capture?: boolean; }
interface AddEventListenerOptions extends EventListenerOptions {
    once?: boolean;
    passive?: boolean;
}
type EventListener = ((event: Event) => void) | { handleEvent(event: Event): void };
interface EventTarget {
    addEventListener(type: string, callback: EventListener | null,
        options?: AddEventListenerOptions | boolean): void;
    removeEventListener(type: string, callback: EventListener | null,
        options?: EventListenerOptions | boolean): void;
    dispatchEvent(event: Event): boolean;
}
declare var EventTarget: {
    readonly prototype: EventTarget;
    new(): EventTarget;
};
interface CustomEventInit<T = unknown> extends EventInit { detail?: T; }
interface CustomEvent<T = unknown> extends Event {
    readonly detail: T;
    initCustomEvent(type: string, bubbles?: boolean, cancelable?: boolean, detail?: T): void;
}
declare var CustomEvent: {
    readonly prototype: CustomEvent;
    new<T = unknown>(type: string, init?: CustomEventInit<T>): CustomEvent<T>;
};
