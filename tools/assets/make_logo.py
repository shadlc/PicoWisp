"""Render the PicoWisp app mark as a PNG preview and a multi-size Windows icon."""
from pathlib import Path

from PIL import Image, ImageDraw

HERE = Path(__file__).resolve().parents[2] / "client" / "native" / "assets"
SIZE = 1024
SS = 3
CANVAS = SIZE * SS
ICON_SIZES = [(16, 16), (20, 20), (24, 24), (32, 32), (40, 40), (48, 48), (64, 64), (128, 128), (256, 256)]


def bezier(p0, p1, p2, p3, steps=100):
    points = []
    for index in range(steps + 1):
        t = index / steps
        u = 1 - t
        x = u**3 * p0[0] + 3 * u * u * t * p1[0] + 3 * u * t * t * p2[0] + t**3 * p3[0]
        y = u**3 * p0[1] + 3 * u * u * t * p1[1] + 3 * u * t * t * p2[1] + t**3 * p3[1]
        points.append((x, y))
    return points


def arc(cx, cy, radius, start, end, steps=100):
    import math

    return [
        (
            cx + radius * math.cos(math.radians(start + (end - start) * index / steps)),
            cy + radius * math.sin(math.radians(start + (end - start) * index / steps)),
        )
        for index in range(steps + 1)
    ]


def paint_stroke(image, points, width, colour):
    import math

    mask = Image.new("L", image.size, 0)
    draw = ImageDraw.Draw(mask)
    radius = width * SS / 2
    scaled = [(x * SS, y * SS) for x, y in points]
    for (x0, y0), (x1, y1) in zip(scaled, scaled[1:]):
        stamps = max(1, int(math.hypot(x1 - x0, y1 - y0) / (radius * 0.22)))
        for index in range(stamps + 1):
            t = index / stamps
            x = x0 + (x1 - x0) * t
            y = y0 + (y1 - y0) * t
            draw.ellipse((x - radius, y - radius, x + radius, y + radius), fill=255)
    layer = Image.new("RGBA", image.size, colour)
    image.alpha_composite(Image.composite(layer, Image.new("RGBA", image.size, (0, 0, 0, 0)), mask))


def render():
    image = Image.new("RGBA", (CANVAS, CANVAS))
    draw = ImageDraw.Draw(image)
    ink = "#102344"
    draw.rounded_rectangle((24 * SS, 24 * SS, 1000 * SS, 1000 * SS), radius=240 * SS, fill=ink)

    paint_stroke(image, arc(512, 618, 462, -132, -48), 88, "white")

    # Two leaves turn the wisp into a raspberry without crowding the tray icon.
    leaf = bezier((490, 430), (374, 451), (311, 397), (292, 304)) + bezier(
        (292, 304), (405, 283), (471, 324), (490, 430)
    )
    for side in (-1, 1):
        draw.polygon([((512 + side * (x - 512)) * SS, y * SS) for x, y in leaf], fill="#70E89B")

    body = (
        bezier((197, 768), (345, 767), (291, 483), (512, 483))
        + bezier((512, 483), (626, 483), (700, 568), (700, 670))
        + bezier((700, 670), (700, 795), (589, 857), (450, 857))
        + bezier((450, 857), (332, 857), (245, 828), (197, 768))
    )
    draw.polygon([(x * SS, y * SS) for x, y in body], fill="#FF426B")
    for x in (464, 592):
        draw.rounded_rectangle(((x - 34) * SS, 603 * SS, (x + 34) * SS, 716 * SS), radius=34 * SS, fill=ink)
    return image.resize((SIZE, SIZE), Image.Resampling.LANCZOS)


if __name__ == "__main__":
    logo = render()
    logo.save(HERE / "picowisp.png", optimize=True)
    logo.save(HERE / "picowisp.ico", format="ICO", sizes=ICON_SIZES)
