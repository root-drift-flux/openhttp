# openhttp design

This document describes the grammar the parser accepts, the byte accounting
used for limits, the meaning of every error offset, and the state machine.
This file is the reference for the grammar, limits and error offsets. Tests
check the behavior described here.

## Scope

openhttp is a strict incremental HTTP/1.1 request parser. It consumes bytes
supplied by the caller, invokes callbacks synchronously, and never performs
I/O. It does not validate URI semantics, decode content, or enforce semantic
rules such as the presence of `Host`.

Out of scope for v1: HTTP/1.0, HTTP/0.9, HTTP/2, HTTP/3, responses, upgrades,
chunk extensions (rejected), content decoding, and multipart bodies.

## State machine

The parser is a single state machine with these explicit states:

| State | Meaning |
| --- | --- |
| `REQUEST_LINE` | Reading `method SP target SP version` up to CRLF. |
| `HEADERS` | Reading header field lines up to the empty line. |
| `FIXED_BODY` | Reading exactly `Content-Length` body bytes. |
| `CHUNK_SIZE` | Reading hexadecimal chunk-size digits up to CRLF. |
| `CHUNK_DATA` | Reading exactly `chunk size` bytes of chunk data. |
| `CHUNK_DATA_CRLF` | Expecting the CRLF that follows chunk data. |
| `TRAILERS` | Reading trailer field lines up to the empty line. |
| `FAILED` | Sticky error state; cleared only by reset or destroy. |

A message with no body moves from `HEADERS` directly to message complete. The
parser never recurses. A message that completes returns to `REQUEST_LINE` at
the next input byte, which is how pipelining works.

## Line endings

- Lines end in CRLF only. A bare LF is a syntax error. A bare CR is a syntax
  error, including inside chunk-size lines.
- A CR is counted in `bytes_consumed` when it arrives, even if the LF has not
  arrived yet. The LF then adds one more byte. This keeps the counter equal to
  the number of bytes actually consumed at every point, including when a feed
  ends between CR and LF.
- A CR that is not followed by LF is detected at the next byte. The error
  offset for that case is the offset of the CR, not the offset of the byte
  that followed it. This rule holds for request lines, header lines, chunk-size
  lines and trailer lines. Examples from the unit tests, with zero-based
  offsets: `GET / HTTP/1.1\rX` fails at offset 14, `GET / HTTP/1.1\r\nX: a\rY\r\n\r\n`
  fails at offset 20, and a chunk line `1\r\nA\rX` fails at offset 51.
- After any failure, `oh_parser_bytes_consumed` equals the error offset. The
  failing CR is therefore not counted in the failed state, even though it was
  counted while the parser was still accepting input.

## Request line

`method SP request-target SP HTTP/1.1 CRLF`

