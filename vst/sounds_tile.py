#!/usr/bin/env python3
"""Finish Tributary's faceplates, browser artwork and UI version."""

import sys
from pathlib import Path
from xml.etree import ElementTree as ET

from PIL import Image, ImageDraw, ImageFont

sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
from gen_ui_assets import generate_bg_capture, generate_bg_tributary


def make_sounds_tile():
    image = Image.new("RGB", (270, 110), "#141519")
    draw = ImageDraw.Draw(image)
    draw.rectangle((0, 0, 269, 4), fill="#5a3e7a")
    draw.text((17, 47), "Tributary", font=ImageFont.load_default(size=32), fill="#e8ecea", anchor="lm")
    draw.text((19, 75), "USB AUDIO", font=ImageFont.load_default(size=11), fill="#94eaba", anchor="lm")

    draw.rounded_rectangle((172, 18, 254, 92), radius=7, fill="#080b0b", outline="#363842", width=2)
    for y, color in ((37, "#c4a6ee"), (55, "#885cc0"), (73, "#70c296")):
        draw.line(((186, y), (203, y), (219, 55)), fill=color, width=2, joint="curve")
        draw.rounded_rectangle((180, y - 3, 187, y + 3), radius=1, fill=color)
    draw.line((219, 55, 243, 55), fill="#94eaba", width=2)
    draw.ellipse((215, 51, 223, 59), fill="#94eaba")
    draw.rounded_rectangle((241, 51, 248, 59), radius=2, outline="#94eaba", width=2)
    return image


def make_trackedit_icon():
    image = Image.new("RGBA", (128, 128))
    draw = ImageDraw.Draw(image)
    draw.ellipse((1, 1, 126, 126), fill="#5a3e7a", outline="#a486cc", width=4)
    for y, color in ((38, "#c4a6ee"), (64, "#885cc0"), (90, "#70c296")):
        draw.line(((17, y), (37, y), (57, 64)), fill=color, width=5, joint="curve")
    draw.polygon(((46, 56), (76, 56), (76, 44), (104, 64), (76, 84),
                  (76, 72), (46, 72)), fill="white")
    return image.resize((64, 64), Image.Resampling.LANCZOS)


if __name__ == "__main__":
    folder = Path(sys.argv[1])
    skin = folder / "Plugin Skins"
    generate_bg_tributary().save(skin / "sh_bg_0.png", optimize=True)
    generate_bg_capture().save(skin / "sh_bg_1.png", optimize=True)
    browser_images = skin / "browser_images"
    browser_images.mkdir(parents=True, exist_ok=True)
    make_sounds_tile().save(browser_images / "soundsmode.png", optimize=True)
    make_trackedit_icon().save(browser_images / "trackedit.png", optimize=True)

    version_path = folder / "version.xml"
    version = ET.parse(version_path)
    if version.getroot().find("uiversion") is None:
        ET.SubElement(version.getroot(), "uiversion").text = "0.1.0.0"
        ET.indent(version, space="\t")
        version.write(version_path, encoding="utf-8", xml_declaration=True)
