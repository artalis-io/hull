/* mod_unix_socket.h - hull:net:unix-socket (JS): one exchange over a declared Unix-domain socket
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#ifndef HULL_JS_MOD_UNIX_SOCKET_H
#define HULL_JS_MOD_UNIX_SOCKET_H

#include "quickjs.h"
#include "hull/runtime/js.h"

int hl_js_init_unix_socket_module(JSContext *ctx, HlJS *js);

#endif /* HULL_JS_MOD_UNIX_SOCKET_H */
