# Testing

This document lists the local checks, how to run them, what each one covers,
and what has not been verified.

## Check overview

| Check | Command | What it covers |
| --- | --- | --- |
| Parser unit tests | `make test` | Grammar, limits at boundary and boundary+1, split-boundary sweep, callback order and abort, reachable error paths, finish and reset behavior, create-time allocation failure, invalid arguments, the empty chunk-size line after a chunk, the trailer count limit, and the chunk-size line limit. |
| Warnings as errors | `make werror` | Rebuilds and runs the unit tests, stress harness and benchmark with `-Werror`. |
| Sanitizers | `make sanitize` | Unit tests and stress harness under AddressSanitizer and UndefinedBehaviorSanitizer. |
| Valgrind | `make memcheck` | Unit tests and a 2000-request stress run under `valgrind --leak-check=full --error-exitcode=1`. |
| Stress | `make stress` | Randomized generated streams compared with a canonical event trace under random chunk splits. |
| Fuzzing | `make fuzz` | libFuzzer with ASan and UBSan, seeded from `fuzz/corpus/`. |
| Format | `make format-check` | `clang-format --dry-run --Werror` on all project sources. |
| Static analysis | `make tidy` | `clang-tidy` with `.clang-tidy`, warnings treated as errors. |
| CMake build and tests | `cmake` and `ctest` | The unit, stress and benchmark smoke tests, built through CMake. |
| Installed package | `cmake --install`, then `tests/package` | C11 and C++11 consumers parse a request through `find_package(openhttp)`. |
| CI coverage job, run locally | gcov steps from `.github/workflows/ci.yml` | Line and branch coverage of `openhttp.c` as the unit test binary runs it. The step fails when that figure is 0. |
| CI sanitizer job, run locally | CMake clang ASan and UBSan build, `ctest` | Unit tests and stress under sanitizers, configured as in `ci.yml`. |

## Framing vectors

`test_framing_vectors` runs fifteen request smuggling and header injection
inputs. Each has a status and a hand-counted offset. Each is checked as a whole
buffer, split at every position, and byte by byte. Every run must give the same
status, error offset and consumed count, and no message-complete callback may
fire. Body bytes delivered before the error must equal the expected count.

Vectors not in this table are covered by existing cases in the grammar tests,
for example `cl-then-te`, `te-then-cl`, `duplicate-te`, `cl-overflow` (2^64),
`chunk-overflow` (17 hex digits), `chunk-ext`, `chunk-space`, `chunk-plus`,
`folded-space`, `value-nul`, `lf-only` and `bare-cr-request`.

Each rule behind the table was broken once in a copy of the parser. Each break
was run against the vector test alone, with an unmutated control that passes.
Each break fails on the vector named below:

| Deliberate breakage | First failing vector |
| --- | --- |
| Duplicate Content-Length accepted | `duplicate-cl-different` |
| Non-digit bytes skipped in Content-Length | `cl-comma` |
| Mismatch in the Transfer-Encoding prefix ignored | `te-gzip-then-chunked` (offset 43, expected 36) |
| Longer Transfer-Encoding value accepted | `te-chunked-chunked` |
| Vertical tab accepted as header value and trailing whitespace | `te-chunked-vertical-tab` |
| Space accepted in a field name | `te-space-before-colon` |
| NUL accepted as a token byte | `nul-in-header-name` |
| `x` accepted in a chunk size | `chunk-size-hex-prefix` |
| Leading space accepted in a chunk size | `chunk-size-leading-space` |
| CR ignored on a chunk-size line | `chunk-size-bare-cr` (offset 49, expected 48) |
| Any byte accepted after chunk data | `chunk-data-longer-than-size` |

A run that breaks one rule for all lines at once fails earlier tests first, so
these per-vector results come from running the vector test alone.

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

The chunked-body tests added last have these hand-counted expectations. The
request line, the Transfer-Encoding line with CRLF, and the empty line make a
47-byte header block, so the first chunk-size line starts at offset 47.

- `test_empty_chunk_line_after_chunk`: `1\r\nA\r\n` is 6 bytes, so the empty line
  after the chunk starts at 53, and its CR is the error offset (53). The check
  runs at every two-chunk split and byte by byte.
- `test_trailer_count_limit`: with `max_header_count = 3`, the Transfer-Encoding
  header and two trailers fit. `0\r\n` adds 3 bytes to reach 50, then `X: 1\r\n`
  and `Y: 2\r\n` add 6 each to reach 62. A third trailer `Z: 3` starts at 62 and
  fails with `OH_LIMIT_EXCEEDED`.
- `test_chunk_size_line_limit`, default limit 8192: 8192 digits (8191 zeros and a
  final `1`) are accepted. With 8193 digits, the last one is at 47 + 8192 = 8239
  and fails with `OH_LIMIT_EXCEEDED`.
- The same test with `max_header_line = 26`: the Transfer-Encoding line is
  exactly 26 bytes and is accepted. Two chunk-size lines of 20 digits each are
  accepted, which shows the count restarts for each chunk. 27 digits fail at
  47 + 26 = 73.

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
- `make fuzz FUZZ_CC=clang FUZZ_TIME=15` on the final commit: 974089 executions
  in 16 seconds, no libFuzzer errors.
