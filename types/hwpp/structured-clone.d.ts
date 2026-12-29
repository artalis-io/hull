// SPDX-License-Identifier: AGPL-3.0-or-later
/** Experimental same-realm cloning. Only fixed-length ArrayBuffers transfer. */
interface StructuredSerializeOptions {
    transfer?: ArrayBuffer[];
}
declare function structuredClone<T>(value: T, options?: StructuredSerializeOptions): T;
