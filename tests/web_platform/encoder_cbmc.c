/* SPDX-License-Identifier: AGPL-3.0-or-later
 * CBMC only. Exercise the production convert() with a synchronous QuickJS
 * model. The bootstrap, engine conversion and allocator are outside the proof. */
#include <assert.h>
#include <stdint.h>
#include <string.h>

#ifndef CHECK_REACHABILITY
#define __CPROVER_cover(condition) ((void)0)
#endif

#define HL_RUNTIME_JS_INTERNAL_H
#define HL_ENABLE_TEXT_ENCODER 1
typedef int JSContext;
typedef int JSValue;
typedef int JSValueConst;
enum { JS_EXCEPTION = -1, JS_UNDEFINED, INPUT = 100, DEST, LENGTH, RESULT, STORE };
enum { LIMIT = 3, MAX_BYTES = 4 * LIMIT, STORAGE = MAX_BYTES + 2 };
extern unsigned nondet_uint(void);
static unsigned bounded(unsigned max)
{
    unsigned v = nondet_uint();
    __CPROVER_assume(v <= max);
    return v;
}

static unsigned input_units, length, offset, capacity, charges, properties;
static int into, failed, string_live, backing_live, result_live, length_live;
static unsigned reported_read, reported_written;
static char source[MAX_BYTES + 1];
static uint8_t output[STORAGE];

enum fault { GET_LENGTH, TO_UINT, FIRST_CHARGE, CONVERSION, SECOND_CHARGE,
             ARRAY, VIEW, OBJECT, READ, WRITTEN, BORROW };
static int refuse(enum fault site)
{
    assert(!failed);
    failed = bounded(1);
    if (failed) {
        __CPROVER_cover(site == GET_LENGTH);
        __CPROVER_cover(site == TO_UINT);
        __CPROVER_cover(site == FIRST_CHARGE);
        __CPROVER_cover(site == CONVERSION);
        __CPROVER_cover(site == SECOND_CHARGE);
        __CPROVER_cover(site == ARRAY);
        __CPROVER_cover(site == VIEW);
        __CPROVER_cover(site == OBJECT);
        __CPROVER_cover(site == READ);
        __CPROVER_cover(site == WRITTEN);
        __CPROVER_cover(site == BORROW);
    }
    return failed;
}

static JSValue get_length(void)
{
    if (refuse(GET_LENGTH)) return JS_EXCEPTION;
    length_live = 1;
    return LENGTH;
}

static int charge(uint64_t amount)
{
    assert(charges < 2);
    assert(amount == (charges ? 2 * (length / 8) : input_units * 2 / 8));
    charges++;
    return amount && refuse(charges == 1 ? FIRST_CHARGE : SECOND_CHARGE);
}

static const char *to_string(size_t *n)
{
    assert(charges == 1);
    if (refuse(CONVERSION)) return NULL;
    string_live = 1;
    *n = length;
    return source;
}

static JSValue allocate_result(int array, unsigned count)
{
    assert(array == !into && (!array || count == length));
    assert(!result_live && charges == 2);
    if (refuse(array ? ARRAY : OBJECT)) return JS_EXCEPTION;
    result_live = 1;
    return RESULT;
}

static JSValue get_view(JSValue view, size_t *off, size_t *cap, size_t *stride)
{
    assert(view == (into ? DEST : RESULT));
    if (refuse(VIEW)) return JS_EXCEPTION;
    backing_live = 1;
    *off = offset;
    *cap = capacity;
    *stride = 1;
    return STORE;
}

static int define(JSValue obj, const char *name, unsigned value)
{
    assert(obj == RESULT && result_live && properties < 2);
    if (refuse(properties ? WRITTEN : READ)) return -1;
    if (properties++ == 0) {
        assert(strcmp(name, "read") == 0);
        reported_read = value;
    } else {
        assert(strcmp(name, "written") == 0);
        reported_written = value;
    }
    return 0;
}

static uint8_t *borrow(size_t *size, JSValue store)
{
    assert(backing_live && store == STORE && string_live && result_live);
    assert(charges == 2 && properties == (into ? 2 : 0));
    if (refuse(BORROW)) return NULL;
    *size = into ? STORAGE : length;
    return output;
}

