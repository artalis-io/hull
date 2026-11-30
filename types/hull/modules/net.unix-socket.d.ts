// hull:net:unix-socket - one request / response exchange over a Unix-domain
// socket the manifest's `net.unixSocket.paths` declares
// (docs/app_api_reference.md, "Unix-domain socket exchange").
declare module "hull:net:unix-socket" {
    /** What one exchange read: everything the peer wrote before it closed. */
    interface UnixExchangeResult {
        /** The answer as UTF-8 text (an invalid sequence reads as U+FFFD). */
        readonly text: string;
        /** The answer's bytes. */
        readonly bytes: ArrayBuffer;
    }

    /** Options for one exchange. */
    interface UnixExchangeOptions {
        /**
         * Written to the socket before reading (a string is sent as UTF-8), at
         * most 64 KiB. After a non-empty request the write side is shut, so
         * the peer reads EOF; with none, nothing is written or shut.
         */
        request?: string | ArrayBuffer | ArrayBufferView;
        /** The longest answer taken, 1 to 1048576 bytes (default 65536). */
        maxBytes?: number;
        /**
         * The whole exchange's deadline (connect, write, read to EOF), 1 to
         * 60000 ms (default 5000), never past what is left of the run's own.
         */
        timeoutMs?: number;
    }

    /** Unix-domain socket exchanges. */
    export const unixSocket: {
        /**
         * Connect to the socket at `path` - named in a `net.unixSocket.paths` entry's
         * own form, a `*` component filled in - write the request, read until
         * the peer closes, close.
         *
         * Throws, coded `denied` (with an own `path`), for a path no entry
         * admits or one that runs through a symbolic link; coded `busy` past
         * 16 exchanges in flight; coded `wait_refused` where the run may not
         * wait. A failed exchange rejects with an Error whose `code` is
         * `"connect_failed"`, `"timeout"`, `"too_large"` or `"io_error"`.
         */
        readonly exchange: (path: string, opts?: UnixExchangeOptions) => Promise<UnixExchangeResult>;
    };
}
