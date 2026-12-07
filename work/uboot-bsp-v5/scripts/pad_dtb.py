#!/usr/bin/env python3
"""Grow an FDT blob by N bytes of tail padding (updates totalsize).

U-Boot's fdtgrep stage rewrites the blob and drops any padding, but SPL
needs spare room in the FDT to append /fit-images/* nodes before it
hands the tree to ATF. Called from cmd_fdtgrep_u_boot.
"""
import struct
import sys

path = sys.argv[1]
pad = int(sys.argv[2], 0)

d = bytearray(open(path, "rb").read())
magic, total = struct.unpack(">II", d[:8])
if magic != 0xD00DFEED:
    sys.exit("pad_dtb: %s is not an FDT blob" % path)
if len(d) >= total + pad:
    sys.exit(0)  # already padded

d.extend(b"\x00" * (total + pad - len(d)))
struct.pack_into(">I", d, 4, total + pad)
open(path, "wb").write(bytes(d))
print("pad_dtb: %s %d -> %d" % (path, total, total + pad))
