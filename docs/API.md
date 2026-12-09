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

## GET /api/dump

Exports a byte range of a target as a binary attachment, for pulling a
partition back out of the board before overwriting it.

| name | type | meaning |
| --- | --- | --- |
| `target` | string | target id from `/api/targets`, e.g. `mmc0` |
| `offset` | integer | byte offset, block aligned |
| `size` | integer | byte count, block aligned, must stay inside the target |
| `name` | string | optional base name for the download file |

Response: `200 OK`, `Content-Type: application/octet-stream`,
`Content-Disposition: attachment; filename="<name>.bin"`, and
`Content-Length: <size>`. The body is the device content, unmodified.

The device range is read one 64 KiB window at a time and pushed into the socket
as it drains, so the size of the partition does not matter. Because the status
line is already on the wire before the first block is read, a read error can
only tear the connection down; the browser then reports a failed or truncated
download.

Status codes: `400` range not block aligned or out of bounds, `404` unknown
target or device gone, `409` another export is running or a flash is in
progress, `507` no memory for the window.

## GET /api/dumpstat

```json
{"active": 1, "seq": 5, "got": 1048576, "size": 8388608, "percent": 12}
```

`seq` goes up on every start, which lets the page tell a fresh export from the
leftover counters of the previous one. `got` and `size` stay valid after the
export ends so the page can show the final numbers. `/api/dumpstat` is polled
while the attachment is downloading.

## POST /api/uboot

Writes the U-Boot payload to the boot device at the start of the `uboot`
partition (offset 0x800000, 4 MiB). The request body carries only that slice,
so the `security` region (4-8 MiB) and the `trust` region (12-16 MiB) are
never touched and the ATF survives an upgrade.

| name | type | meaning |
| --- | --- | --- |
| `keepenv` | 0/1 | default 1: leave the existing environment block untouched |
| `keepgpt` | 0/1 | default 1: skip bytes 0-0x4400, so the protected MBR and the primary GPT are kept |
| `verify` | 0/1 | read back every window after writing it |

Request body: the whole `uboot.img`, `Content-Length` required. The target is
always the device U-Boot booted from; the offset is 0 and the length is the
body length.

With `keepgpt=1` the first 34 sectors (protected MBR plus the primary GPT,
which covers 0 through 0x4400) are excluded from the write, so the partition
table survives the upgrade and the system still boots from the same layout.
Clear it only when the image really carries its own partition table.

With `keepenv=1` the environment block (at `CONFIG_ENV_OFFSET`, sized
`CONFIG_ENV_SIZE` of this build) is skipped and the rest of the image is
written, so the saved startup parameters survive the upgrade. With
`keepenv=0` the whole range is written and the image's own environment block
takes over.

A failure mid-transfer leaves the loader region half written, so a power loss
during the write can make the board unbootable until it is recovered through
maskrom. Response: the `/api/status` document of the finished job.

Status codes: `400` bad parameters, `403` full write disabled on this board or
read-only target, `404` boot device not found, `409` another job is running,
`411` no Content-Length, `413` image does not fit, `500` environment offset
unknown for this build, `507` window allocation failed.

## POST /api/abort

```json
{"aborted": 1}
```

Sets the abort flag; the writer stops at the next window boundary and the
connection is closed. The partially written region keeps whatever was already
flushed.

## Notes

- `Expect: 100-continue` is answered with an interim `100 Continue`.
- Uploads are accepted on up to six concurrent connections so the page can poll
  `/api/status` while a flash POST is in flight; the writer itself is
  single-job.
- A flash and a partition export never overlap: starting either one while the
  other is running is refused with `409`.
- `sha256` can only be checked after the data is written (streaming); use
  `verify=1` if you need a guarantee that what landed on the medium matches
  what was sent.
