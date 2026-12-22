// SPDX-License-Identifier: AGPL-3.0-or-later
/** Experimental tee for default streams and enabled byte streams. */
interface ReadableStream<T = unknown> {
    tee(): [ReadableStream<T>, ReadableStream<T>];
}
