# cosmocc toolchain policy

Hull's cosmo builds (the fat APE `hull-cosmo`, the cosmo platform archives,
`libhull` for cosmo) are built with **one qualified cosmocc**. The policy:

- **cosmocc 5.1.0 is the release-qualified toolchain.**
- **cosmocc 4.0.2 is a historical differential-testing reference only.** It is
  still useful for telling a toolchain regression from a Hull one, but nothing
  built with it is supported or released.
- **Every other version is unqualified until it has been assessed**, a later
  5.x release included. A new release is qualified by running it through the
  qualification matrix and then recording its identity in `mk/toolchain.mk`.

## Where it is enforced

`mk/toolchain.mk` is the single source of truth: the qualified version, the
zip's SHA-256, the GCC version its driver reports, and the SHA-256 of its two
`libcosmo.a` archives (`x86_64-linux-cosmo/lib/` and `aarch64-linux-cosmo/lib/`).
The values are `override`, so a make command line cannot redefine them.

**Identity, not version.** 5.x releases can share a GCC version, and the
runtime library is what carries the fixes and regressions Hull qualifies
against (the x86_64 TLS helpers of jart/cosmopolitan#1558, the drive spelling
of #1557). So a toolchain is identified by its `libcosmo.a` pair (about 0.6 s
to hash both on an M-series Mac, cached in `build/.cosmocc-identity` by path,
inode, size and mtime) plus the GCC version in `cosmocc --version`, which
catches a tree whose compiler and libraries come from different releases.

**At parse time.** When `CC` is a cosmo driver (`cosmocc`, or the per-arch
`x86_64-unknown-cosmo-cc` / `aarch64-unknown-cosmo-cc` that `make platform-cosmo`
uses), the Makefile runs `scripts/check_cosmocc_identity.sh` on the driver's tree
(found through `PATH` and symbolic links) before anything compiles. Any tree that
is not the qualified one stops the build with a message naming what was found and
the escape hatch. A tree that cannot be identified (no driver, no `libcosmo.a`
pair) is refused the same way. Goals that build nothing (`clean`, the fetchers,
`lint`, `help`, the `check-*` gates but `check-hardening`) skip the check.

## Qualification experiments

```sh
make CC=cosmocc HL_TOOLCHAIN_EXPERIMENT="4.0.2 differential run for #1375"
```

builds with an unqualified toolchain on purpose. The build prints a warning
banner, and `cmd_version.o` / `cmd_doctor.o` are compiled with a stamp
(`build/hull_toolchain_stamp.h`):

- `hull version` prints a second line, `WARNING: built with an UNQUALIFIED
  toolchain (...)`; `hull version --json` has `"toolchain_status":
  "unqualified"` and the toolchain's description and reason in `"toolchain"`.
- `hull doctor` shows the same at the top, and `hull doctor --json` carries
  the same two fields.

The reason is reduced to letters, digits, spaces and `._:/+=@,-` and cut at 120
characters before it reaches the stamp. A qualified build reports
`"toolchain_status": "qualified"`; a native (non-cosmo) build has no toolchain
policy and reports `"unchecked"`.

### Switching toolchains in one build tree

`CC=cosmocc` names whichever tree `PATH` finds, so the build fingerprint (which
holds the `CC` string) cannot tell two toolchains apart. The Makefile therefore
keeps the toolchain's identity in `build/.toolchain-identity`, and when it
changes it deletes every object and archive under `build/`, the binaries and
Keel's build outputs before anything compiles: a build is made by one
toolchain, and its stamp names that toolchain. Before this, moving from an
experiment build back to the qualified cosmocc rebuilt only the two stamped
commands, so a binary of 4.0.2 objects reported `"qualified"`. A cosmo build
that finds no identity file but finds objects (a tree built before the file
existed) deletes the objects too; archives with no rule to rebuild them (the
per-arch archives `make platform-cosmo` assembles, which carry their inner
builds' identity, and the release workflow's downloaded ones) are kept.
`make platform-cosmo` also fails when its two halves were built by different
toolchains.

## Release refusal

The stamp of an experiment build contains the marker `HL-UNQUALIFIED-TOOLCHAIN`.
`scripts/check_release_toolchain.sh` refuses any file that carries it, and refuses
to run at all while `HL_TOOLCHAIN_EXPERIMENT` is set. `.github/workflows/release.yml`
runs it on the cosmo platform archives, on `hull-cosmo` (which must also report
`"toolchain_status":"qualified"`) and on the cosmo `libhull` archives. A cosmo
build without the marker went through the identity check, which has no other
outcome.

## Pins outside the toolchain file

GitHub reads a workflow's `env:` before checkout, and the build container's
`ARG`s are read before the repository is in it, so those places repeat the
version and zip digest. `make check-toolchain-pins` (CI: the `invariants` job)
fails when any of them, or a `cosmocc-<version>.zip` URL in `.github/` or
`docs/`, names something else. Even a drifted download could not build Hull: the
identity check refuses it.

## Tests

`make check-toolchain-policy` (`tests/toolchain_policy.sh`) covers the identity
script against fake toolchain trees (qualified, reference, same GCC with other
archives, one archive differing, wrong GCC, symlinked driver, `PATH` lookup,
missing driver or archives, cache invalidation), the Makefile's refusal, the
experiment stamp (and that the reason is never run), the release refusal, and pin
drift. Its qualified-toolchain case runs where `cosmocc` on `PATH` is the
qualified one (the CI `cosmo` job) and is skipped elsewhere.

## App builds

`hull build` of a cosmo *app* (`--compiler=system` on a cosmo hull, or a
`cosmocc` on `PATH`) runs the user's cosmocc directly, not through this
Makefile. That is the app's toolchain, a separate question from Hull's runtime,
which the rest of this policy covers: the app links the runtime this hull
embeds (built and qualified with the cosmocc above) against whatever cosmocc
the user has. `hull build` identifies that cosmocc the same way the Makefile
does (the tree's two `libcosmo.a` archives and the driver's GCC version;
`src/hull/cosmocc_identity.c`, from the identities in this file) and, when it is
not the qualified one, prints a warning naming the tree and saying that the
runtime it links was qualified with the qualified cosmocc. **It never refuses
the build**, and `HL_TOOLCHAIN_EXPERIMENT` plays no part. A tree it cannot read
(outside the tool sandbox, no archives) is reported as unqualified. Hashing the
two archives adds about half a second to a cosmo app build.

Continuing is not a promise that the build succeeds or that the app works.
The runtime was compiled against the qualified cosmocc's headers and libc, and
another cosmocc may not provide what it references. With cosmocc 4.0.2 the
link fails: the runtime's `cosmo_tls_flags.o` (the upstream #1558 workaround)
references `__tls_foreign`, which 4.0.2's libc does not define (seen on Linux
x86-64 while qualifying the warning, #1397). Other toolchains have not been
tried. A build that does link with one has not been qualified.
