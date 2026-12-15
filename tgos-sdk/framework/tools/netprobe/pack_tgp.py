import io, os, struct, zlib, sys

def pack(files, out_path):
    """files: list of (name, bytes). Writes a TGP1 package."""
    n = len(files)
    hdr_size = 20
    ent_size = 32
    table = b""
    names = b""
    payload = b""
    data_off = hdr_size + n * ent_size + sum(len(f[0]) for f in files)
    for name, data in files:
        nb = name.encode()
        off = data_off + len(payload)
        table += struct.pack("<HHIIIII", len(nb), 0, off, len(data), zlib.crc32(data) & 0xFFFFFFFF, 0, len(data))
        table += b"\x00" * (ent_size - struct.calcsize("<HHIIIII"))
        names += nb
        payload += data
    total = data_off + len(payload)
    body = table + names + payload
    head = b"TGP1" + struct.pack("<HHIIHH", 1, 0, total, 0, n, 0)
    blob = head + body
    crc = zlib.crc32(blob) & 0xFFFFFFFF
    blob = blob[:12] + struct.pack("<I", crc) + blob[16:]
    open(out_path, "wb").write(blob)
    return len(blob)

if __name__ == "__main__":
    d = r"D:\temp\netprobe"
    files = [("app.py", open(os.path.join(d, "app.py"), "rb").read()),
             ("app.json", open(os.path.join(d, "app.json"), "rb").read())]
    n = pack(files, r"D:\temp\netprobe.tgp")
    print("包已生成: %d 字节" % n)
    # 自检：按 C 的规则验一遍
    blob = open(r"D:\temp\netprobe.tgp", "rb").read()
    assert blob[:4] == b"TGP1"
    ver, flags = struct.unpack("<HH", blob[4:8])
    total, crc = struct.unpack("<II", blob[8:16])
    cnt, resv = struct.unpack("<HH", blob[16:20])
    z = blob[:12] + b"\x00\x00\x00\x00" + blob[16:]
    ok = (zlib.crc32(z) & 0xFFFFFFFF) == crc
    print("自检: ver=%d total=%d/%d count=%d crc_ok=%s" % (ver, total, len(blob), cnt, ok))
    off = 20
    for i in range(cnt):
        e = blob[off:off+32]
        nl, kind, o, sz, ecrc, method, raw = struct.unpack("<HHIIIII", e[:28])
        nm = blob[off+32:off+32+nl].decode()
        good = (zlib.crc32(blob[o:o+sz]) & 0xFFFFFFFF) == ecrc
        print("  entry %-10s kind=%d size=%d method=%d crc_ok=%s" % (nm, kind, sz, method, good))
        off += 32 + nl
