// SPDX-License-Identifier: AGPL-3.0-or-later
/** Opt-in File API. Stream and text methods follow their runtime dependencies. */
type BlobPart = ArrayBuffer | ArrayBufferView | Blob | string;
interface BlobPropertyBag {
    endings?: "transparent" | "native";
    type?: string;
}
interface Blob {
    bytes(): Promise<Uint8Array>;
    arrayBuffer(): Promise<ArrayBuffer>;
    readonly size: number;
    readonly type: string;
    slice(start?: number, end?: number, contentType?: string): Blob;
}
declare var Blob: {
    readonly prototype: Blob;
    new(blobParts?: Iterable<BlobPart>, options?: BlobPropertyBag): Blob;
};
