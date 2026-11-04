# Testing

This document lists the local checks, how to run them, what each one covers,
and what has not been verified.

## Check overview

| Check | Command | What it covers |
| --- | --- | --- |
| Parser unit tests | `make test` | Grammar, limits at boundary and boundary+1, split-boundary sweep, callback order and abort, reachable error paths, finish and reset behavior, create-time allocation failure, and invalid arguments. |
| Warnings as errors | `make werror` | Rebuilds and runs the unit tests, stress harness and benchmark with `-Werror`. |
| Sanitizers | `make sanitize` | Unit tests and stress harness under AddressSanitizer and UndefinedBehaviorSanitizer. |
| Valgrind | `make memcheck` | Unit tests and a 2000-request stress run under `valgrind --leak-check=full --error-exitcode=1`. |
| Stress | `make stress` | Randomized generated streams compared with a canonical event trace under random chunk splits. |
| Fuzzing | `make fuzz` | libFuzzer with ASan and UBSan, seeded from `fuzz/corpus/`. |
| Format | `make format-check` | `clang-format --dry-run --Werror` on all project sources. |
| Static analysis | `make tidy` | `clang-tidy` with `.clang-tidy`, warnings treated as errors. |
| CMake build and tests | `cmake` and `ctest` | The unit, stress and benchmark smoke tests, built through CMake. |
| Installed package | `cmake --install`, then `tests/package` | C11 and C++11 consumers parse a request through `find_package(openhttp)`. |
| CI coverage job, run locally | gcov steps from `.github/workflows/ci.yml` | Line and branch coverage of `openhttp.c` from the unit test binary. |
| CI sanitizer job, run locally | CMake clang ASan and UBSan build, `ctest` | Unit tests and stress under sanitizers, configured as in `ci.yml`. |

## Split-boundary sweep

Each sample in the unit tests is fed whole, one byte at a time, and split at
every single position into two chunks. Callbacks, body bytes, status and error
offset must match the whole-buffer run. The sweep covers splits inside CRLF
pairs and inside chunk-size and chunk-data lines.

## Hand-verified expectations

Expected values come from the spec and from byte counts worked out by hand from
the input layout, not from the parser's output. Examples are the trailer-value
offset (56), the trailer-count-plus-one offset (66, with a maximum of 3), the
default header-count-plus-one offset (616), and the chunk `multi_over` case
(offset 55, four events). Sample lengths are taken from `sizeof` on the literals.

The reachable-error-path test (`test_reachable_error_paths`) has these
hand-counted expectations:

- `Content-Lengtx: 5` has the same length as `content-length` (14 bytes) but a
  different final byte. It is an ordinary header, so the header is delivered,
  `content_length` is 0, and no body is framed.
- `POST / HTTP/1.1` is 15 bytes plus CRLF, so the header line starts at 17.
  `Transfer-Encoding: chunk` is 24 bytes, so its CR is at offset 41.
- `GET / HTTP/1.1` plus two CRLFs is 18 bytes. The message-complete callback is
  the third callback, and aborting there records `OH_ABORTED` at offset 18.
- `a\r\n0123456789` is a chunk of ten bytes, since `a` is hex 10. The body
  callback receives 10 bytes.

Bare CR is pinned by three cases: `bare-cr-request` (offset 14), `bare-cr-header`
(offset 20) and `chunk-bare-cr` (offset 51). In each, the offset is the CR's, and
the byte after it is one further on.

## Fuzzing

The harness reads option values from the front of the input. They select small
limits, the chunk schedule, and a callback abort point. The rest of the input is
the request stream.

Checks in each run:

- The consumed count is at most the input length.
- After a failure, the error offset equals the consumed count, and the error
  code equals the status returned by `feed`.
- After a successful feed, the error code is `OH_OK` and the consumed count
  equals the input length.
- A whole-buffer feed and the chunked feed return the same status, error code
  and consumed count.
