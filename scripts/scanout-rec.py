# Records the scanned-out buffer of the first CRTC at each flip it sees, every
# 2nd row of a 1280x800 XRGB buffer, for N seconds. Run as root on the device.
# Usage: python3 scanout-rec.py SECONDS OUTFILE
# Each frame: struct '<dII' (monotonic time, fb id | torn << 31, dma-buf inode),
# then 400 rows of 5120 bytes. Torn: the fb flipped away while being read, and
# the compositor may already have drawn into it; ignore those frames.
# Convert: ffmpeg -f rawvideo -pix_fmt bgr0 -s 1280x400 -i FRAMES.raw f%03d.png
# (strip the 16-byte headers into FRAMES.raw first).
import os, re, fcntl, struct, mmap, time, sys
secs = float(sys.argv[1]); out = open(sys.argv[2], 'wb')
st = open('/sys/kernel/debug/dri/1/state').read()
pid = next(int(m[1]) for m in re.finditer(r'plane\[(\d+)\][^\n]*\n\tcrtc=(\S+)\n\tfb=(\d+)', st)
           if m[2] == 'crtc-0' and int(m[3]))
f = os.open('/dev/dri/card1', os.O_RDWR)
io = lambda nr, sz: (3 << 30) | (sz << 16) | (0x64 << 8) | nr
def cur():
    b = bytearray(32); struct.pack_into('<I', b, 0, pid); fcntl.ioctl(f, io(0xB6, 32), b)
    return struct.unpack_from('<I', b, 8)[0]
def mp(fb):
    b = bytearray(104); struct.pack_into('<I', b, 0, fb); fcntl.ioctl(f, io(0xCE, 104), b)
    h = struct.unpack_from('<I', b, 20)[0]; pitch = struct.unpack_from('<I', b, 36)[0]
    c = bytearray(struct.pack('<IIi', h, 2 | 0o2000000, -1)); fcntl.ioctl(f, io(0x2d, 12), c)
    fd = struct.unpack('<IIi', c)[2]; ino = os.fstat(fd).st_ino
    # mapped afresh each time: a cache by inode or fb id can hand back another buffer
    m = mmap.mmap(fd, pitch * 800, mmap.MAP_SHARED, mmap.PROT_READ)
    os.close(fd); fcntl.ioctl(f, (1 << 30) | (8 << 16) | (0x64 << 8) | 0x09, struct.pack('<II', h, 0))
    return ino, (m, pitch)
last = 0; n = 0; kept = 0; end = time.monotonic() + secs
while time.monotonic() < end:
    c = cur()
    if c == last: time.sleep(0.002); continue
    last = c
    t = time.monotonic(); ino, (m, pitch) = mp(c)
    rows = b''.join(m[y * pitch:y * pitch + 5120] for y in range(0, 800, 2)); m.close()
    n += 1
    torn = cur() != c   # flipped away while reading: marked torn (high bit of fb id)
    out.write(struct.pack('<dII', t, c | (torn << 31), ino)); out.write(rows); kept += not torn
print(f'flips seen {n}, untorn {kept}', file=sys.stderr)