- An earlier 61-second run with `clang -fsanitize=fuzzer,address,undefined`
  completed 1.66 million executions with no crashes or sanitizer reports.

The 20 seed files in `fuzz/corpus/` replay cleanly.

One bug was found by fuzzing and fixed. A CR at the end of a feed was not counted
in `bytes_consumed` until its LF arrived. That broke the rule that the counter
equals the bytes consumed so far. The CR is now counted when it arrives. The
`pending_cr_regression` breakage check below reintroduces the bug.

## Coverage

Coverage of `openhttp.c` was measured with gcov.

CI coverage job, run locally with its exact gcov steps on the final commit,
using GCC 15 on Linux:

- Unit test binary: 510 of 510 executable lines are counted, 99.22% executed.
  320 branches are counted, 100% of them executed, and 96.56% were taken at
  least once. The CI job runs only the unit test binary, not the stress harness.
- The step reads the `openhttp.c` notes of the unit test binary. That copy of
  the library is the code the tests execute. The separate library object is
  built but never run, so the earlier job measured it and reported 0.00%. The
  step now fails when the figure is 0, which was checked with the library
  object as a control.

The combined figure with the stress harness was measured before the chunk-size
limit change. It has not been repeated for the final tree, so it is not quoted.

Four executable lines are not executed by the unit tests. Reading the code gives
these reasons:

| Line | Source | Why it is not executed |
| --- | --- | --- |
| 599 | `return fail(parser, OH_LIMIT_EXCEEDED, ...)` | The input length would push `bytes_consumed` past `UINT64_MAX`, which needs about 2^64 bytes. The guard is kept on purpose. |
| 619 | `return fail(parser, OH_SYNTAX_ERROR, ...)` | Defensive. A body state is only entered with a nonzero remaining count, and it leaves the state in the same step that the count reaches zero. So `take` is never zero here. |
| 793, 794 | `default:` of the pending-CR switch | Defensive. A CR can only be pending in request line, headers, chunk size, chunk-data CRLF, or trailers, and each of those has a case. |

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
| `empty_chunk_digit_reset` | `parser->chunk_has_digit = 0;` deleted from the chunk-data CRLF case. | Fails at `tests/test_openhttp.c:397` in the full suite and in an isolated run of `test_empty_chunk_line_after_chunk`. |
| `trailer_header_count` | `parser->header_count++;` deleted from the trailer case. | Fails at `tests/test_openhttp.c:397` in the full suite and in an isolated run of `test_trailer_count_limit`. |
| `chunk_size_line_limit` | The `max_header_line` check deleted from the chunk-size line. | Fails at `tests/test_openhttp.c:397` in the full suite and in an isolated run of `test_chunk_size_line_limit`. |

The three rows for the chunked-body tests were run on the final tree. Each
mutant fails at the first assertion of its test, which is the whole-buffer
status check. The unmutated control passes both runs. The rows above them were
run on an earlier tree, before the chunk-size limit change, and the parser code
they break is unchanged by that change.

The first run of `forbidden_trailer_check` failed at compile time under
`-Werror` because the mutation produced a GCC parentheses warning. That did not
exercise the test. The mutation was changed to return early from the trailer
branch, and the rerun failed at line 397 as intended.

## Results recorded in this work

Gate run in a fresh clone at the CI change commit, before the commit that adds
this text. That commit changes only documentation, so no build input differs.

- `make test`: passes, with "all parser unit tests passed".
- `make werror`: passes.
- `make sanitize`: passes.
- `make memcheck`: passes. Valgrind reports 0 errors for the unit tests and for
  the stress run.
- `make stress`: passes with the default seed (0x9e3779b9, 2000 requests).
- `make format-check`: passes.
- `make tidy`: passes with no diagnostics.
- `make fuzz FUZZ_CC=clang FUZZ_TIME=15`: 974089 executions, no errors.
- CI coverage job steps, run locally: `ctest` passes, and the gcov step exits 0
  and prints 99.22% for `openhttp.c`.

Earlier results, kept from runs on earlier trees and not repeated for the final
tree: the stress harness with seed 0x12345678 and 20000 requests, the installed
package job (C and C++ consumers), the CI sanitizer job steps, and `make bench`
recorded in `docs/BENCHMARKS.md`.

## Not verified here

- The GitHub Actions workflow in `.github/workflows/ci.yml` has not run on hosted
  runners. Its commands were run locally, as listed above.
- The macOS and Windows (MSVC) jobs have not run anywhere.
- The 32-bit job (`-m32`) has not run here.
- The hosted CI coverage job has not run. Its gcov step was run locally with the
  same commands on Linux.
- Fuzzing ran for 11 seconds in the final pass and 61 seconds in an earlier pass.
  Longer runs were not done.
- Valgrind ran on the unit tests and one stress configuration only.
- Four executable lines stay uncovered: the 2^64 size guard, the zero-length
  body guard, and the `default:` branch of the pending-CR switch (two lines).
  The Coverage section gives the reason for each. They are not reachable with
  any valid or invalid input the parser accepts or rejects in practice.