- For a cleanly finished stream with no failure, every started request has
  completed.

Runs recorded here:

- `make fuzz` (FUZZ_TIME default): 624612 executions in 11 seconds, no libFuzzer
  errors.
- An earlier 61-second run with `clang -fsanitize=fuzzer,address,undefined`
  completed 1.66 million executions with no crashes or sanitizer reports.

The 20 seed files in `fuzz/corpus/` replay cleanly.

One bug was found by fuzzing and fixed. A CR at the end of a feed was not counted
in `bytes_consumed` until its LF arrived. That broke the rule that the counter
equals the bytes consumed so far. The CR is now counted when it arrives. The
`pending_cr_regression` breakage check below reintroduces the bug.

## Coverage

Coverage of `openhttp.c` was measured with gcov, two ways.

CI coverage job, run locally with its exact gcov steps in a copy of the tree:

- Unit test binary: 503 of 507 executable lines executed (99.21%). 318 of 318
  branches executed, 96.54% taken at least once. The CI job runs only the unit
  test binary, not the stress harness.
- The library object report from the same job shows 0.00%. The library object is
  built but never run, because the unit test binary compiles `openhttp.c`
  itself. That report is therefore empty, and the CI job does not flag it. This
  is a defect in the CI coverage step that is not yet fixed.

Combined with the stress harness, run from a local `-O0 --coverage` build:
503 of 507 executable lines executed. The stress harness alone executes 376 of
489 lines.

Four executable lines are not executed by either harness. Reading the code gives
these reasons:

| Line | Source | Why it is not executed |
| --- | --- | --- |
| 591 | `return fail(parser, OH_LIMIT_EXCEEDED, ...)` | The input length would push `bytes_consumed` past `UINT64_MAX`, which needs about 2^64 bytes. The guard is kept on purpose. |
| 611 | `return fail(parser, OH_SYNTAX_ERROR, ...)` | Defensive. A body state is only entered with a nonzero remaining count, and it leaves the state in the same step that the count reaches zero. So `take` is never zero here. |
| 785, 786 | `default:` of the pending-CR switch | Defensive. A CR can only be pending in request line, headers, chunk size, chunk-data CRLF, or trailers, and each of those has a case. |

Removed checks. The status checks after `consume_crlf` were removed, since the
function cannot fail. Its only work is incrementing `bytes_consumed` by one and
the index. `feed` rejects input whose length would push `bytes_consumed` past
`UINT64_MAX` before any byte is processed, so the increment cannot overflow.
Eight call sites changed, and the function now returns `void`.

Lines covered by new tests in this round, which were uncovered before:
`ascii_name_equal` mismatch at equal length (line 186 earlier), the
`Transfer-Encoding` prefix check (line 425 earlier), the no-body
message-complete abort (line 694 earlier), and the lowercase hex branch in the
chunk-size parser (line 166 earlier, not covered by the unit tests before this
round).

## Breakage checks

Each new check was broken once, on a copy of the source in
a temporary directory outside the repository, so project files were not changed.

The full 13-check script was rerun on the current tree. Every check failed as
expected. Its script compared a SHA-256 digest of the tracked sources before and
after, and the digests matched. The new checks were run with a driver that runs
only `test_reachable_error_paths`, with an unmutated control first. The control
passes, and each mutant fails inside the new test.

