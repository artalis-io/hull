// SPDX-License-Identifier: AGPL-3.0-or-later
/** Experimental standalone abort profile. Native request abandonment is separate. */
interface AddEventListenerOptions { signal?: AbortSignal; }
interface AbortSignal extends EventTarget {
    readonly aborted: boolean;
    readonly reason: any;
    onabort: ((this: AbortSignal, event: Event) => void) | null;
    throwIfAborted(): void;
}
declare var AbortSignal: {
    readonly prototype: AbortSignal;
    abort(reason?: any): AbortSignal;
    any(signals: Iterable<AbortSignal>): AbortSignal;
    timeout(milliseconds: number): AbortSignal;
};
interface AbortController {
    readonly signal: AbortSignal;
    abort(reason?: any): void;
}
declare var AbortController: {
    readonly prototype: AbortController;
    new(): AbortController;
};
