// hull:log - the app's log (each argument converted to a string, tagged [app]).
declare module "hull:log" {
    /** Logging to Hull's log. */
    export const log: {
        /** Log at INFO. */
        info(...args: unknown[]): void;
        /** Log at WARN. */
        warn(...args: unknown[]): void;
        /** Log at ERROR. */
        error(...args: unknown[]): void;
        /** Log at DEBUG. */
        debug(...args: unknown[]): void;
        /**
         * Write `obj` to stderr as ONE bare JSON object on its own line, with
         * no time, level or `[app]` prefix (for `journalctl -o cat | jq`).
         * Encoded by Hull from the object's own data properties (no getter,
         * `toJSON` or Proxy trap runs): plain objects and arrays, strings,
         * finite numbers (NaN / Infinity as null), BigInts (as digits),
         * booleans and null; an `undefined` property is left out. Throws
         * (TypeError) on an array or non-object record, a cycle, nesting past
         * 32, an accessor, or any other value; (RangeError) past 65536 bytes
         * of JSON or 65536 values. Filtered as an INFO record (`-l warn` hides
         * it).
         */
        record(obj: object): void;
    };
}