| Check | Deliberate breakage | Result |
| --- | --- | --- |
| `split_cr_across_feed` | A CR at the start of a feed is not treated as pending. | Fails at the feed-status assertion in the sweep. |
| `header_count_boundary` | Header limit allows one header too few. | Fails at `tests/test_openhttp.c:397`. |
| `body_limit_boundary` | Content-Length equal to the limit is rejected. | Fails at `tests/test_openhttp.c:434`. |
| `forbidden_trailer_check` | Trailer branch returns OK before the forbidden-name check. | Fails at `tests/test_openhttp.c:397`. |
| `status_string_unknown` | Unknown status string changed. | Fails at the status-string assertion. |
| `pending_cr_regression` | The fuzz-found CR counting bug is reintroduced. | Fails at the error-offset assertion (offset 15). |
| `bare_cr_offset` | A bare CR reports the offset of the following byte instead of the CR. | Fails at `tests/test_openhttp.c:408`: `bare-cr-request` gives offset 15, expected 14. |
| `poisoned_feed_fuzz` | Feed after failure returns OK. | Fuzzer aborts with a deadly signal. |
| `stress_short_body` | Body is one byte short of Content-Length. | Stress failure with seed 0x12345678. |
| `leak_valgrind` | Line buffer is not freed in destroy. | Valgrind reports 124 errors and the run fails. |
| `bench_smoke` | Expected callback count raised 100 times. | Benchmark exits with status 1. |
| `format_check` | Misformatted line appended. | `clang-format --Werror` exits with status 1. |
| `tidy_check` | Identical `if`/`else` branches appended. | `clang-tidy` run exits nonzero. |
| `package_consumer_config` | Package config drops the targets include. | CMake generate step fails for the consumer. |
| `line186_name_compare` | `ascii_name_equal` returns 1 on a same-length mismatch. | Fails at the near-miss feed check in the new test. |
| `line425_te_prefix` | The `Transfer-Encoding` prefix check is disabled. | Fails at `te-prefix` (`tests/test_openhttp.c:397`). |
| `line694_abort` | The no-body message-complete abort is ignored. | Fails at the no-body abort check in the new test. |
| `line166_lower_hex` | Lowercase `a` is read as 11 instead of 10. | Fails at the lower-hex feed check in the new test. |

The first run of `forbidden_trailer_check` failed at compile time under
`-Werror` because the mutation produced a GCC parentheses warning. That did not
exercise the test. The mutation was changed to return early from the trailer
branch, and the rerun failed at line 397 as intended.

## Results recorded in this work

These were run on this machine, on the current tree.

- `make test`: passes.
- `make werror`: passes.
- `make sanitize`: passes.
- `make memcheck`: passes, with valgrind reporting 0 errors for both the unit
  tests and the stress run.
- `make fuzz`: 624612 executions in 11 seconds, no errors.
- `make format-check`: passes.
- `make tidy`: passes.
- `make stress`: passes with the default seed (0x9e3779b9, 2000 requests). The
  stress harness also passes with seed 0x12345678 and 20000 requests.
- Installed package job, GCC Release, with the current tree: the C and C++
  consumers build and print their success messages.
- CI coverage job steps, run locally in a copy of the tree: `ctest` passes, both
  gcov steps exit 0, and the numbers are in the Coverage section.
- CI sanitizer job steps, run locally in a copy of the tree with clang and
  `-fsanitize=address,undefined`: `ctest` passes both tests.
- `make bench` (5 runs), run twice on the current tree, recorded in
  `docs/BENCHMARKS.md`.

## Not verified here

- The GitHub Actions workflow in `.github/workflows/ci.yml` has not run on hosted
  runners. Its commands were run locally, as listed above.
- The macOS and Windows (MSVC) jobs have not run anywhere.
- The 32-bit job (`-m32`) has not run here.
- The CI coverage job's library report is empty (0.00%) because the library is
  never executed by the unit tests. The job does not fail on this. It needs a
  change to `ci.yml` or to the test layout, which has not been made.
- Fuzzing ran for 11 seconds in the final pass and 61 seconds in an earlier pass.
  Longer runs were not done.
- Valgrind ran on the unit tests and one stress configuration only.
- Four executable lines stay uncovered: the 2^64 size guard, the zero-length
  body guard, and the `default:` branch of the pending-CR switch (two lines).
  The Coverage section gives the reason for each. They are not reachable with
  any valid or invalid input the parser accepts or rejects in practice.
