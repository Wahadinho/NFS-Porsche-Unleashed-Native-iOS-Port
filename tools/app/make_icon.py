"""Original app icon: a dark rounded tile with a tachometer (ticks, red zone, needle). Writes a PNG."""
import sys, math, zlib, struct
N = 1024
px = bytearray(N * N * 4)
def put(x, y, c, a=1.0):
    if 0 <= x < N and 0 <= y < N:
        o = (y * N + x) * 4
        for k in range(3): px[o + k] = int(px[o + k] * (1 - a) + c[k] * a)
        px[o + 3] = max(px[o + 3], int(255 * a))
R = 180; M = 80
for y in range(N):
    for x in range(N):
        # rounded square with a vertical gradient
        dx = max(M + R - x, 0, x - (N - M - R)); dy = max(M + R - y, 0, y - (N - M - R))
        if math.hypot(dx, dy) <= R and M <= x < N - M and M <= y < N - M:
            g = 30 + int(25 * y / N)
            put(x, y, (g, g, g + 8))
cx, cy, r = N // 2, N // 2 + 40, 330
for y in range(N):
    for x in range(N):
        d = math.hypot(x - cx, y - cy)
        if r - 14 <= d <= r: put(x, y, (220, 220, 225))
        elif d < r - 14: put(x, y, (14, 14, 18), 0.9)
# ticks from 225 deg to -45 deg, last quarter red
for i in range(41):
    ang = math.radians(225 - 270 * i / 40)
    long_ = i % 5 == 0
    red = i >= 31
    col = (220, 40, 40) if red else (235, 235, 240)
    for t in range(int(r - (70 if long_ else 40)), r - 30):
        for w in range(-6 if long_ else -3, (7 if long_ else 4)):
            x = cx + math.cos(ang) * t - math.sin(ang) * w * 0.5
            y = cy - math.sin(ang) * t - math.cos(ang) * w * 0.5
            put(int(x), int(y), col)
# needle
ang = math.radians(225 - 270 * 0.72)
for t in range(-40, r - 60):
    for w in range(-9, 10):
        k = 1 - abs(w) / 10
        x = cx + math.cos(ang) * t - math.sin(ang) * w * (1 - t / (r * 1.1))
        y = cy - math.sin(ang) * t - math.cos(ang) * w * (1 - t / (r * 1.1))
        put(int(x), int(y), (255, 70, 40), k)
for y in range(cy - 40, cy + 41):
    for x in range(cx - 40, cx + 41):
        if math.hypot(x - cx, y - cy) <= 40: put(x, y, (200, 200, 205))
raw = b''.join(b'\0' + bytes(px[y * N * 4:(y + 1) * N * 4]) for y in range(N))
def ch(t, b): return struct.pack('>I', len(b)) + t + b + struct.pack('>I', zlib.crc32(t + b) & 0xffffffff)
open(sys.argv[1], 'wb').write(b'\x89PNG\r\n\x1a\n' + ch(b'IHDR', struct.pack('>IIBBBBB', N, N, 8, 6, 0, 0, 0)) + ch(b'IDAT', zlib.compress(raw, 6)) + ch(b'IEND', b''))
