// SPDX-License-Identifier: AGPL-3.0-or-later
/** Fixed private backing stores only. Only UTF-8 labels are recognized. */
interface TextDecoderOptions { fatal?: boolean; ignoreBOM?: boolean }
interface TextDecodeOptions { stream?: boolean }
interface TextDecoder {
    readonly encoding: "utf-8";
    readonly fatal: boolean;
    readonly ignoreBOM: boolean;
    decode(input?: ArrayBuffer | ArrayBufferView<ArrayBuffer>, options?: TextDecodeOptions): string;
}
declare var TextDecoder: {
    readonly prototype: TextDecoder;
    new(label?: string, options?: TextDecoderOptions): TextDecoder;
};
