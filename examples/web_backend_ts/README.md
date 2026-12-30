# Guest notebook

This is a local acceptance app for the experimental Web handler profile.
It uses guest sessions for notebook isolation. It has no identity provider.
The loopback-only cookie and fixed HTTP origin are development settings.
Each guest can create notes and read only their own rows. The upload route
counts binary bytes using the native multipart iterator. It keeps no files.
The export route streams a fixed loopback upstream through Fetch.

Build Hull with the composed Fetch switches, native SQLite, HTTP server and
`HL_ENABLE_WEB_HANDLER=1`. Build the platform and the Hull CLI with the same
switches and `EMBED_PLATFORM=1`. From the repository root, an unsigned local
development build without an embedded release manifest can be exercised with

```sh
build/hull build --compiler=system --no-verify-platform -o /tmp/hull-notebook examples/web_backend_ts
python3 tests/web_platform/backend.py /tmp/hull-notebook
```

The development build option is specific to local unsigned platform archives.
Keep release verification and signing governed by the repository release
process. No keys are required for this probe.

The test uses a temporary database, an ephemeral service port and a fixture on
127.0.0.1 port 17863. The declared application origin stays fixed even during
ephemeral-port tests. It checks session isolation, invalid and valid JSON,
a 64 KiB application limit inside a larger bounded multipart parser, recovery,
128 reads over eight clients, upstream loss before and after commitment, a
client disconnect, and SIGTERM while a stream is active. It reports wall time
to first unauthorized response, sampled resident memory in KiB, elapsed stream
times and executable size. These short probes include client and process
overheads. They are unsuitable for production capacity planning.
