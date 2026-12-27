# Evidence manifest: Windows cosmocc 4.0.2 vs 5.1.0 (#1375)

## Source revisions

| What | Revision |
|---|---|
| Baseline source (both toolchains) | `1da5d9e4132e34b5ed485f75f8e0b9fc9f1b85c1` (main) |
| Hosted test run source | `c7bb4748280e6cd3574aa71eaf8a3bb1c7b98c46` (#1373 branch; `src/` identical to main) |
| Hosted main run (stops at the toolchain probe) | `1da5d9e4132e34b5ed485f75f8e0b9fc9f1b85c1` |
| cosmocc 5.1.0 migration | `138b775f8` (#1372) |

The edge worktrees `bl-c402` / `bl-c510` were clean at `1da5d9e4` for the
baseline. `harness/run_security_probes.sh` applied
`repro/security_probes.patch` (two test files) afterwards, for the probe run
only.

## Toolchains

| | cosmocc 4.0.2 | cosmocc 5.1.0 |
|---|---|---|
| Zip SHA-256 (matches the `mk/fetch.mk` pin) | `85b8c37a406d862e656ad4ec14be9f6ce474c1b436b9615e91a55208aced3f44` | `5b315854a1700760dbb9bd4b0278e924b55cbc368d233cce429c7e6d0ea2ca69` |
| `cosmocc --version` | `cosmocc (GCC) 14.1.0` | `cosmocc (GCC) 16.2.0` |
| `bin/cosmocc` SHA-256 (prefix) | `eef9db8fabfc0c08` | `a2bd58305a46f5f4` |
| x86_64 `cc1` SHA-256 (prefix) | `ba0818bb09290052` | `c84028563f51e6cf` |
| x86_64 `libcosmo.a` SHA-256 (prefix) | `d24abcb2cbdf7aa9` | `c6a5152d7c62342f` |
| Upstream source consulted | tag `4.0.2` | tag `5.1.0` |

## Hosts

| | edge (local) | hosted runner |
|---|---|---|
| OS | Windows 10.0.26300.10253 | Windows Server 2025 Datacenter 10.0.26100 |
| Image | - | `windows-2025-vs2026` 20261213.340.1 |
| Volumes | one NTFS volume, `C:` (plus `V:` for §5.2) | NTFS `C:` (system, USERPROFILE, TEMP) and `D:` (workspace, RUNNER_TEMP, MSYS2 HOME/TMP) |
| `fsutil behavior query disablelastaccess` | `2` (system managed, enabled) | `3` (system managed, disabled) |
| Shell / make | MSYS2 (`msys2-runtime 3.6.10-3`), UCRT64, GNU Make 4.4.1 | MSYS2, as in `windows-source-build.yml` |
| Runs | baseline 2026-12-26/27; repro probes and the `V:` second-volume reproduction (2 GiB VHDX, NTFS) 2026-12-27 | run `51943732533` (tests), `51952825005` (main), diagnostic `52030661073` (`diag/windows-hosted-volume` at `823f1aa7a`) |

## Evidence files

| File | SHA-256 |
|---|---|
| `evidence/baseline.out` | `b57f6cb2a61943e902d41c8f3c9f6973c70c402553afc1ed2f611b4067a8a602` |
| `evidence/edge-baseline-logs.tar.xz` | `03df3a6578a43080a0de061c7f5e6084884606d7a92842fca066cb6e5419ea21` |
| `evidence/hosted-runner-logs.tar.xz` | `b8a5e7c76db1b8ad5cb863b5e1f400eebbba6b631f214dc11d6f1d43dfb9a6de` |
| `evidence/security_probes.out` | `56d99f332ec0c4f179439cef8cdc6c07030f3c0c298f49e1a70f914d4e02fcb0` |
| `repro/atime_observer.c` | `888347dcf1b4e872ed4a1091677ccc899a866f8a57858c6c10209040a10bcfd4` |
| `repro/atime_observer.ps1` | `7758f257140129d0a96ae2841e9b669faea3ce03e9b7b750c39b97a0df795d9e` |
| `repro/o_noatime_open.c` | `59ddf28d70721a6d166f380d5380903848264f58f00714e4c8f9039b6931df10` |
| `repro/process_identity.c` | `1fb2b95e8c216e5c6f0e0704cd50acf6d76c6a52ad121191bf745c2a62781766` |
| `repro/process_identity.sh` | `4c949fdf6703193b8a558a7b8f5522bde182714b3498329a6add1a6244dfb7a3` |
| `repro/root_resolution.c` | `154a42338ffbd47580fac4a264d7afb3f01c6a0bb95428309a8ca14c03166b73` |
| `repro/security_probes.patch` | `ceeac5e731b02498dfbfd8ecb52305769dd0403bfaeca42b21878f0f38137d4e` |
| `harness/baseline.sh` | `329ddf3319bb75275620561a981907e94dad6849ea0f62b230b2065c57846ff5` |
| `harness/blrun.sh` | `5521fb95b373adc3d16f49582b1ffba9cfb3f7631622966b97bb68c142224ae3` |
| `harness/hangkill.ps1` | `4755cfe750230ebb3ada81de3bc87e42c12611e2fc502c3124e2a4dd4def476f` |
| `harness/one_target.sh` | `fb7e1be2f1a4e8c7cc2a2955a0f41f4e83817a2c5e42fedd6b6f347a92c18037` |
| `harness/run_security_probes.sh` | `27b3851fb77cbad7841c07b2944b2384e049f734b0de5c206205c795ff5aec06` |
| `evidence/hosted-diagnostic/layout.txt` | `ec45c12eb275924853dfe727a221d385ac826c44e8235cb43997ec2a995a86c2` |
| `evidence/hosted-diagnostic/resolution.txt` | `f811c67de928ff966c4ba595cd739652698baa1564b5c12de4855e38a38a2320` |
| `evidence/hosted-diagnostic/atime.txt` | `8f518f798f63d0da53699685ea9efe461c7adb39806de2d7192d17d5dc74fc0b` |
| `evidence/edge-second-volume.out` | `40c99f65dfdce0b6208713f973d8b9d13c598b38008b6f2c34975c182cbeb1c3` |
| `evidence/stale_pid_upstream.out` | `01bc079d7538dc5ff71f3b7d3a9f1d4653514837944c5452a4e937ef89337d2c` |
| `repro/stale_pid_upstream.c` | `a9ef1d04ae7804efb126269cf3d5d80204ae4d6c649798560ce7f1f20bbc0168` |
| `harness/attach_second_volume.ps1` | `8b61c96a1ea3d590644bd9725020e76002e118170995f83726f1b4c481a4d19f` |
| `harness/second_volume_run.sh` | `655a83cdeeb6260c7f2324d25d4cf15b710fe495920a2f79885bbdde467c4944` |

`edge-baseline-logs.tar.xz` holds `bl3/baseline.out`, `bl3/c402/*` and
`bl3/c510/*` (build logs, `hangs.log`, three logs per suite).
`hosted-runner-logs.tar.xz` holds the two failed-step logs and the run's
`hull-windows-unit-logs` artifact.

## Review before publishing

Both archives and every file here were searched for tokens (GitHub
`gh*_` / PAT forms, `ACTIONS_*` tokens, `Authorization` / `Bearer` values,
private keys, cloud keys), e-mail addresses, IP addresses, host names and
account names. Findings:

- Hosted logs: the checkout step's `AUTHORIZATION: basic ***` and `token: ***`
  were already masked by GitHub. The e-mail-like strings are `git@github.com`,
  GitHub's org alias `org-<id>@github.com` and an Arch Linux list address from
  pacman output. No IP addresses.
- Edge logs: the local Windows account name appeared in MSYS2 home paths and
  was replaced with `<user>` (`/home/<user>`, `Users/<user>`). Nothing else was
  changed.
- `password` / `secret` hits are test names and compiler command lines only.
