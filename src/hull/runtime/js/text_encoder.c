/* Synchronous private-buffer TextEncoder. SPDX-License-Identifier: AGPL-3.0-or-later */
#include "internal.h"
#include "hull/shared/work_charge.h"
#include <limits.h>
#include <string.h>

#ifdef HL_ENABLE_TEXT_ENCODER
/* This closure is evaluated before application code and global lockdown.
 * No writable buffer or intrinsic is obtained via a caller's properties. */
static const char bootstrap[] =
"(convert => {\n"
"  const descriptor = Object.getOwnPropertyDescriptor;\n"
"  const typed = Object.getPrototypeOf(Uint8Array.prototype);\n"
"  const getter = (p,k) => descriptor.call.bind(descriptor(p,k).get);\n"
"  const tag = getter(typed, Symbol.toStringTag), buffer = getter(typed,'buffer');\n"
"  const size = getter(typed,'byteLength');\n"
"  const detached = getter(ArrayBuffer.prototype,'detached');\n"
"  const resizable = getter(ArrayBuffer.prototype,'resizable');\n"
"  const string = descriptor.call.bind(String.prototype.concat, '');\n"
"  const wellFormed = descriptor.call.bind(String.prototype.toWellFormed);\n"
"  const slice = descriptor.call.bind(String.prototype.slice);\n"
"  class TextEncoder {\n"
"    #brand;\n"
"    get encoding() { this.#brand; return 'utf-8'; }\n"
"    encode(input = '') {\n"
"      this.#brand;\n"
"      const s = typeof input === 'string' ? input : string(input);\n"
"      return convert(wellFormed(s));\n"
"    }\n"
"    encodeInto(source, destination) {\n"
"      this.#brand;\n"
"      if (arguments.length < 2) throw new TypeError('Two arguments required');\n"
"      const s = typeof source === 'string' ? source : string(source);\n"
"      if (tag(destination) !== 'Uint8Array') throw new TypeError('Expected Uint8Array');\n"
"      const ab = buffer(destination);\n"
"      if (resizable(ab)) throw new TypeError('Resizable buffer unsupported');\n"
"      const n = detached(ab) ? 0 : size(destination);\n"
"      if (!n) return {read:0, written:0};\n"
"      const prefix = s.length > n ? slice(s,0,n+1) : s;\n"
"      return convert(wellFormed(prefix), destination);\n"
"    }\n"
"  }\n"
"  const p = TextEncoder.prototype;\n"
"  for (const k of ['encoding','encode','encodeInto'])\n"
"    Object.defineProperty(p,k,{enumerable:true});\n"
"  Object.defineProperty(p,Symbol.toStringTag,{value:'TextEncoder',configurable:true});\n"
"  Object.defineProperty(globalThis,'TextEncoder',{value:TextEncoder,writable:true,configurable:true});\n"
"})";

/* Only reachable through bootstrap. The source is scalar text. For encodeInto
 * the one extra UTF-16 unit preserves a pair at the candidate boundary.
 * No prefix consuming more units than destination bytes could fit. */
static JSValue convert(JSContext *ctx, JSValueConst self, int argc, JSValueConst *argv)
{
    (void)self;
    JSValue length = JS_GetPropertyStr(ctx, argv[0], "length");
    uint32_t units;
    if (JS_IsException(length)) return JS_EXCEPTION;
    int rc = JS_ToUint32(ctx, &units, length);
    JS_FreeValue(ctx, length);
    if (rc < 0) return JS_EXCEPTION;
    /* QuickJS sizes its wide-string temporary with 3 * length. */
    if (units > (INT_MAX - 64) / 3)
        return JS_ThrowRangeError(ctx, "TextEncoder input too large");
    if (hl_js_budget_charge(ctx, hl_work_bytes_units((uint64_t)units * 2)))
        return JS_EXCEPTION;

    size_t len;
    const char *src = JS_ToCStringLen(ctx, &len, argv[0]);
    if (!src) return JS_EXCEPTION;
    JSValue result = JS_UNDEFINED, backing = JS_UNDEFINED;
    if (hl_js_budget_charge(ctx, hl_work_bytes_units(len) * 2)) goto fail;
    if (argc == 1) {
        JSValue count = JS_NewUint32(ctx, (uint32_t)len);
        result = JS_NewTypedArray(ctx, 1, &count, JS_TYPED_ARRAY_UINT8);
        if (JS_IsException(result)) goto fail;
    }

    size_t offset, capacity, stride;
    backing = JS_GetTypedArrayBuffer(ctx, argc == 1 ? result : argv[1],
                                     &offset, &capacity, &stride);
    if (JS_IsException(backing)) goto fail;
    size_t written = len;
    if (argc == 2) {
        size_t read = 0;
        written = 0;
        while (written < len && written < capacity) {
            unsigned char lead = (unsigned char)src[written];
            size_t width = lead < 0x80 ? 1 : lead < 0xe0 ? 2 : lead < 0xf0 ? 3 : 4;
            if (width > capacity - written || width > len - written) break;
            written += width;
            read += width == 4 ? 2 : 1;
        }
        result = JS_NewObject(ctx);
        if (JS_IsException(result) ||
            JS_DefinePropertyValueStr(ctx, result, "read",
                JS_NewUint32(ctx, (uint32_t)read), JS_PROP_C_W_E) < 0 ||
            JS_DefinePropertyValueStr(ctx, result, "written",
                JS_NewUint32(ctx, (uint32_t)written), JS_PROP_C_W_E) < 0)
            goto fail;
    }
    if (written) {
        size_t bytes;
        uint8_t *base = JS_GetArrayBuffer(ctx, &bytes, backing);
        if (!base) goto fail;
        if (stride != 1 || offset > bytes || capacity > bytes - offset || written > capacity) {
            JS_ThrowTypeError(ctx, "Invalid TextEncoder output view");
            goto fail;
        }
        memcpy(base + offset, src, written);
    }
    JS_FreeValue(ctx, backing);
    JS_FreeCString(ctx, src);
    return result;
fail:
    JS_FreeValue(ctx, backing);
    JS_FreeValue(ctx, result);
    JS_FreeCString(ctx, src);
    return JS_EXCEPTION;
}

int hl_js_install_text_encoder(JSContext *ctx)
{
    JSValue init = JS_Eval(ctx, bootstrap, sizeof bootstrap - 1,
                           "<TextEncoder>", JS_EVAL_TYPE_GLOBAL);
    if (JS_IsException(init)) return -1;
    JSValue fn = JS_NewCFunction(ctx, convert, "convert", 2);
    JSValue ret = JS_IsException(fn) ? JS_EXCEPTION :
        JS_Call(ctx, init, JS_UNDEFINED, 1, &fn);
    JS_FreeValue(ctx, fn);
    JS_FreeValue(ctx, init);
    if (JS_IsException(ret)) return -1;
    JS_FreeValue(ctx, ret);
    return 0;
}
#endif
