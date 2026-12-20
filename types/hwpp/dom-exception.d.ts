// SPDX-License-Identifier: AGPL-3.0-or-later
interface DOMException extends Error { readonly code: number; readonly name: string; readonly message: string }
declare var DOMException: { readonly prototype: DOMException; new(message?: string, name?: string): DOMException; };
