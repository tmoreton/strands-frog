# /// script
# requires-python = ">=3.11"
# dependencies = ["pillow==13.0.0"]
# ///
"""Paint editable Tamagotchi-style cells and bake native LVGL frame data."""

from pathlib import Path
import re
import struct
from xml.sax.saxutils import escape

from PIL import Image, ImageDraw

ASSETS = Path(__file__).resolve().parent
SCALE = 8
PALETTE = {
    "outline": "#285a28",
    "shadow": "#75ac32",
    "skin": "#b6df4a",
    "light": "#d5ec71",
    "white": "#fffde6",
    "pupil": "#243c27",
    "belly": "#f3edb1",
    "cheek": "#ef7d8a",
    "tongue": "#f5829b",
    "tongue_light": "#ffb2be",
    "purple": "#8464bb",
    "purple_light": "#b79bdf",
    "purple_shadow": "#584082",
    "gold": "#f2ce62",
    "gold_shadow": "#b38e3d",
    "blue": "#9ac5dc",
    "blue_shadow": "#536b8a",
    "navy": "#304660",
    "silver": "#d6e3df",
    "silver_light": "#fff8df",
    "silver_shadow": "#8aabb4",
}
POSES = (
    "IDLE", "BLINK", "CROUCH", "HOP", "LISTEN", "THINK_LEFT",
    "THINK_RIGHT", "HAPPY", "WINK", "WORRIED", "TALK",
    "WAVE_LIFT", "WAVE_IN", "WAVE_MID", "WAVE_OUT",
    "TONGUE_SHORT", "TONGUE_LONG",
)


class Painter:
    def __init__(self, width, height):
        self.image = Image.new("RGBA", (width, height))
        self.draw = ImageDraw.Draw(self.image)

    def rect(self, box, color):
        self.draw.rectangle(box, fill=PALETTE.get(color, color))

    def polygon(self, points, color):
        self.draw.polygon(points, fill=PALETTE.get(color, color))

    def line(self, points, color, width=1):
        self.draw.line(points, fill=PALETTE.get(color, color), width=width)

    def scaled(self, scale=SCALE):
        return self.image.resize((self.image.width * scale, self.image.height * scale),
                                 Image.Resampling.NEAREST)


