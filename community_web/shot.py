# -*- coding: utf-8 -*-
"""生成可进材料的页面截图：无头 Chrome 渲染 → 裁到内容边界。

依赖 Pillow：
  python shot.py
"""
import os
import subprocess

from PIL import Image

HERE = os.path.dirname(os.path.abspath(__file__))
SHOT = os.path.join(HERE, "_shot")
CHROME = os.environ.get(
    "CHROME",
    r"C:\Program Files\Google\Chrome\Application\chrome.exe")
PAGES = ["index", "events", "records", "devices", "family"]
BG = (245, 246, 248)
MARGIN = 20


def content_bbox(im):
    """去掉四周纯背景色留白。"""
    px = im.convert("RGB")
    w, h = px.size
    x0, y0, x1, y1 = w, h, 0, 0
    for y in range(0, h, 2):
        for x in range(0, w, 2):
            if px.getpixel((x, y)) != BG:
                if x < x0:
                    x0 = x
                if x > x1:
                    x1 = x
                if y < y0:
                    y0 = y
                if y > y1:
                    y1 = y
    if x1 <= x0 or y1 <= y0:
        return (0, 0, w, h)
    return (max(0, x0 - MARGIN), max(0, y0 - MARGIN),
            min(w, x1 + MARGIN), min(h, y1 + MARGIN))


for pg in PAGES:
    url = "file:///" + os.path.join(HERE, pg + ".html").replace("\\", "/")
    out = os.path.join(SHOT, pg + ".png")
    subprocess.run([CHROME, "--headless=new", "--disable-gpu", "--hide-scrollbars",
                    "--force-device-scale-factor=2", "--window-size=1440,2800",
                    "--screenshot=" + out, url],
                   capture_output=True)
    with Image.open(out) as im:
        box = content_bbox(im)
        cropped = im.crop(box)
        cropped.save(out)
        print("%-9s %sx%s  ->  %sx%s" % (pg, im.size[0], im.size[1],
                                         cropped.size[0], cropped.size[1]))
print("截图已生成到 _shot/")
