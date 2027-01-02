// SPDX-License-Identifier: AGPL-3.0-or-later
/** Optional Response.redirect extension for the server Fetch profile. */
interface ResponseConstructor {
    redirect(url: string | URL, status?: number): Response;
}
