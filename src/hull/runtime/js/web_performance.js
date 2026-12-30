// SPDX-License-Identifier: AGPL-3.0-or-later
((admit, clock) => {
    "use strict";
    const start = clock();
    const performance = Object.freeze({
        now() {
            if (this !== performance) throw new TypeError("Invalid receiver");
            admit();
            return clock() - start;
        }
    });
    Object.defineProperty(globalThis, "performance", {value:performance});
})
