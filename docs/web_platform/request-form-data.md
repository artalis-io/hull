# Request and Response formData reader (post-v1 candidate)

This separate experimental increment leaves Hull Web Server Profile v1
unchanged. Enable the [composed Fetch profile](composed-fetch.md), then add
`HL_ENABLE_FETCH_FORM_DATA=1`. The switch defaults to zero and requires Fetch
and FormData. Both `Request` and `Response` gain `formData()` only in this
build. The generated TypeScript declaration follows the same switch.

The method consumes a body once and returns the existing `FormData` type.
It accepts `application/x-www-form-urlencoded` and `multipart/form-data`.
Multipart entries preserve order, repeated names and file bytes. Fields are
UTF-8 decoded, independent of a part's charset; a file part without a
Content-Type becomes `text/plain`. Malformed or incomplete multipart bodies,
duplicate parameters, unsupported media types and locked or disturbed bodies
reject. The existing aggregate Body limit is 4 MiB. The multipart reader
also limits a part's headers to 8 KiB and the entry count to 4,096.

This method aggregates the result. Large or streamed native uploads still use
`req.multipart()`; exposing those uploads through a standard incoming
`Request` stream is a separate lifecycle increment. This reader does not
change native request ownership or create a second HTTP transport.

The enabled and disabled native fixture is `test-fetch-native` in
`tests/web_platform/fetch_native.mk`. With the enabled build, run
`python3 tests/web_platform/check_generated_types.py build --form-data-reader`.
Without the new switch, run that check without `--form-data-reader`.
With `HL_ENABLE_WEB_HANDLER=1` as well, run
`python3 tests/web_platform/form_data_handler.py build/hull` for loopback
URL-encoded, multipart and malformed-upload controls.
