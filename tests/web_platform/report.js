// SPDX-License-Identifier: AGPL-3.0-or-later
// Preserve object identity. WPT sanitizes unpaired surrogates in titles
// at completion, after the individual result callback.
const __webResult = (() => {
    const results = [];
    const completions = [];
    add_result_callback(t => results.push({ test: t, status: t.status,
        message: String(t.message || "").slice(0, 512) }));
    add_completion_callback((tests, harness) => {
        completions.push({
            status: harness.status,
            message: String(harness.message || "").slice(0, 512),
            tests: tests.map(t => [t.name, t.status]),
        });
    });
    return {
        toJSON() {
            return { results: results.map(r => [r.test.name, r.status, r.message]), completions };
        },
    };
})();
