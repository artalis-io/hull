// SPDX-License-Identifier: AGPL-3.0-or-later
/** Experimental built-in WHATWG stream queueing strategies. */
interface QueuingStrategyInit {
    highWaterMark: number;
}
interface CountQueuingStrategy {
    readonly highWaterMark: number;
    readonly size: () => number;
}
declare var CountQueuingStrategy: {
    readonly prototype: CountQueuingStrategy;
    new(init: QueuingStrategyInit): CountQueuingStrategy;
};
interface ByteLengthQueuingStrategy {
    readonly highWaterMark: number;
    readonly size: (chunk: { readonly byteLength: number }) => number;
}
declare var ByteLengthQueuingStrategy: {
    readonly prototype: ByteLengthQueuingStrategy;
    new(init: QueuingStrategyInit): ByteLengthQueuingStrategy;
};
