// SPDX-License-Identifier: AGPL-3.0-or-later
((admit, encode, decode) => {
    "use strict";
    const alphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    function invalid() { throw new DOMException("Invalid character", "InvalidCharacterError"); }
    function btoa(data) {
        if (!arguments.length) throw new TypeError("Missing data");
        admit();
        const result = encode("".concat(data), false, true);
        if (result === undefined) invalid();
        return result;
    }
    function atob(data) {
        if (!arguments.length) throw new TypeError("Missing data");
        admit();
        let text = "".concat(data).replace(/[\t\n\f\r ]/g, "");
        if (text.length % 4 === 0) text = text.replace(/={1,2}$/, "");
        if (text.length % 4 === 1 || /[^A-Za-z0-9+/]/.test(text)) invalid();
        // Forgiving Base64 ignores trailing unused bits. The native codec
        // remains strict for every other caller.
        const tail = text.length % 4;
        if (tail) {
            const last = alphabet.indexOf(text[text.length - 1]);
            text = text.slice(0, -1) + alphabet[last & (tail === 2 ? 48 : 60)];
        }
        const result = decode(text, false);
        if (result === null) invalid();
        return result;
    }
    Object.defineProperties(globalThis, {atob:{value:atob}, btoa:{value:btoa}});
})