static void release(JSValue v)
{
    switch (v) {
    case LENGTH: assert(length_live); length_live = 0; break;
    case STORE: assert(backing_live); backing_live = 0; break;
    case RESULT: assert(result_live); result_live = 0; break;
    default: assert(v == JS_UNDEFINED || v == JS_EXCEPTION);
    }
}

#define JS_IsException(v) ((v) == JS_EXCEPTION)
#define JS_GetPropertyStr(c,v,k) get_length()
#define JS_ToUint32(c,p,v) (refuse(TO_UINT) ? -1 : (*(p) = input_units, 0))
#define JS_FreeValue(c,v) release(v)
#define JS_ThrowRangeError(...) JS_EXCEPTION
#define JS_ThrowTypeError(...) assert(0)
#define hl_js_budget_charge(c,n) charge(n)
#define JS_ToCStringLen(c,n,v) to_string(n)
#define JS_FreeCString(c,s) do { assert(string_live && (s) == source); string_live = 0; } while (0)
#define JS_NewUint32(c,n) (n)
#define JS_NewTypedArray(c,n,p,t) allocate_result(1, *(p))
#define JS_GetTypedArrayBuffer(c,v,o,n,s) get_view(v,o,n,s)
#define JS_NewObject(c) allocate_result(0,0)
#define JS_DefinePropertyValueStr(c,v,k,n,f) define(v,k,n)
#define JS_GetArrayBuffer(c,n,v) borrow(n,v)
/* Installation is unreachable from this harness. */
#define JS_Eval(...) JS_UNDEFINED
#define JS_NewCFunction(...) JS_UNDEFINED
#define JS_Call(...) JS_UNDEFINED
#include "../../src/hull/runtime/js/text_encoder.c"

int main(void)
{
    into = bounded(1);
    unsigned count = bounded(LIMIT);
    offset = into ? bounded(STORAGE) : 0;
    capacity = into ? bounded(STORAGE - offset) : MAX_BYTES;
    unsigned expected_units = 0, expected_bytes = 0;
    /* Generate by scalar width. Payload bits are arbitrary, including NUL
     * for ASCII. The oracle uses cumulative lengths, never parses bytes. */
    for (unsigned i = 0; i < count; ++i) {
        unsigned width = 1 + bounded(3);
        source[length++] = (char)(width == 1 ? bounded(127) :
            width == 2 ? 0xc2 + bounded(29) :
            width == 3 ? 0xe0 + bounded(15) : 0xf0 + bounded(4));
        for (unsigned j = 1; j < width; ++j)
            source[length++] = (char)(0x80 + bounded(63));
        input_units += 1 + (width == 4);
        if (length <= capacity) {
            expected_units = input_units;
            expected_bytes = length;
        }
    }
    if (!into) capacity = length;
    unsigned probe = bounded(STORAGE - 1);
    uint8_t before = (uint8_t)nondet_uint();
    output[probe] = before;
    JSValue args[] = {INPUT, DEST};
    JSValue ret = convert(NULL, JS_UNDEFINED, into ? 2 : 1, args);
    assert(!length_live && !string_live && !backing_live);
    assert(result_live == !failed);
    assert(ret == (failed ? JS_EXCEPTION : RESULT));
    if (!failed) {
        assert(charges == 2);
        if (into) {
            assert(properties == 2);
            assert(reported_read == expected_units);
            assert(reported_written == expected_bytes);
        }
        __CPROVER_cover(!into && length == MAX_BYTES);
        __CPROVER_cover(into && offset && length == capacity && length > 0);
        __CPROVER_cover(into && expected_bytes && expected_bytes < capacity && capacity < length);
        release(ret);
    }
    /* One universally chosen byte covers the prefix, both guards and tail. */
    if (!failed && probe >= offset && probe - offset < expected_bytes)
        assert(output[probe] == (uint8_t)source[probe - offset]);
    else
        assert(output[probe] == before);
    return 0;
}