def draw_frog(pose):
    p = Painter(27, 22)
    # The broad flat face, eye bumps, and splayed feet use whole display cells.
    p.polygon(((7, 13), (20, 13), (20, 16), (22, 16), (22, 18),
               (24, 18), (24, 20), (17, 20), (17, 19), (10, 19),
               (10, 20), (2, 20), (2, 18), (5, 18), (5, 16), (7, 16)), "outline")
    p.rect((8, 14, 19, 18), "skin")
    p.rect((6, 17, 9, 19), "shadow")
    p.rect((18, 17, 21, 19), "shadow")
    p.rect((3, 19, 9, 19), "skin")
    p.rect((18, 19, 23, 19), "skin")
    p.rect((4, 19, 5, 19), "belly")
    p.rect((21, 19, 22, 19), "belly")
    p.rect((10, 14, 17, 17), "belly")
    p.rect((9, 15, 18, 16), "belly")
    p.rect((10, 17, 17, 18), "light")

    p.polygon(((6, 3), (11, 3), (11, 4), (12, 4), (12, 6),
               (15, 6), (15, 4), (16, 4), (16, 3), (21, 3),
               (21, 4), (22, 4), (22, 7), (23, 7), (23, 8),
               (24, 8), (24, 12), (23, 12), (23, 14),
               (20, 14), (20, 15), (7, 15), (7, 14), (4, 14),
               (4, 13), (3, 13), (3, 9), (4, 9), (4, 7),
               (5, 7), (5, 4), (6, 4)), "outline")
    p.polygon(((6, 4), (10, 4), (10, 5), (11, 5), (11, 7),
               (16, 7), (16, 5), (17, 5), (17, 4), (20, 4),
               (20, 5), (21, 5), (21, 8), (22, 8), (22, 9),
               (23, 9), (23, 12), (22, 12), (22, 13),
               (19, 13), (19, 14), (8, 14), (8, 13),
               (5, 13), (5, 12), (4, 12), (4, 9), (5, 9),
               (5, 8), (6, 8)), "skin")
    p.rect((6, 4, 10, 7), "skin")
    p.rect((17, 4, 20, 8), "skin")
    p.rect((7, 4, 9, 4), "light")
    p.rect((18, 4, 20, 4), "light")
    p.rect((7, 14, 20, 14), "shadow")

    def eye(x, closed=False, look=0, happy=False):
        if closed:
            if happy:
                p.rect((x + 1, 6, x + 3, 6), "pupil")
                p.rect((x, 7, x, 7), "pupil")
                p.rect((x + 4, 7, x + 4, 7), "pupil")
            else:
                p.rect((x, 7, x + 4, 7), "pupil")
            return
        p.rect((x, 5, x + 4, 8), "white")
        p.rect((x + 1, 4, x + 3, 9), "white")
        p.rect((x + 2 + look, 6, x + 3 + look, 8), "pupil")
        p.rect((x + 2 + look, 6, x + 2 + look, 6), "white")

    closed = pose in ("BLINK", "CROUCH", "HAPPY")
    look = -1 if pose == "THINK_LEFT" else 0
    eye(6, closed=closed, look=look, happy=pose == "HAPPY")
    eye(17, closed=closed or pose == "WINK", look=look, happy=pose in ("HAPPY", "WINK"))
    p.rect((4, 10, 6, 11), "cheek")
    p.rect((21, 10, 23, 11), "cheek")
    if pose in ("HAPPY", "WINK", "TALK"):
        p.rect((11, 11, 16, 12), "pupil")
        p.rect((12, 13, 15, 13), "pupil")
        p.rect((12, 12, 15, 12), "tongue")
        if pose == "TALK":
            p.rect((11, 10, 16, 12), "pupil")
            p.rect((12, 12, 15, 12), "tongue")
    elif pose == "LISTEN":
        p.rect((13, 11, 14, 12), "pupil")
    elif pose == "WORRIED":
        p.rect((12, 11, 15, 11), "pupil")
        p.rect((11, 12, 11, 12), "pupil")
        p.rect((16, 12, 16, 12), "pupil")
        p.line(((7, 3), (9, 3), (10, 4)), "pupil")
        p.line(((17, 4), (18, 3), (20, 3)), "pupil")
    elif pose.startswith("THINK"):
        x = 11 if pose == "THINK_LEFT" else 13
        p.rect((x, 12, x + 3, 12), "pupil")
    else:
        p.rect((11, 11, 11, 11), "pupil")
        p.rect((16, 11, 16, 11), "pupil")
        p.rect((12, 12, 15, 12), "pupil")

    # The two tongue poses share a mouth anchor for a short extend/retract cycle.
    if pose.startswith("TONGUE"):
        stop = 20 if pose == "TONGUE_SHORT" else 25
        p.rect((13, 12, stop, 12), "tongue")
        p.rect((14, 13, stop - 1, 13), "tongue")
        p.rect((stop, 11, stop, 12), "tongue_light")

    # Front paws remain low so costumes and facial expressions stay legible.
    p.rect((8, 15, 9, 17), "outline")
    p.rect((9, 15, 10, 18), "skin")
    p.rect((17, 15, 18, 18), "skin")
    p.rect((19, 15, 19, 17), "outline")
    if pose.startswith("WAVE"):
        p.rect((17, 15, 20, 18), "skin")
        hand = {
            "WAVE_LIFT": (22, 13),
            "WAVE_IN": (21, 10),
            "WAVE_MID": (23, 9),
            "WAVE_OUT": (24, 10),
        }[pose]
        hx, hy = hand
        p.line(((19, 16), (hx, hy + 1)), "outline", width=3)
        p.line(((19, 16), (hx, hy + 1)), "skin", width=2)
        p.rect((hx - 1, hy, hx + 1, hy + 2), "skin")
        p.rect((hx, hy - 1, hx, hy), "light")

    if pose == "CROUCH":
        squashed = Image.new("RGBA", (27, 22))
        squashed.alpha_composite(p.image.resize((27, 18), Image.Resampling.NEAREST), (0, 3))
        return squashed.resize((216, 176), Image.Resampling.NEAREST)
    return p.scaled()


def draw_wizard():
    p = Painter(21, 8)
    p.polygon(((5, 5), (8, 2), (10, 0), (14, 0), (16, 1),
               (13, 1), (12, 3), (14, 5), (17, 5), (17, 6),
               (15, 7), (5, 7), (3, 6), (3, 5)), "purple_shadow")
    p.polygon(((6, 5), (9, 2), (10, 1), (13, 1), (11, 3),
               (13, 5)), "purple")
    p.rect((7, 5, 13, 5), "cheek")
    p.rect((4, 6, 16, 6), "purple_light")
    p.rect((9, 4, 9, 4), "gold")
    p.rect((11, 2, 11, 2), "gold")
    p.rect((2, 2, 2, 4), "gold")
    p.rect((1, 3, 3, 3), "gold")
    p.rect((18, 3, 18, 5), "gold")
    p.rect((17, 4, 19, 4), "gold")
    return p.scaled()


