// SPDX-License-Identifier: AGPL-3.0-or-later
/** Headers with optional Fetch guards. */
interface Headers extends Iterable<[string, string]> {
    append(name: string, value: string): void;
    delete(name: string): void;
    get(name: string): string | null;
    getSetCookie(): string[];
    has(name: string): boolean;
    set(name: string, value: string): void;
    entries(): IterableIterator<[string, string]>;
    keys(): IterableIterator<string>;
    values(): IterableIterator<string>;
    forEach(callback: (value: string, name: string, parent: Headers) => void, thisArg?: unknown): void;
}
type HeadersInit = Headers | Iterable<readonly [string, string]> | Record<string, string>;
declare var Headers: {
    readonly prototype: Headers;
    new(init?: HeadersInit): Headers;
};
