// SPDX-License-Identifier: AGPL-3.0-or-later
/** Opt-in standalone FormData. The optional Fetch profile serializes entries as multipart data. */
type FormDataEntryValue = File | string;
interface FormData {
    append(name: string, value: string): void;
    append(name: string, value: Blob, fileName?: string): void;
    set(name: string, value: string): void;
    set(name: string, value: Blob, fileName?: string): void;
    delete(name: string): void;
    get(name: string): FormDataEntryValue | null;
    getAll(name: string): FormDataEntryValue[];
    has(name: string): boolean;
    entries(): IterableIterator<[string, FormDataEntryValue]>;
    keys(): IterableIterator<string>;
    values(): IterableIterator<FormDataEntryValue>;
    forEach(callback: (value: FormDataEntryValue, key: string, parent: FormData) => void,
        thisArg?: unknown): void;
    [Symbol.iterator](): IterableIterator<[string, FormDataEntryValue]>;
}
declare var FormData: {
    readonly prototype: FormData;
    new(): FormData;
};
