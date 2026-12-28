// SPDX-License-Identifier: AGPL-3.0-or-later
test(() => {
    const target = new EventTarget();
    const detail = {};
    const event = new CustomEvent("a", {detail, cancelable:true});
    let failure;
    target.addEventListener("a", () => {
        event.initCustomEvent("b");
        try { target.dispatchEvent(event); } catch (e) { failure = e; }
    });
    target.dispatchEvent(event);
    assert_equals(failure.name, "InvalidStateError");
    assert_equals(event.type, "a");
    assert_equals(event.detail, detail);
    event.initCustomEvent("b", true, false, 0);
    assert_equals(event.detail, 0);
    assert_equals(event.type, "b");
    assert_true(event.bubbles);
    assert_equals(new CustomEvent("c").detail, null);
    const get = Object.getOwnPropertyDescriptor(CustomEvent.prototype, "detail").get;
    assert_throws_js(TypeError, () => get.call(new Event("x")));
}, "CustomEvent retains identity, checks receivers and ignores init during dispatch");
