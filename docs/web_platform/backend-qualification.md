# Notebook qualification protocol

Use the [experimental build](server-profile-v1.md) on native Linux with the
repository pins, GCC, default optimized flags and EMBED_PLATFORM=1. Build
`platform` and then `build/hull` with identical flags. Keep the original
notebook smoke run and these instrumented observations in separate series.

From a clean checkout, on each host, run the following in a private loopback
test environment. Reserve 127.0.0.1 port 17863 for the mixed run. Run with
Python assertions enabled. Use a fresh output directory for each campaign.

```sh
set -eu
mkdir observations
sh tests/web_platform/build_endurance.sh observations/notebook
sha256sum observations/notebook > observations/binary.sha256
ulimit -Sn 1024
for duration in 20 60
do
    python3 tests/web_platform/endurance.py observations/notebook "$duration" \
      > "observations/mixed-$duration.jsonl" 2> "observations/mixed-$duration.log"
done
python3 tests/web_platform/endurance.py observations/notebook 30 --fixed \
  > observations/fixed.jsonl 2> observations/fixed.log
```

The test app adds timer permission and qualification-only routes in a temporary
copy. Keep the resulting unsigned executable private. The lifecycle hook is
gated by HULL_TEST_LIFECYCLE=1. The DB is a fresh SQLite file, removed after
verification. Keep stdout, stderr, status, binary and app digests, exact
source and harness revisions, compiler command lines, CPU and OS details and
the host load context. Record failed trials before making any correction.

## Workload and accounting

Each client issues one HTTP/1.1 request at a time with a fresh connection.
Warm up at concurrency two for two seconds. Run three windows each at four
and sixteen clients. Every ten operations per client include five authorized
reads, one other-session read expecting 404, two inserts, one deliberately
rolled back insert and one 64 KiB multipart upload. The rollback witness
scans a growing table. This affects the latency distribution. The fixed
control does only authorized reads at four clients against a single note.
Use its own process and database. For performance comparisons, isolate CPU
and storage, separate the load generator, rotate run order and repeat with
a fixed dataset and recorded caches.

Report requests per elapsed second including final responses and the sample
standard deviation of the three rates. Report nearest-rank p50, p95 and p99
per window through body read and validation. Keep probes separate from
operation counts. Sample every half second plus probe time. Linux VmRSS and
VmHWM are in KiB. Snapshot native allocator usage and high-water marks,
QuickJS heap, live request objects, continuations, HTTP operations, timers,
notification reservations, multipart bytes, attached database count and
transaction state. A stats read itself owns one live request. Lifecycle
creations include middleware and are not an HTTP throughput counter.
Linux non-dumpable processes can deny access to /proc/PID/fd. Count open
descriptors below 1024 in the test hook with the process soft limit set
accordingly. No sandbox or heap limit is disabled.

The mixed run also checks a 65,537-byte upload, a failed TLS handshake on
a local plaintext server, a 100 ms upstream deadline with observed closure,
a 4 MiB stream through first byte and completion, a stalled reader that
disconnects, and exhaustion of 1,024 timer slots. The test route translates
RangeError into 503 and checks readmission after abandonment. This measures
application overload handling. It does not establish a general admission
policy. Before SIGTERM hold a second saturated request and a pre-header Fetch.
Measure to process exit, verify upstream closure, run SQLite integrity_check
and compare committed rows with acknowledged writes. Restart and recheck
session isolation. Require zero leaked lifecycle counts at exit.

No result here establishes multi-day stability, crash consistency, deployment
trust or cross-runtime performance. Before comparing Hull, Node.js and Go,
match schema, indexes, durability, transactions, error responses, sessions,
TLS policy, body sizes, connection reuse, client concurrency and shutdown.
Publish material differences including build flags, runtime GC settings and
native versus application middleware.
