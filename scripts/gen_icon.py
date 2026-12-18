# Generates res/ScreenReplay.ico (normal + recording states, 32x32 32-bit BMP icons).
# Usage: python scripts/gen_icon.py
import math
import os
import struct

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
OUT = os.path.join(ROOT, "res", "ScreenReplay.ico")
os.makedirs(os.path.dirname(OUT), exist_ok=True)


def render(size, recording):
    pixels = []
    c = (size - 1) / 2.0
    half = size * 0.34
    radius = size * 0.09
    for y in range(size):
        row = []
        for x in range(size):
            dx, dy = x - c, y - c
            qx = max(abs(dx) - (half - radius), 0.0)
            qy = max(abs(dy) - (half - radius), 0.0)
            inside = qx * qx + qy * qy <= radius * radius
            r2 = dx * dx + dy * dy
            if not inside:
                row.append((0, 0, 0, 0))
                continue
            # BGRA background: recording -> red, normal -> blue gradient
            if recording:
                b, g, r = (60, 50, 235)
            else:
                t = (y / max(1, size - 1))
                b = int(230 - 40 * t)
                g = int(120 - 30 * t)
                r = int(45 + 15 * t)
            a = 255
            outer = size * 0.27
            inner = size * 0.15
            if recording:
                if r2 <= (size * 0.19) ** 2:
                    b, g, r, a = 245, 245, 245, 255
            else:
                if inner * inner <= r2 <= outer * outer:
                    b, g, r, a = 250, 250, 250, 255
            row.append((b, g, r, a))
        pixels.append(row)
    return pixels


def encode_bmp(pixels):
    size = len(pixels)
    # BITMAPINFOHEADER with height * 2 (XOR + AND masks), bottom-up rows.
    header = struct.pack("<IiiHHIIiiII", 40, size, size * 2, 1, 32, 0, size * size * 4, 0, 0, 0, 0)
    xor = bytearray()
    for y in range(size - 1, -1, -1):
        for (b, g, r, a) in pixels[y]:
            xor += bytes((b, g, r, a))
    and_row = ((size + 31) // 32) * 4
    and_mask = bytes(and_row * size)
    return header + bytes(xor) + and_mask


images = [(32, render(32, False)), (32, render(32, True))]
# ICO directory entries; first image is the normal icon (101), second the same id? RC uses separate ICON resources
# with ids 101/102 from two files. This combined file is convenient for explorer previews.
blobs = [encode_bmp(p) for _, p in images]
offset = 6 + 16 * len(images)
entries = bytearray(struct.pack("<HHH", 0, 1, len(images)))
for (size, _), blob in zip(images, blobs):
    entries += struct.pack("<BBBBHHII", size, size, 0, 0, 1, 32, len(blob), offset)
    offset += len(blob)
with open(OUT, "wb") as f:
    f.write(bytes(entries))
    for blob in blobs:
        f.write(blob)

# Separate single-image files for the resource compiler (ids 101 and 102).
for idx, blob in enumerate(blobs):
    path = os.path.join(ROOT, "res", "icon_norm.ico" if idx == 0 else "icon_rec.ico")
    data = struct.pack("<HHH", 0, 1, 1) + struct.pack("<BBBBHHII", 32, 32, 0, 0, 1, 32, len(blob), 22) + blob
    with open(path, "wb") as f:
        f.write(data)
print("Generated", OUT)
