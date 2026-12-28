/*
 * shared/completion_mark.h - D1b.2 rule 8 (docs/design/gateway_server_gaps.md):
 * a strict build marks Hull's completion code as in progress and asserts
 * that no blocking primitive (a socket wait, fsync, a sleep) runs under the
 * mark; in Lua, the allocator asserts no allocation under it. The mark covers
 * Hull's completion code only: every entry that Keel can run inside a
 * completion (a handler, middleware, an SSE handler, a resume) saves and
 * clears it on the way in and restores it on the way out, so such a nested
 * entry runs unmarked. Per thread. No-ops outside a strict build.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#ifndef HL_SHARED_COMPLETION_MARK_H
#define HL_SHARED_COMPLETION_MARK_H

#ifdef HL_OWNER_STRICT
#include "hull/shared/req_owner.h"   /* HL_OWNER_NEVER */
/* One counter for the process (weak: every unit that includes this shares
 * the one definition, so one per-thread variable). */
__attribute__((weak)) int *hl_completion_mark_ptr_(void)
{
    static _Thread_local int mark;
    return &mark;
}
#define HL_COMPLETION_BEGIN()  ((void)(++*hl_completion_mark_ptr_()))
#define HL_COMPLETION_END()    ((void)(--*hl_completion_mark_ptr_()))
#define HL_COMPLETION_ENTRY_SAVE(v) \
    do { (v) = *hl_completion_mark_ptr_(); *hl_completion_mark_ptr_() = 0; } while (0)
#define HL_COMPLETION_ENTRY_RESTORE(v) (*hl_completion_mark_ptr_() = (v))
#define HL_COMPLETION_ASSERT_NONE(what) \
    do { if (*hl_completion_mark_ptr_() > 0) HL_OWNER_NEVER(what); } while (0)
#else
#define HL_COMPLETION_BEGIN()          ((void)0)
#define HL_COMPLETION_END()            ((void)0)
#define HL_COMPLETION_ENTRY_SAVE(v)    ((void)((v) = 0))
#define HL_COMPLETION_ENTRY_RESTORE(v) ((void)(v))
#define HL_COMPLETION_ASSERT_NONE(what) ((void)0)
#endif

#endif /* HL_SHARED_COMPLETION_MARK_H */
