"""Cerulean's icon: a wave curling into a C. Writes the adaptive-icon XML into an Android res folder and a PNG preview.

Usage: make_icon.py <res dir> <preview.png>
"""
import re
import sys
from pathlib import Path

from PIL import Image, ImageDraw

TOP, BOTTOM = '#17B3E3', '#0B3F78'
# (path, colour) over a 108 x 108 canvas; the shapes stay inside the 66 dp safe circle.
SCALE = 0.84  # about the centre: the whole mark inside the safe circle
SHAPES = [
    ('M77,40 C73,29 62,24 51,26 C36,28 26,40 26,55 C26,70 38,82 54,82 C65,82 74,76 79,67 '
     'C74,69 68,69 64,66 C61,69 57,71 53,71 C44,71 38,64 38,55 C38,45 45,38 54,38 C60,38 65,41 65,46 '
     'C65,50 61,52 58,50 C59,55 65,58 71,55 C76,52 79,46 77,40 Z', '#FFFFFF'),
    ('M38,59 C43,55 47,55 51,59 C55,63 59,63 64,59 C61,66 56,70 51,68 C45,70 39,66 38,59 Z', '#9FE6F7'),
    ('M80,31 C82.2,31 84,32.8 84,35 C84,37.2 82.2,39 80,39 C77.8,39 76,37.2 76,35 C76,32.8 77.8,31 80,31 Z', '#9FE6F7'),
]


def vector(paths):
    body = ''.join(f'    <path android:fillColor="{c}" android:pathData="{d}" />\n' for d, c in paths)
    return ('<vector xmlns:android="http://schemas.android.com/apk/res/android"\n'
            '    android:width="108dp" android:height="108dp" android:viewportWidth="108" android:viewportHeight="108">\n'
            f'    <group android:pivotX="54" android:pivotY="54" android:scaleX="{SCALE}" android:scaleY="{SCALE}">\n'
            f'{body}    </group>\n</vector>\n')


def write_res(res):
    drawable, mipmap = res / 'drawable', res / 'mipmap-anydpi-v26'
    drawable.mkdir(parents=True, exist_ok=True)
    mipmap.mkdir(parents=True, exist_ok=True)
    (drawable / 'ic_launcher_background.xml').write_text(
        '<shape xmlns:android="http://schemas.android.com/apk/res/android">\n'
        f'    <gradient android:angle="270" android:startColor="{TOP}" android:endColor="{BOTTOM}" />\n'
        '</shape>\n', encoding='utf-8', newline='\n')
    (drawable / 'ic_launcher_foreground.xml').write_text(vector(SHAPES), encoding='utf-8', newline='\n')
    (drawable / 'ic_launcher_monochrome.xml').write_text(
        vector([(d, '#FFFFFF') for d, _ in (SHAPES[0], SHAPES[2])]), encoding='utf-8', newline='\n')
    (mipmap / 'ic_launcher.xml').write_text(
        '<adaptive-icon xmlns:android="http://schemas.android.com/apk/res/android">\n'
        '    <background android:drawable="@drawable/ic_launcher_background" />\n'
        '    <foreground android:drawable="@drawable/ic_launcher_foreground" />\n'
        '    <monochrome android:drawable="@drawable/ic_launcher_monochrome" />\n'
        '</adaptive-icon>\n', encoding='utf-8', newline='\n')


def polygon(path, scale):
    tokens = re.findall(r'[MCZ]|-?\d+(?:\.\d+)?', path)
    points, i, cur = [], 0, None
    while i < len(tokens):
        cmd = tokens[i]
        i += 1
        if cmd == 'M':
            cur = (float(tokens[i]), float(tokens[i + 1]))
            points.append(cur)
            i += 2
        elif cmd == 'C':
            p = [cur] + [(float(tokens[i + 2 * k]), float(tokens[i + 2 * k + 1])) for k in range(3)]
            for step in range(1, 25):
                t = step / 24
                w = ((1 - t) ** 3, 3 * (1 - t) ** 2 * t, 3 * (1 - t) * t ** 2, t ** 3)
                points.append(tuple(sum(w[k] * p[k][a] for k in range(4)) for a in (0, 1)))
            cur = p[3]
            i += 6
    return [((54 + (x - 54) * SCALE) * scale, (54 + (y - 54) * SCALE) * scale) for x, y in points]


def preview(out, size=1080):
    scale = size / 108
    rgb = [tuple(int(c[i:i + 2], 16) for i in (1, 3, 5)) for c in (TOP, BOTTOM)]
    image = Image.new('RGB', (size, size))
    draw = ImageDraw.Draw(image)
    for y in range(size):
        t = y / (size - 1)
        draw.line([(0, y), (size, y)], fill=tuple(round(a + (b - a) * t) for a, b in zip(*rgb)))
    for path, colour in SHAPES:
        draw.polygon(polygon(path, scale), fill=colour)
    # the launcher shows the middle 72 of 108, masked to its own shape (a circle here)
    crop = image.crop((18 * scale, 18 * scale, 90 * scale, 90 * scale)).resize((512, 512), Image.Resampling.LANCZOS)
    mask = Image.new('L', (2048, 2048), 0)
    ImageDraw.Draw(mask).ellipse([0, 0, 2047, 2047], fill=255)
    crop.putalpha(mask.resize((512, 512), Image.Resampling.LANCZOS))
    crop.save(out)


write_res(Path(sys.argv[1]))
preview(sys.argv[2])
