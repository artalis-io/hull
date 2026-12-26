// SPDX-License-Identifier: AGPL-3.0-or-later
/** Experimental default-stream tee. Byte streams are unsupported. */
interface ReadableStream<T = unknown> {
    tee(): [ReadableStream<T>, ReadableStream<T>];
}
