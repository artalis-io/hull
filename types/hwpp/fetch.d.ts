// SPDX-License-Identifier: AGPL-3.0-or-later
/** Experimental server Fetch profile. Network operations require hull/http-client. */
interface FetchBodyTypes { basic: string }
type BodyInit = FetchBodyTypes[keyof FetchBodyTypes] | Blob | ArrayBuffer | ArrayBufferView | URLSearchParams | ReadableStream<Uint8Array>;
interface Body {
    readonly body: ReadableStream<Uint8Array> | null;
    readonly bodyUsed: boolean;
    arrayBuffer(): Promise<ArrayBuffer>;
    bytes(): Promise<Uint8Array>;
    text(): Promise<string>;
    json(): Promise<unknown>;
    blob(): Promise<Blob>;
}
interface RequestInit {
    method?: string;
    mode?: "no-cors" | "cors" | "same-origin";
    signal?: AbortSignal | null;
    headers?: HeadersInit;
    body?: BodyInit | null;
}
interface Request extends Body {
    readonly method: string;
    readonly url: string;
    readonly headers: Headers;
    readonly signal: AbortSignal;
    readonly mode: NonNullable<RequestInit["mode"]>;
    clone(): Request;
}
declare var Request: {
    readonly prototype: Request;
    new(input: Request | URL | string, init?: RequestInit): Request;
};
interface ResponseInit { status?: number; statusText?: string; headers?: HeadersInit; }
interface Response extends Body {
    readonly url: string;
    readonly status: number;
    readonly statusText: string;
    readonly headers: Headers;
    readonly ok: boolean;
    clone(): Response;
}
interface ResponseConstructor {
    readonly prototype: Response;
    new(body?: BodyInit | null, init?: ResponseInit): Response;
    json(data: unknown, init?: ResponseInit): Response;
}
declare var Response: ResponseConstructor;
declare function fetch(input: Request | URL | string, init?: RequestInit): Promise<Response>;
