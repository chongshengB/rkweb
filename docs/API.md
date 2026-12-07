# rkweb HTTP interface

All calls are single-request, single-connection. No keep-alive, no chunked
transfer encoding, no multipart. JSON responses are the request result; the
upload itself is a raw body.

## GET /

Returns the gzip-compressed single page (`Content-Encoding: gzip`).

## GET /api/targets

```json
{
  "version": "0.1",
  "ip": "192.168.1.88",
  "allow_full": 1,
  "running": 1,
  "targets": [
    {
      "id": "mmc0",
      "label": "mmc0 160 MiB",
      "bytes": 167772160,
      "self": 1,
      "skip": [[32768, 16744448], [16777216, 131072], [16908288, 131072]]
    }
  ]
}
```

`skip` lists the protected spans of the *current* configuration in bytes
(`[offset, length]`). They are advisory for the UI; the device enforces them.

## GET /api/status

Progress of the current or last job:

```json
{
  "active": 1, "failed": 0, "abort": 0,
  "target": "mmc0", "offset": 32768, "size": 2097152,
  "got": 1048576, "written": 917504, "skipped": 131072,
  "percent": 50, "kibps": 4096, "ms": 250,
  "sha": 0, "sha_ok": 0, "verify": 0, "preserve": 1,
  "err": ""
}
```

`written + skipped` should end up equal to `size` minus the protected bytes
inside the written range; `skipped` counts protected bytes that were left
untouched.

## POST /api/flash

Query parameters:

| name | type | meaning |
| --- | --- | --- |
| `target` | string | target id from `/api/targets`, e.g. `mmc0` |
| `offset` | integer | byte offset in the target, must be block aligned, `0x` accepted |
| `size` | integer | body length; must equal `Content-Length` |
| `preserve` | 0/1 | keep protected spans (default 0, requires `allow-full-write` for 0) |
| `verify` | 0/1 | read back every window after writing it |
| `sha256` | hex | optional, 64 hex chars; compared after the last byte |

Request body: the firmware bytes, `Content-Type: application/octet-stream`,
`Content-Length` required. Errors are returned before the body is consumed when
possible (unknown target, size mismatch, busy, read-only, no memory), so the
browser aborts early.

Response: the same document as `/api/status` for the finished job, with
`"failed"` and `"err"` set on write/sha problems.

Status codes: `200` ok, `400` bad parameters, `403` full write disabled or
read-only target, `404` unknown target, `409` a flash is already running,
`411` no Content-Length, `413` image does not fit, `500` device write error,
`507` window allocation failed.

## POST /api/abort

```json
{"aborted": 1}
```

Sets the abort flag; the writer stops at the next window boundary and the
connection is closed. The partially written region keeps whatever was already
flushed.

## Notes

- `Expect: 100-continue` is answered with an interim `100 Continue`.
- Uploads are accepted on up to 4 concurrent connections so the page can poll
  `/api/status` while a flash POST is in flight; the writer itself is
  single-job.
- `sha256` can only be checked after the data is written (streaming); use
  `verify=1` if you need a guarantee that what landed on the medium matches
  what was sent.