def draw_garden():
    p = Painter(21, 8)
    p.line(((3, 7), (5, 6), (9, 7), (11, 7), (15, 6), (18, 7)), "shadow")
    p.rect((4, 6, 5, 6), "skin")
    p.rect((14, 6, 16, 6), "skin")
    for x, y, petal in ((5, 5, "cheek"), (10, 6, "white"), (15, 5, "purple_light")):
        p.rect((x - 1, y, x + 1, y), petal)
        p.rect((x, y - 1, x, y + 1), petal)
        p.rect((x, y, x, y), "gold")
    p.rect((7, 6, 7, 6), "light")
    p.rect((12, 6, 12, 6), "skin")
    return p.scaled()


def draw_crown():
    p = Painter(27, 22)
    p.polygon(((7, 2), (9, 3), (11, 2), (13, 0), (15, 2),
               (17, 3), (19, 2), (19, 5), (7, 5)), "gold_shadow")
    p.polygon(((8, 3), (10, 4), (13, 1), (16, 4), (18, 3),
               (18, 4), (8, 4)), "gold")
    p.rect((8, 5, 18, 5), "gold")
    p.rect((10, 4, 10, 4), "cheek")
    p.rect((13, 3, 13, 4), "blue")
    p.rect((16, 4, 16, 4), "cheek")
    return p.scaled()


def draw_knight():
    p = Painter(27, 22)
    p.polygon(((9, 2), (17, 2), (17, 3), (21, 3), (23, 5),
               (23, 12), (22, 12), (22, 14), (19, 14), (19, 15),
               (8, 15), (8, 14), (5, 14), (4, 12), (4, 5), (6, 3), (9, 3)), "navy")
    p.polygon(((9, 3), (17, 3), (17, 4), (21, 4), (22, 6),
               (22, 12), (21, 13), (19, 13), (19, 14), (8, 14),
               (8, 13), (5, 12), (5, 6), (7, 4), (9, 4)), "silver_shadow")
    p.rect((7, 4, 20, 4), "silver")
    p.rect((8, 3, 18, 3), "silver_light")
    # The open visor leaves the full eyes, cheeks, and mouth visible.
    p.rect((6, 5, 21, 12), (0, 0, 0, 0))
    p.rect((8, 13, 19, 13), (0, 0, 0, 0))
    p.rect((12, 0, 14, 2), "cheek")
    p.rect((14, 0, 17, 0), "cheek")
    p.rect((5, 8, 5, 11), "silver_light")
    p.rect((22, 8, 22, 11), "silver")
    p.rect((4, 8, 4, 8), "gold")
    p.rect((23, 8, 23, 8), "gold")
    return p.scaled()


def draw_astronaut():
    p = Painter(27, 22)
    outer = ((8, 0), (19, 0), (19, 1), (22, 1), (22, 2), (24, 2),
             (24, 4), (25, 4), (25, 13), (24, 13), (24, 15),
             (22, 15), (22, 16), (19, 16), (19, 17), (8, 17),
             (8, 16), (5, 16), (5, 15), (3, 15), (3, 13), (2, 13),
             (2, 4), (3, 4), (3, 2), (5, 2), (5, 1), (8, 1))
    p.line(outer + (outer[0],), "blue")
    p.line(((8, 1), (6, 1), (6, 2), (4, 2), (4, 4), (3, 4), (3, 7)), "white")
    p.rect((24, 9, 24, 11), "blue_shadow")
    p.rect((7, 16, 20, 17), "navy")
    p.rect((8, 16, 19, 16), "silver_light")
    p.rect((9, 17, 18, 17), "silver")
    p.rect((13, 17, 14, 17), "blue")
    return p.scaled()


def draw_star():
    p = Painter(7, 7)
    p.polygon(((3, 0), (4, 2), (6, 3), (4, 4), (3, 6), (2, 4), (0, 3), (2, 2)), "gold")
    p.rect((3, 1, 3, 5), "white")
    p.rect((1, 3, 5, 3), "white")
    return p.scaled(4)

def draw_heart():
    p = Painter(8, 8)
    p.polygon(((1, 1), (2, 1), (3, 2), (4, 2), (5, 1), (6, 1),
               (7, 2), (7, 4), (4, 7), (3, 7), (0, 4), (0, 2)), "cheek")
    p.rect((1, 2, 2, 2), "tongue_light")
    return p.scaled(4)


