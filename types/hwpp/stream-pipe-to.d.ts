// SPDX-License-Identifier: AGPL-3.0-or-later
/** Experimental standalone ReadableStream.pipeTo profile. */
interface StreamPipeOptions {
    preventClose?: boolean;
    preventAbort?: boolean;
    preventCancel?: boolean;
    signal?: AbortSignal;
}
interface ReadableStream<T = unknown> {
    pipeTo(destination: WritableStream<T>, options?: StreamPipeOptions): Promise<void>;
}
