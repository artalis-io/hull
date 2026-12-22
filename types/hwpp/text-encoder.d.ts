// SPDX-License-Identifier: AGPL-3.0-or-later
/** Hull fixed private backing-store profile. No shared or resizable destinations. */
interface TextEncoderEncodeIntoResult { read: number; written: number }
interface TextEncoder {
    readonly encoding: "utf-8";
    encode(input?: string): Uint8Array<ArrayBuffer>;
    encodeInto(source: string, destination: Uint8Array<ArrayBuffer>): TextEncoderEncodeIntoResult;
}
declare var TextEncoder: {
    readonly prototype: TextEncoder;
    new(): TextEncoder;
};
