# Benchmarks

`bench/bench_openhttp.c` measures parser throughput on fixed, deterministic
input buffers. It performs no network or file I/O. Each workload feeds the
whole input in one `oh_parser_feed` call, then calls `oh_parser_finish`, and
resets the parser between messages.

## Running

```sh
make bench                 # 5 runs, GCC, -O2
make bench BENCH_RUNS=20   # 1 to 100 runs
./bench_openhttp 5         # direct invocation
```

The runner prints the compiler, whether optimization is enabled, and the run
count. For each workload it reports the median elapsed time over the runs,
the number of requests per run, requests per second, and MB/s (10^6 bytes per
second, computed from the input size).

## Workloads and exact input sizes

| Workload | Input | Bytes per request | Requests per run |
| --- | --- | ---: | ---: |
| `minimal_get` | `GET / HTTP/1.1\r\n\r\n` | 18 | 200000 |
| `typical_16_headers` | `GET /api/items?id=42 HTTP/1.1`, 16 headers named `Host` through `Sec-Fetch-Mode` with values `value-00` to `value-15`, then an empty line | 400 | 50000 |
| `large_headers` | Request line, then eight `X-Large` header lines of 8000 bytes each (excluding CRLF), then an empty line | 64034 | 2000 |
| `fixed_body_64k` | `POST /upload` with `Content-Length: 65536` and 65536 bytes of body | 65584 | 2000 |
| `chunked_body_64k` | `POST /upload` with `Transfer-Encoding: chunked`, 64 chunks of 1024 bytes (`400` hex size line each), then `0`, then an empty trailer section | 66042 | 2000 |

The `large_headers` total of 64034 bytes is within the default 65536-byte total
header limit, so the run measures accepted input close to the limit.

## Results

Recorded on this machine with `make bench` (5 runs, median):

- CPU: Intel Core Ultra 7 256V, 8 logical cores
- OS: Linux 6.18.48-gentoo-llvm, x86_64
- Compiler: GCC 15.3.0 (Gentoo Hardened 15.3.0 p8), `-std=c11 -O2 -g`
- Clang 22.1.8 was not used for the recorded numbers.

| Workload | Median ms | Requests per run | Requests/s | MB/s |
| --- | ---: | ---: | ---: | ---: |
| `minimal_get` | 8.863 | 200000 | 22565186 | 406.17 |
| `typical_16_headers` | 65.356 | 50000 | 765043 | 306.02 |
| `large_headers` | 275.907 | 2000 | 7249 | 464.17 |
| `fixed_body_64k` | 0.348 | 2000 | 5749560 | 377079.14 |
| `chunked_body_64k` | 2.948 | 2000 | 678525 | 44811.17 |

A second `make bench` run on the same code gave medians of 8.915, 66.876,
289.441, 0.338 and 2.754 ms, so run-to-run spread is a few percent.

These numbers are from the current code. Earlier numbers were recorded before
the `consume_crlf` status checks were removed. The minimal GET workload dropped
from 14.894 ms to 8.863 ms. The removal is the only functional change to
`openhttp.c` in between, so it is the likely cause, but I did not isolate it
with a separate build. The header and chunked workloads changed by smaller
amounts.

## Reading the body numbers

The body workloads report very high MB/s. The parser delivers body bytes to
`on_body` as borrowed slices of the input, and the benchmark callback only adds
the slice length. Nothing touches each body byte, so the figure measures the
parser's per-chunk work, not a per-byte copy or scan. A real consumer that reads
or copies body bytes will be bounded by that work.

The header-heavy workloads are the more representative measure of parser
cost. Each header byte passes through the state machine and is copied into the
line buffer.

## Limits of these numbers

- One machine, one compiler, one optimization level. These are not portable
  claims.
- Median of 5 runs. Run-to-run variation was not measured beyond the median.
- The numbers do not include Clang, 32-bit, MSVC or macOS builds. CI runs the
  benchmark smoke test (one run) on Linux, macOS and Windows, but does not
  publish those timings.
- The workloads are synthetic. They do not model a server under load.