def draw_fly():
    p = Painter(8, 8)
    p.polygon(((0, 1), (2, 1), (3, 3), (3, 4), (1, 4), (0, 3)), "blue")
    p.polygon(((5, 1), (7, 1), (7, 3), (5, 4), (4, 4), (4, 3)), "blue")
    p.rect((1, 1, 1, 2), "white")
    p.rect((6, 1, 6, 2), "white")
    p.rect((2, 3, 5, 4), "navy")
    p.rect((3, 5, 4, 6), "blue_shadow")
    p.rect((2, 3, 2, 3), "white")
    p.rect((5, 3, 5, 3), "white")
    p.rect((2, 6, 2, 7), "gold_shadow")
    p.rect((5, 6, 5, 7), "gold_shadow")
    return p.scaled(4)


def pack_rgb565(image):
    rgb = image.convert("RGB").get_flattened_data()
    pixels = [(r >> 3) << 11 | (g >> 2) << 5 | (b >> 3) for r, g, b in rgb]
    return struct.pack(f"<{len(pixels)}H", *pixels)


def write_svg(name, image):
    # The SVG is an inspectable pixel map with no renderer-dependent smoothing.
    width, height = image.size
    pixels = image.load()
    rows = []
    for y in range(height):
        x = 0
        while x < width:
            color = pixels[x, y]
            run = 1
            while x + run < width and pixels[x + run, y] == color:
                run += 1
            if color[3]:
                fill = "#%02x%02x%02x" % color[:3]
                rows.append(f'  <rect x="{x}" y="{y}" width="{run}" height="1" fill="{fill}"/>')
            x += run
    content = (
        f'<svg xmlns="http://www.w3.org/2000/svg" width="{width}" height="{height}" '
        f'viewBox="0 0 {width} {height}" shape-rendering="crispEdges">\n'
        f'  <title>{escape(name.removesuffix(".svg").replace("-", " ").title())}</title>\n'
        + "\n".join(rows) + "\n</svg>\n"
    )
    (ASSETS / name).write_text(content)


def read_dimensions(header, name):
    return tuple(int(re.search(rf"^#define {name}_{axis} (\d+)$", header, re.MULTILINE)[1])
                 for axis in ("WIDTH", "HEIGHT"))


def write_argb(name, images):
    data = b"".join(image.tobytes("raw", "BGRA") for image in images)
    assert len(data) == sum(image.width * image.height * 4 for image in images)
    (ASSETS / name).write_bytes(data)


def main():
    header = (ASSETS.parent / "main/frog_sprites.h").read_text()
    poses = re.findall(r"^ +FROG_(\w+),$", header, re.MULTILINE)
    poses.remove("SPRITE_COUNT")
    if tuple(poses) != POSES or read_dimensions(header, "FROG_SPRITE") != (216, 176):
        raise ValueError("Pose names and dimensions must match frog_sprites.h")
    frames = [draw_frog(pose) for pose in poses]
    raw = b"".join(pack_rgb565(frame) for frame in frames)
    assert len(raw) == len(POSES) * 216 * 176 * 2
    (ASSETS / "frog_frames.rgb565").write_bytes(raw)

    wizard, garden = draw_wizard(), draw_garden()
    helmet, star = draw_astronaut(), draw_star()
    crown, knight = draw_crown(), draw_knight()
    heart, fly = draw_heart(), draw_fly()
    assert wizard.size == garden.size == read_dimensions(header, "FROG_THEME_OVERLAY")
    assert star.size == read_dimensions(header, "FROG_ORBIT_STAR")
    assert helmet.size == crown.size == knight.size == (216, 176)
    assert heart.size == read_dimensions(header, "FROG_PET_HEART")
    assert fly.size == read_dimensions(header, "FROG_FOOD_FLY")
    write_argb("frog_theme_overlays.argb8888", (wizard, garden))
    write_argb("frog_astronaut.argb8888", (helmet, star))
    write_argb("frog_costumes.argb8888", (crown, knight, heart, fly))
    for name, image in (("charm-frog.svg", frames[0]), ("wizard-hat.svg", wizard),
                        ("garden-crown.svg", garden), ("astronaut-helmet.svg", helmet),
                        ("orbit-star.svg", star), ("royal-crown.svg", crown),
                        ("knight-helmet.svg", knight), ("pet-heart.svg", heart),
                        ("food-fly.svg", fly)):
        write_svg(name, image)

    for name, images in (("pose", frames), ("overlay", (wizard, garden, helmet, star, crown, knight, heart, fly))):
        for index, image in enumerate(images):
            alpha = image.getchannel("A")
            assert set(alpha.get_flattened_data()).issubset({0, 255})
            print(name, index, image.size, alpha.getbbox())


if __name__ == "__main__":
    main()
