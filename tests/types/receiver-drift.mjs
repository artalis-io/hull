// SPDX-License-Identifier: AGPL-3.0-or-later
// Emit assertions for real receiver shapes into the existing strict TS gate.
import { readFileSync } from "node:fs";

const probes = JSON.parse(readFileSync(process.argv[2], "utf8"));
const emit = console.log;
emit("type Exact<A, B> = (<T>() => T extends A ? 1 : 2) extends (<T>() => T extends B ? 1 : 2) ? true : false;");
emit("type Mutable<T> = { -readonly [P in keyof T]: T[P] };");

function receiver(id, type, props) {
    if (!props || !Object.keys(props).length) throw Error("missing producer " + id);
    const keys = Object.keys(props).map(JSON.stringify).join(" | ");
    emit(`export const ${id}Keys: Exact<keyof ${type}, ${keys}> = true;`);
    let i = 0;
    for (const [name, kind] of Object.entries(props)) {
        const key = JSON.stringify(name);
        const pick = `Pick<${type}, ${key}>`;
        const writable = !["getter", "readonly"].includes(kind);
        emit(`export const ${id}Write${i}: Exact<${pick}, Mutable<${pick}>> = ${writable};`);
        if (kind === "function") {
            emit(`export const ${id}Fn${i}: IsFn<NonNullable<${type}[${key}]>> = true;`);
        }
        i++;
    }
}

for (const label of ["ordinary", "binary", "multipart"]) {
    const { request, middleware, signal } = probes[label];
    // Test the conditions that make optional fields observable. Never silently
    // waive a new field on either side of the runtime/declaration comparison.
    const absent = label === "binary" ? '"multipart"' :
        label === "multipart" ? '"bodyBytes"' : '"multipart" | "bodyBytes"';
    const route = label === "multipart" ? "Hull.MultipartRequest" : "Hull.RouteRequest";
    receiver(label, `Omit<${route}, ${absent}>`, request);
    receiver(label + "Middleware", 'Omit<Hull.Request, "state" | "signal" | "bodyBytes" | "multipart">', middleware);
    receiver(label + "Signal", "Hull.RequestSignal", signal);
}
