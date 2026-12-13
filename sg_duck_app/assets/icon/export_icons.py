"""Export SG-DUCK icons from the 1024x1024 full-bleed master sg_duck_icon.png (needs Pillow).

Usage: python sg_duck_app/assets/icon/export_icons.py
Outputs: Android mipmaps (legacy + adaptive foreground) and web_src/logo.png for the web console.
"""
import pathlib
from PIL import Image, ImageDraw

HERE = pathlib.Path(__file__).resolve().parent
APP = HERE.parents[1]
RES = APP / "android/app/src/main/res"
WEB_LOGO = APP.parent / "ESP32_HID_Console_LittleFS/web_src/logo.png"

master = Image.open(HERE / "sg_duck_icon.png").convert("RGB")


def rounded(img: Image.Image, size: int) -> Image.Image:
    img = img.resize((size, size), Image.LANCZOS).convert("RGBA")
    mask = Image.new("L", (size * 4, size * 4), 0)
    ImageDraw.Draw(mask).rounded_rectangle((0, 0, size * 4 - 1, size * 4 - 1), radius=size * 4 * 0.22, fill=255)
    img.putalpha(mask.resize((size, size), Image.LANCZOS))
    return img


def adaptive_fg(size: int) -> Image.Image:
    """Art scaled into the 72/108 visible area; edges extended with the art's own vertical gradient."""
    inner = round(size * 72 / 108)
    off = (size - inner) // 2
    col = master.crop((0, 0, 1, master.height)).resize((1, inner), Image.LANCZOS)
    bg = Image.new("RGB", (1, size), col.getpixel((0, 0)))
    bg.paste(Image.new("RGB", (1, size - off - inner), col.getpixel((0, inner - 1))), (0, off + inner))
    bg.paste(col, (0, off))
    bg = bg.resize((size, size), Image.NEAREST)
    bg.paste(master.resize((inner, inner), Image.LANCZOS), (off, off))
    return bg


for d, legacy in {"mdpi": 48, "hdpi": 72, "xhdpi": 96, "xxhdpi": 144, "xxxhdpi": 192}.items():
    rounded(master, legacy).save(RES / f"mipmap-{d}/ic_launcher.png")
    adaptive_fg(legacy * 108 // 48).save(RES / f"mipmap-{d}/ic_launcher_foreground.png")

rounded(master, 64).save(WEB_LOGO, optimize=True)
print("done")
