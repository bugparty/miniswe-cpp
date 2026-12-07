# Status

Current milestone: M2 in review; M3 not authorized. Build: Release and Debug build and pass on the host below; no CI.

**Known blockers:** none.

**Technical debt:** no `LICENSE`; no CI; own minimal test harness instead of GoogleTest; sanitizer builds need extra configure flags and do not instrument the Foundation; mock-server tests compile `net/server` out of the source snapshot; per-command latency about 0.15 ms above Python, cause unknown.

**Remaining work:** merge M2; M3-M10 (see ROADMAP.md); verify model providers other than OpenRouter.

| Milestone | Reported | Confirmed here |
| --- | --- | --- |
| M0 | complete | The v0.1.1 release package downloads, links and runs on this host. Its own acceptance gate was not re-run for this repository |
| M1 | complete | Tests re-run (38 unit, 30 integration). Live runs: OpenRouter only |
| M2 | - | Gate covered by the tests and measurements below |

## Milestone 2, 2026-12-06

Host: Intel Core Ultra 7 270K Plus (24 threads), 125 GiB RAM, Fedora 44, kernel 7.2.11. Foundation release v0.1.1, CMake + Ninja.

### Tests (all run on this host)

| Build | environment_unittests | environment_integration_tests | chat client tests |
| --- | --- | --- | --- |
| Release | 19/19 | 41/41 | 38/38, 30/30 |
| Debug (DCHECKs) | 19/19 | 41/41 | 38/38, 30/30 |
| ASan with leak detection | 19/19 | 41/41 | not rebuilt this way |
| UBSan | 19/19 | 41/41 | not rebuilt this way |

The final Release run was configured in an empty build directory and downloaded the v0.1.1 package and snapshot from GitHub. ASan/UBSan instrument this repository's code and tests, **not** the prebuilt Foundation libraries. ThreadSanitizer was not run. The integration program passed 10 consecutive runs and 24 runs executed six at a time.

Sanitizer configure line: `-DCMAKE_TRY_COMPILE_TARGET_TYPE=STATIC_LIBRARY -DCMAKE_CXX_FLAGS="-fsanitize=address" -DCMAKE_EXE_LINKER_FLAGS="-fsanitize=address -fuse-ld=lld"` (same with `undefined`).

### Measurements (Release, `environment_bench`, machine not idle: load average about 3)

| Workload | p50 | p95 | rate |
| --- | --- | --- | --- |
| `:` sequential, n=500 | 0.69 ms | 0.88 ms | 1384/s |
| `echo hello` sequential | 0.75 ms | 0.95 ms | 1300/s |
| `ls / >/dev/null` sequential | 1.46 ms | 1.77 ms | 672/s |
| `:` 1 in flight, n=1000 | 0.86 ms | 1.05 ms | 1148/s |
| 8 in flight | 1.01 ms | 1.57 ms | 6267/s |
| 32 in flight | 3.81 ms | 6.52 ms | 5011/s |
| 64 in flight | 10.75 ms | 14.84 ms | 3972/s |

- Draining 1 GB with 1 MiB captured: 0.22 s (about 4.6 GB/s); peak RSS 4.8 -> 5.7 MB.
- Capturing 200 MB completely: 0.22 s.
- 2 ms timer lateness while 8 commands emit 100 MB each: p50 0.01 ms, max 3.95 ms (n=90).
- Cancel to completion: p50 0.43 ms; for a command ignoring SIGTERM with a 200 ms grace, 200.65 ms.
- Open descriptors: 8 before, 8 after.

Python 3.13 `subprocess.run` of the same Bash command line (own process group, same variables): p50 0.54 / 0.58 / 1.33 ms for the three sequential workloads, so **this implementation is not faster than Python** per command; it is about 0.15 ms slower. The cause was not investigated.

### Not verified
Kernels without `pidfd` (the fallback is exercised only by forcing it), a process stuck in uninterruptible sleep (`kill_wait` path), pipe or fork failure under resource exhaustion, non-UTF-8 locales, other distributions, a fresh-machine build, CI.

## Milestone 1
38 unit and 30 integration tests; also passed under ASan and UBSan in a GN build made before this repository moved to CMake. Live runs against OpenRouter (completion, streaming, tool call round trip, cancellation). Not verified: OpenAI, vLLM, llama.cpp, Ollama endpoints, TLS failure cases.
