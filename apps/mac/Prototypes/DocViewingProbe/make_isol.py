#!/usr/bin/env python3
"""Writes a gs.sol/1-shaped file of the given size (header + random body) with F_NOCACHE, so its pages are
not left in the unified buffer cache and a later read by the probe shows up as disk I/O.
   make_isol.py <out.isol> <bytes>"""
import fcntl, json, os, struct, sys
out, size = sys.argv[1], int(sys.argv[2])
header = json.dumps({"schema": "gs.sol/1", "probe": True}, separators=(",", ":")).encode()
fd = os.open(out, os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o644)
fcntl.fcntl(fd, 48, 1)  # F_NOCACHE
os.write(fd, b"GSSOL\0" + struct.pack("<IQ", 1, len(header)) + header)
chunk = os.urandom(8 << 20)
written = 18 + len(header)
while written < size:
    n = min(len(chunk), size - written)
    os.write(fd, chunk[:n])
    written += n
os.fsync(fd)
os.close(fd)
print(out, written)
