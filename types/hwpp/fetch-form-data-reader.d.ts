// SPDX-License-Identifier: AGPL-3.0-or-later
/** Post-v1 opt-in bounded Body.formData reader. Requires Fetch and FormData. */
interface Body { formData(): Promise<FormData>; }
