/*
 * entry.c - Thin main() trampoline for hull binary
 *
 * The actual logic lives in hull_main() (main.c), which is also
 * exported from libhull_platform.a so that `hull build` can link
 * standalone app binaries against it.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

extern int hull_main(int argc, char **argv);

/* A sanitizer build of hull (make DEBUG=1, the nightly ASAN_VENDOR job): two
 * AddressSanitizer defaults that cannot work for this process. LeakSanitizer's
 * exit check needs prctl(PR_GET_DUMPABLE) and ptrace of a process the sandbox
 * confines and makes non-dumpable (it aborted every sandboxed run), and ASan's
 * fake stacks put locals on the heap, which WAMR's native-stack bound check
 * reads as an overflow (every WASM call failed). Set here, in the hull binary
 * only, because hull spawns hull with a reduced environment (ASAN_OPTIONS
 * does not reach the child); an explicit ASAN_OPTIONS still overrides. The
 * unit-test binaries are separate programs and keep leak detection. */
#if defined(__SANITIZE_ADDRESS__)
#define HL_ENTRY_ASAN 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer)
#define HL_ENTRY_ASAN 1
#endif
#endif
#ifdef HL_ENTRY_ASAN
const char *__asan_default_options(void);
const char *__asan_default_options(void)
{
    return "detect_leaks=0:detect_stack_use_after_return=0";
}
#endif

int main(int argc, char **argv)
{
    return hull_main(argc, argv);
}
