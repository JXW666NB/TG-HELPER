#!/usr/bin/env python3
"""Build a TGOS application package (.tgp).

Usage:
    python tgp_pack.py <app-dir> -o app.tgp

The directory must contain app.json and app.py; everything else in it is packaged
relative to that directory (sub-directories are supported).

A package is a compressed archive. Layout (all integers little endian), see tg_pkg.h:

    0   char[4]  "TGP1"
    4   u16      version (1)
    6   u16      flags (0)
    8   u32      total size
    12  u32      CRC-32 of the whole file with this field zeroed
    16  u16      entry count
    18  u16      reserved (0)
    20  entries, 32 bytes each:
           u16 name_len
           u16 kind       0 file
           u32 offset     where the bytes live in the package
           u32 size       bytes stored (compressed size when method is 1)
           u32 crc32      of the uncompressed content
           u32 method     0 stored, 1 raw DEFLATE
           u64 reserved   low 32 bits: uncompressed size
           u32 pad
        followed by the name bytes (no NUL)
    then the payload of every entry, in table order. Directory entries are not needed:
    the installer creates parents as it writes.
"""

import argparse
import json
import os
import struct
import sys
import zlib

MAGIC = b"TGP1"
VERSION = 1
HDR = 20
ENT = 32


def collect(app_dir):
    entries = []
    for root, dirs, files in os.walk(app_dir):
        dirs.sort()
        for name in sorted(files):
            if name.startswith("."):
                continue
            full = os.path.join(root, name)
            rel = os.path.relpath(full, app_dir).replace(os.sep, "/")
            with open(full, "rb") as f:
                entries.append((rel, f.read()))
    return entries


def build(entries, compress=True):
    table_len = sum(ENT + len(n.encode("utf-8")) for n, _ in entries)
    offset = HDR + table_len
    table = b""
    payload = b""
    raw_total = 0
    for name, data in entries:
        raw = name.encode("utf-8")
        if compress:
            co = zlib.compressobj(9, zlib.DEFLATED, -15)  # raw DEFLATE, no zlib header
            packed = co.compress(data) + co.flush()
        else:
            packed = data
        if compress and len(packed) < len(data):
            method, blob = 1, packed
        else:
            method, blob = 0, data
        table += struct.pack("<HHIIIIQI", len(raw), 0, offset, len(blob),
                             zlib.crc32(data) & 0xFFFFFFFF, method, len(data), 0) + raw
        payload += blob
        offset += len(blob)
        raw_total += len(data)
    total = HDR + table_len + len(payload)
    head = MAGIC + struct.pack("<HHIIHH", VERSION, 0, total, 0, len(entries), 0)
    assert len(head) == HDR
    body = head + table + payload
    crc = zlib.crc32(body[:12] + b"\0\0\0\0" + body[16:]) & 0xFFFFFFFF
    return body[:12] + struct.pack("<I", crc) + body[16:], raw_total


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("app_dir")
    ap.add_argument("-o", "--output", required=True)
    ap.add_argument("--store", action="store_true",
                    help="store entries instead of compressing them")
    args = ap.parse_args()

    for need in ("app.json", "app.py"):
        if not os.path.isfile(os.path.join(args.app_dir, need)):
            sys.exit("missing %s in %s" % (need, args.app_dir))
    with open(os.path.join(args.app_dir, "app.json"), "r", encoding="utf-8") as f:
        meta = json.load(f)
    if not meta.get("id"):
        sys.exit("app.json has no id")

    entries = collect(args.app_dir)
    blob, raw_total = build(entries, compress=not args.store)
    with open(args.output, "wb") as f:
        f.write(blob)
    ratio = (100.0 * len(blob) / raw_total) if raw_total else 100.0
    print("packed %d files, %d bytes from %d (%.0f%%) -> %s (%s %s)"
          % (len(entries), len(blob), raw_total, ratio, args.output, meta["id"],
             meta.get("version", "")))


if __name__ == "__main__":
    main()
