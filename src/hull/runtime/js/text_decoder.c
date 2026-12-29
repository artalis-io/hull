/* Fixed private UTF-8 TextDecoder. SPDX-License-Identifier: AGPL-3.0-or-later */
#include "internal.h"
#include "hull/shared/utf8_decoder.h"
#include "hull/shared/work_charge.h"

#ifdef HL_ENABLE_TEXT_DECODER
static const char bootstrap[] =
"(convert => {\n"
"  const descriptor = Object.getOwnPropertyDescriptor;\n"
"  const getter = (p,k) => descriptor.call.bind(descriptor(p,k).get);\n"
"  const typed = Object.getPrototypeOf(Uint8Array.prototype), dv = DataView.prototype;\n"
"  const tag = getter(typed,Symbol.toStringTag), view = ArrayBuffer.isView;\n"
"  const buf = getter(typed,'buffer'), dbuf = getter(dv,'buffer');\n"
"  const size = getter(typed,'byteLength'), dsize = getter(dv,'byteLength');\n"
"  const off = getter(typed,'byteOffset'), doff = getter(dv,'byteOffset');\n"
"  const ab = ArrayBuffer.prototype, length = getter(ab,'byteLength');\n"
"  const detached = getter(ab,'detached'), resizable = getter(ab,'resizable');\n"
"  const string = descriptor.call.bind(String.prototype.concat, '');\n"
"  const match = descriptor.call.bind(RegExp.prototype.test,\n"
"    /^[\\t\\n\\f\\r ]*(?:unicode-1-1-utf-8|unicode11utf8|unicode20utf8|utf-?8|x-unicode20utf8)[\\t\\n\\f\\r ]*$/i);\n"
"  function dictionary(o) {\n"
"    if (o != null && typeof o !== 'object' && typeof o !== 'function')\n"
"      throw new TypeError('Expected options dictionary');\n"
"    return o;\n"
"  }\n"
"  class TextDecoder {\n"
"    #fatal; #ignore; #tail = null; #seen = false;\n"
"    constructor(label = 'utf-8', options = undefined) {\n"
"      const s = string(label);\n"
"      this.#fatal = !!dictionary(options)?.fatal;\n"
"      this.#ignore = !!options?.ignoreBOM;\n"
"      if (!match(s)) throw new RangeError('Expected a UTF-8 label');\n"
"    }\n"
"    get encoding() { this.#fatal; return 'utf-8'; }\n"
"    get fatal() { return this.#fatal; }\n"
"    get ignoreBOM() { return this.#ignore; }\n"
"    decode(input = undefined, options = undefined) {\n"
"      const fatal = this.#fatal;\n"
"      const v = view(input), data = v && tag(input) === undefined;\n"
"      const b = v ? (data ? dbuf : buf)(input) : input;\n"
"      if (b !== undefined && resizable(b)) throw new TypeError('Resizable buffer unsupported');\n"
"      const stream = !!dictionary(options)?.stream;\n"
"      const live = b !== undefined && !detached(b);\n"
"      const start = live && v ? (data ? doff : off)(input) : 0;\n"
"      const n = !live ? 0 : v ? (data ? dsize : size)(input) : length(b);\n"
"      const r = convert(this.#tail, b, start, n, stream, fatal, this.#ignore, this.#seen);\n"
"      const error = r[0] === null ? new TypeError('Invalid UTF-8') : null;\n"
"      this.#tail = r[1];\n"
"      this.#seen = r[2];\n"
"      if (error) throw error;\n"
"      return r[0];\n"
"    }\n"
"  }\n"
"  const p = TextDecoder.prototype;\n"
"  for (const k of ['encoding','fatal','ignoreBOM','decode'])\n"
"    Object.defineProperty(p,k,{enumerable:true});\n"
"  Object.defineProperty(p,Symbol.toStringTag,{value:'TextDecoder',configurable:true});\n"
"  Object.defineProperty(globalThis,'TextDecoder',{value:TextDecoder,writable:true,configurable:true});\n"
"})";

