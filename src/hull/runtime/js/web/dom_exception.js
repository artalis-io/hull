// SPDX-License-Identifier: AGPL-3.0-or-later
{
    const names = "IndexSizeError - HierarchyRequestError WrongDocumentError InvalidCharacterError - NoModificationAllowedError NotFoundError NotSupportedError InUseAttributeError InvalidStateError SyntaxError InvalidModificationError NamespaceError InvalidAccessError - TypeMismatchError SecurityError NetworkError AbortError URLMismatchError QuotaExceededError TimeoutError InvalidNodeTypeError DataCloneError".split(" ");
    const constants = "INDEX_SIZE DOMSTRING_SIZE HIERARCHY_REQUEST WRONG_DOCUMENT INVALID_CHARACTER NO_DATA_ALLOWED NO_MODIFICATION_ALLOWED NOT_FOUND NOT_SUPPORTED INUSE_ATTRIBUTE INVALID_STATE SYNTAX INVALID_MODIFICATION NAMESPACE INVALID_ACCESS VALIDATION TYPE_MISMATCH SECURITY NETWORK ABORT URL_MISMATCH QUOTA_EXCEEDED TIMEOUT INVALID_NODE_TYPE DATA_CLONE".split(" ");
    const data = new WeakMap();
    class DOMException {
        constructor(message = "", name = "Error") {
            const info = { message: string(message), name: string(name) };
            const e = Reflect.construct(Error, [], new.target);
            data.set(e, info);
            return e;
        }
        get message() { return data.get(this).message; }
        get name() { return data.get(this).name; }
        get code() {
            const name = data.get(this).name;
            return Math.max(0, names.indexOf(name) + 1);
        }
    }
    Object.setPrototypeOf(DOMException.prototype, Error.prototype);
    Object.defineProperty(DOMException.prototype, "constructor", {value: DOMException, writable: true, configurable: true});
    expose(DOMException);
    constants.forEach((key, i) => {
        for (const target of [DOMException, DOMException.prototype])
            Object.defineProperty(target, key + "_ERR", { value: i + 1, enumerable: true });
    });
}
