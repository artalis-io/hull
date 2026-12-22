// SPDX-License-Identifier: AGPL-3.0-or-later
declare function hullWebHandler(origin: string, handler: (
    request: Request,
    context: {params: Record<string, string>, ctx: Hull.RequestContext}
) => Response | Promise<Response>): Hull.Handler;
