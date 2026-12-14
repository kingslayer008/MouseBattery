"""Generate assets/icon.ico (battery chip on a rounded tile) without Pillow."""
import math, os, struct, zlib

OUT = os.path.join(os.path.dirname(__file__), "..", "assets", "icon.ico")
SIZES = [16, 20, 24, 32, 40, 48, 64, 128, 256]
SS = 4  # supersampling

# palette
TILE_TOP = (44, 47, 54)
TILE_BOT = (30, 32, 37)
WHITE = (245, 246, 248)
GREEN = (74, 222, 138)
GREEN_DARK = (38, 170, 96)


def lerp(a, b, t):
    return tuple(int(round(a[i] + (b[i] - a[i]) * t)) for i in range(3))


def rounded_box(x, y, l, t, r, b, rad):
    cx, cy = (l + r) / 2.0, (t + b) / 2.0
    hw, hh = max(0.0, (r - l) / 2.0 - rad), max(0.0, (b - t) / 2.0 - rad)
    qx, qy = abs(x - cx) - hw, abs(y - cy) - hh
    ax, ay = max(qx, 0.0), max(qy, 0.0)
    return math.hypot(ax, ay) + min(max(qx, qy), 0.0) - rad


def coverage(x, y, box, rad):
    d = rounded_box(x, y, *box, rad)
    return min(1.0, max(0.0, 0.5 - d))


def render(size):
    """Return RGBA rows (top-down) at the target size."""
    n = size * SS
    # accumulate straight RGBA in float
    px = [[[0.0, 0.0, 0.0, 0.0] for _ in range(n)] for _ in range(n)]

    def blend(x, y, rgb, a):
        if a <= 0:
            return
        d = px[y][x]
        ia = 1.0 - a
        d[0] = rgb[0] * a + d[0] * ia
        d[1] = rgb[1] * a + d[1] * ia
        d[2] = rgb[2] * a + d[2] * ia
        d[3] = a + d[3] * ia

    # tile
    inset = n * 0.045
    tile = (inset, inset, n - inset, n - inset)
    t_rad = n * 0.235
    for y in range(n):
        for x in range(n):
            c = coverage(x + 0.5, y + 0.5, tile, t_rad)
            if c > 0:
                blend(x, y, lerp(TILE_TOP, TILE_BOT, y / n), c)

    # battery: body + nub
    bl = n * 0.185
    br = n * 0.755
    bt = n * 0.355
    bb = n * 0.645
    b_rad = n * 0.055
    stroke = max(n * 0.052, 1.0)
    nl, nr = br + n * 0.045, br + n * 0.045 + n * 0.062
    nt, nb = n * 0.452, n * 0.548
    n_rad = n * 0.018

    for y in range(n):
        for x in range(n):
            cx, cy = x + 0.5, y + 0.5
            outer = coverage(cx, cy, (bl, bt, br, bb), b_rad)
            inner = coverage(cx, cy, (bl + stroke, bt + stroke, br - stroke, bb - stroke),
                             max(0.0, b_rad - stroke))
            ring = max(0.0, outer - inner)
            if ring > 0:
                blend(x, y, WHITE, ring)
            if inner > 0:
                blend(x, y, WHITE, inner * 0.10)
            # charge fill (72%)
            fl = bl + stroke * 1.6
            fr = fl + (br - stroke * 1.6 - fl) * 0.72
            ft = bt + stroke * 1.6
            fb = bb - stroke * 1.6
            fill_rad = max(0.0, b_rad - stroke * 1.6)
            edge = min(1.0, max(0.0, fr - cx + 0.5)) if cx < fr else 0.0
            fc = coverage(cx, cy, (fl, ft, fr, fb), fill_rad) * edge
            if fc > 0:
                blend(x, y, lerp(GREEN, GREEN_DARK, (cy - ft) / max(1.0, fb - ft)), fc)
            # nub
            nc = coverage(cx, cy, (nl, nt, nr, nb), n_rad)
            if nc > 0:
                blend(x, y, WHITE, nc * 0.92)

    # downsample to size
    out = []
    for y in range(size):
        row = []
        for x in range(size):
            r = g = b = a = 0.0
            for dy in range(SS):
                for dx in range(SS):
                    p = px[y * SS + dy][x * SS + dx]
                    r += p[0] * p[3]
                    g += p[1] * p[3]
                    b += p[2] * p[3]
                    a += p[3]
            cnt = SS * SS
            if a > 0:
                row.append((int(r / a), int(g / a), int(b / a), int(255 * a / cnt)))
            else:
                row.append((0, 0, 0, 0))
        out.append(row)
    return out


def rgba_png(rows, size):
    raw = b""
    for row in rows:
        raw += b"\x00" + b"".join(struct.pack("BBBB", *p) for p in row)

    def chunk(tag, data):
        return (struct.pack(">I", len(data)) + tag + data +
                struct.pack(">I", zlib.crc32(tag + data) & 0xFFFFFFFF))

    return (b"\x89PNG\r\n\x1a\n" +
            chunk(b"IHDR", struct.pack(">IIBBBBB", size, size, 8, 6, 0, 0, 0)) +
            chunk(b"IDAT", zlib.compress(raw, 9)) +
            chunk(b"IEND", b""))


def rgba_bmp(rows, size):
    header = struct.pack("<IiiHHIIiiII", 40, size, size * 2, 1, 32, 0, size * size * 4, 0, 0, 0, 0)
    body = b""
    for row in reversed(rows):
        for r, g, b, a in row:
            body += struct.pack("BBBB", b, g, r, a)
    mask_row = ((size + 31) // 32) * 4
    return header + body + b"\x00" * (mask_row * size)


def main():
    images = []
    for s in SIZES:
        rows = render(s)
        data = rgba_png(rows, s) if s >= 96 else rgba_bmp(rows, s)
        images.append((s, data))

    header = struct.pack("<HHH", 0, 1, len(images))
    offset = len(header) + 16 * len(images)
    dirs, blobs = b"", b""
    for s, data in images:
        dirs += struct.pack("<BBBBHHII", s if s < 256 else 0, s if s < 256 else 0,
                            0, 0, 1, 32, len(data), offset)
        blobs += data
        offset += len(data)

    os.makedirs(os.path.dirname(OUT), exist_ok=True)
    with open(OUT, "wb") as f:
        f.write(header + dirs + blobs)
    print(f"wrote {OUT} ({os.path.getsize(OUT)} bytes, {len(images)} sizes)")


if __name__ == "__main__":
    main()
