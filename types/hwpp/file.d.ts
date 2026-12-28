// SPDX-License-Identifier: AGPL-3.0-or-later
/** Opt-in File extension of the synchronous Blob foundation. */
interface FilePropertyBag extends BlobPropertyBag {
    lastModified?: number;
}
interface File extends Blob {
    readonly name: string;
    readonly lastModified: number;
}
declare var File: {
    readonly prototype: File;
    new(fileBits: Iterable<BlobPart>, fileName: string, options?: FilePropertyBag): File;
};