static int snapshot(JSContext *ctx, JSValueConst buffer, size_t offset, size_t n, uint8_t *dst)
{
    if (!n) return 0;
    size_t size;
    const uint8_t *p = JS_GetArrayBuffer(ctx, &size, buffer);
    if (!p) return -1;
    if (offset > size || n > size - offset) {
        JS_ThrowTypeError(ctx, "Invalid TextDecoder range");
        return -1;
    }
    memcpy(dst, p + offset, n);
    return 0;
}

/* Return a private tuple only after all fallible work. JS roots the queue
 * and source. No pointer into either backing store survives a copy. */
static JSValue convert(JSContext *ctx, JSValueConst self, int argc, JSValueConst *a)
{
    (void)self;
    (void)argc;
    size_t pending = 0;
    if (!JS_IsNull(a[0]) && !JS_GetArrayBuffer(ctx, &pending, a[0])) return JS_EXCEPTION;
    int64_t start, bytes;
    if (JS_ToInt64(ctx, &start, a[2]) || JS_ToInt64(ctx, &bytes, a[3])) return JS_EXCEPTION;
    if (start < 0 || (uint64_t)start > SIZE_MAX || pending > HL_DECODE_LIMIT ||
        (uint64_t)bytes > HL_DECODE_LIMIT - pending)
        return JS_ThrowRangeError(ctx, "TextDecoder input too large");
    size_t n = pending + (size_t)bytes;
    if (hl_js_budget_charge(ctx, hl_work_bytes_units(8 + 8 * n))) return JS_EXCEPTION;
    uint8_t *in = js_malloc(ctx, 4 * n + 1);
    if (!in) return JS_EXCEPTION;
    JSValue result = JS_EXCEPTION;
    if (snapshot(ctx, a[0], 0, pending, in) ||
        snapshot(ctx, a[1], (size_t)start, (size_t)bytes, in + pending)) goto done;
    bool stream = JS_ToBool(ctx, a[4]);
    HlDecoded r = hl_utf8_decode(in, n, in + n, stream, JS_ToBool(ctx, a[5]),
                                 JS_ToBool(ctx, a[6]), JS_ToBool(ctx, a[7]));
    result = JS_NewArray(ctx);
    if (JS_IsException(result)) goto done;
    JSValue text = r.failed ? JS_NULL : JS_NewStringLen(ctx, (char *)in + n, r.written);
    if (JS_IsException(text) ||
        JS_DefinePropertyValueUint32(ctx, result, 0, text, JS_PROP_C_W_E) < 0) goto fail;
    JSValue tail = stream && r.consumed < n ?
        JS_NewArrayBufferCopy(ctx, in + r.consumed, n - r.consumed) : JS_NULL;
    if (JS_IsException(tail) ||
        JS_DefinePropertyValueUint32(ctx, result, 1, tail, JS_PROP_C_W_E) < 0 ||
        JS_DefinePropertyValueUint32(ctx, result, 2, JS_NewBool(ctx, stream && r.seen),
                                     JS_PROP_C_W_E) < 0) goto fail;
    goto done;
fail:
    JS_FreeValue(ctx, result);
    result = JS_EXCEPTION;
done:
    js_free(ctx, in);
    return result;
}
int hl_js_install_text_decoder(JSContext *ctx)
{
    JSValue init = JS_Eval(ctx, bootstrap, sizeof bootstrap - 1,
                           "<TextDecoder>", JS_EVAL_TYPE_GLOBAL);
    if (JS_IsException(init)) return -1;
    JSValue fn = JS_NewCFunction(ctx, convert, "convert", 8);
    JSValue ret = JS_IsException(fn) ? JS_EXCEPTION :
        JS_Call(ctx, init, JS_UNDEFINED, 1, &fn);
    JS_FreeValue(ctx, fn);
    JS_FreeValue(ctx, init);
    if (JS_IsException(ret)) return -1;
    JS_FreeValue(ctx, ret);
    return 0;
}
#endif