- Method: one or more `tchar` bytes (`!#$%&'*+-.^_`|~`, ASCII letters, digits).
- Target: one or more bytes in `0x21..0x7E`. No decoding or validation.
- Version: exactly `HTTP/1.1`, case-sensitive. Any other version is a syntax
  error.
- Exactly one SP separates each component. Leading or trailing SP is an error.

## Header and trailer fields

`field-name ":" OWS field-value OWS CRLF`

- Field name: one or more `tchar` bytes, case preserved.
- Field value: zero or more of HTAB, SP, `0x21..0x7E`, or obs-text
  `0x80..0xFF`. Other controls, including CR, LF, NUL and DEL, are errors.
- OWS (SP and HTAB) is trimmed from both ends of the value before the callback.
  The delivered value excludes surrounding OWS and is never NUL-terminated.
- Empty values are allowed.
- A line starting with SP or HTAB inside the header section is obs-fold and is
  rejected.
- A line without a colon is a syntax error. Its error offset is the CR that
  ends the line.

## Content-Length

- At most one `Content-Length` header. A duplicate is a syntax error even when
  the values match.
- The value, after OWS trim, must be one or more ASCII digits. Signs, internal
  spaces and empty values are errors. Leading zeros are allowed.
- The digits are accumulated in `uint64_t`. An overflow is a syntax error at
  the digit that would overflow.
- A value greater than `max_body_bytes` is `OH_LIMIT_EXCEEDED`. Its offset is
  the first digit of the value.
- `Content-Length` together with `Transfer-Encoding` is a syntax error whichever
  header comes first.

## Transfer-Encoding

- At most one `Transfer-Encoding` header.
- After OWS trim, the value must match `chunked` ASCII case-insensitively.
  Coding lists, commas and parameters are rejected.
- The only accepted coding is `chunked`.

## Chunked body

- Chunk-size line: one or more hexadecimal digits, then CRLF. Leading zeros
  are allowed. Extensions (`;...`), whitespace, signs and any other byte are
  rejected.
- The chunk-size line is bounded by `max_header_line`. Its byte count is the
  number of bytes before the CR, leading zeros included, and it restarts at
  every chunk-size line. The first byte over the limit fails with
  `OH_LIMIT_EXCEEDED` at its own offset, as header lines do.
- The size is accumulated in `uint64_t`; an overflowing digit is a syntax error
  at that digit.
- Chunk data is delivered through `on_body` as it arrives, then CRLF is
  required.
- A zero-size chunk starts the trailer section. The trailer section is a
  sequence of field lines ended by an empty line.
- Trailers count against `max_header_count` and `max_total_header_bytes`.
  They are delivered through `on_trailer` when that callback is set; otherwise
  they are validated and discarded.
- `Content-Length` and `Transfer-Encoding` are forbidden as trailer names. The
  error offset is the start of that trailer line.
- Total decoded body bytes are checked against `max_body_bytes` when each
  chunk-size line is complete. Exceeding it is `OH_LIMIT_EXCEEDED` with the
  offset of the start of that chunk-size line.

## Limits and byte accounting

Limits are checked per message; counters reset at the start of each request.

- `max_request_line` (default 8192): request-line bytes excluding CRLF.
- `max_header_line` (default 8192): one header, trailer or chunk-size line's
  bytes excluding CRLF. For header lines, name, colon and value are all counted.
  For chunk-size lines, the hexadecimal digits are counted.
- `max_header_count` (default 100): headers and trailers combined in one
  message. The request line is not a header.
- `max_total_header_bytes` (default 65536): request-line bytes plus every
  header and trailer line's bytes, excluding CRLF terminators and the empty
  terminating line.
- `max_body_bytes` (default 64 MiB, `UINT64_MAX` disables): Content-Length
  value, and the total of chunk sizes.

A limit is exceeded when the byte that would take a counter past its limit
arrives. That byte's offset is reported. For example, with
`max_request_line = 40`, the 41st request-line byte (offset 40) is the error
offset. A line of exactly 40 bytes followed by CRLF is accepted.

Header count is checked when the first byte of a new header line arrives, so
the error offset is that byte's offset.

## Error offsets

`oh_error.offset` is a zero-based absolute stream offset. It is defined as
follows:

| Error | Offset |
| --- | --- |
| Invalid byte in a token or value | Offset of that byte. |
| Bare CR, or CR not followed by LF | Offset of the CR. |
| Missing version or missing header colon | Offset of the CR ending the line. |
| Empty chunk-size line | Offset of the CR ending the line. |
| Line or byte-total limit | Offset of the byte that would exceed the limit. |
| Chunk-size line over `max_header_line` | Offset of the first byte over the limit. |
| Header count limit | Offset of the first byte of the excess line. |
| Content-Length limit | Offset of the first digit of the value. |
| Chunk total exceeds body limit | Offset of the start of the chunk-size line. |
| Forbidden trailer name | Offset of the start of the trailer line. |
| Duplicate Content-Length, Transfer-Encoding, or conflict | Offset of the start of the offending line. |
| Callback abort | Offset after the callback's complete line, after its CRLF. |

After success, `oh_parser_error` reports `OH_OK` with the bytes consumed so
far. `oh_parser_bytes_consumed` returns the same counter at all times.

## Callback abort

Callbacks return `OH_OK` to continue. Any other value is treated as
`OH_ABORTED`. On abort:

- `feed` returns `OH_ABORTED`.
- The recorded error is `OH_ABORTED` at the offset described above.
- `bytes_consumed` equals the offset of that error.
- The parser is in `FAILED` until reset or destroy.

Header callbacks run after the CRLF of their line has been consumed, so the
abort offset is the byte after the line. Body callbacks run for slices of the
data that was just consumed.

Calling `reset`, `feed`, or `destroy` on the same parser from inside a callback
is unsupported.

## Callback order

For each message:

1. `on_request` once, with method, target and version slices.
2. `on_header` for each header, in input order.
3. `on_headers_complete` once, with `content_length` (0 when absent) and the
   `chunked` flag.
4. `on_body` for each non-empty slice of body bytes, in arrival order.
5. `on_trailer` for each trailer, in order, after the last body callback.
6. `on_message_complete` once.

Slices passed to callbacks are borrowed. They are valid only during the call.

## Memory

- `oh_parser_create` allocates the parser and a fixed line buffer sized to the
  larger of the two line limits. Nothing else is allocated afterwards.
- `feed`, `finish`, `reset`, `bytes_consumed` and `error` do not allocate.
- Allocation failure during create returns `OH_OUT_OF_MEMORY`, records it in
  `out_error` when provided, leaves `*out_parser` NULL, and frees everything
  already allocated. `create` makes two allocations (the parser and the line
  buffer). The tests fail each of them under `OPENHTTP_TESTING`.

## Thread safety

A parser is not thread-safe. The caller must serialize all calls on one
parser. Separate parsers are independent.

## Verification approach

- Expected values in tests come from the spec and from hand-counted byte
  offsets, not from the parser's current output.
- Every test sample is also fed one byte at a time and at every single split
  point in two chunks. Callbacks and error offsets must match the whole-buffer
  run.
- The stress harness compares against a canonical event trace, so chunk
  boundaries cannot change the comparison.
- The fuzzer compares a whole-buffer feed against a fuzzer-chosen chunk
  schedule and checks that the status, error offset and consumed count agree.
