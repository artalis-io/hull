// SPDX-License-Identifier: AGPL-3.0-or-later
declare function setTimeout<A extends unknown[]>(callback: (...args: A) => unknown,
    delay?: number, ...args: A): number;
declare function setInterval<A extends unknown[]>(callback: (...args: A) => unknown,
    delay?: number, ...args: A): number;
declare function clearTimeout(id?: number): void;
declare function clearInterval(id?: number): void;
declare function queueMicrotask(callback: () => void): void;
