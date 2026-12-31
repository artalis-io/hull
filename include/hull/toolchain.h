/*
 * hull/toolchain.h - which toolchain built this hull (mk/toolchain.mk policy)
 *
 * The Makefile defines HL_TOOLCHAIN_STATUS / HL_TOOLCHAIN_ID for the commands
 * that report them (`hull version`, `hull doctor`) on a cosmo build:
 *   "qualified"    the release-qualified cosmocc (HL_TOOLCHAIN_ID names it)
 *   "unqualified"  a declared HL_TOOLCHAIN_EXPERIMENT build: not a release
 *                  artifact (the release workflow refuses its marker)
 * A native build has no toolchain policy and reports "unchecked".
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#ifndef HL_TOOLCHAIN_H
#define HL_TOOLCHAIN_H

/* The Makefile writes build/hull_toolchain_stamp.h (on the -Ibuild path) and
 * passes -DHL_TOOLCHAIN_STAMPED to the two commands that include this. */
#ifdef HL_TOOLCHAIN_STAMPED
#include "hull_toolchain_stamp.h"
#endif

#ifndef HL_TOOLCHAIN_STATUS
#define HL_TOOLCHAIN_STATUS "unchecked"
#endif
#ifndef HL_TOOLCHAIN_ID
#define HL_TOOLCHAIN_ID "system compiler (no toolchain policy)"
#endif

/* Nonzero when this binary was built by a declared toolchain experiment. */
#define HL_TOOLCHAIN_UNQUALIFIED \
    (HL_TOOLCHAIN_STATUS[0] == 'u' && HL_TOOLCHAIN_STATUS[1] == 'n' && \
     HL_TOOLCHAIN_STATUS[2] == 'q')

#endif /* HL_TOOLCHAIN_H */
