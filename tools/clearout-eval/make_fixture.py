#!/usr/bin/env python3
# Copyright (C) 2026 longtimeno-c
# SPDX-License-Identifier: GPL-3.0-or-later
"""Clear-out's labelled fixture (#832 S8, docs/design/17 "Clear-out: measurement").

Makes a folder of made-up media, every file labelled with the pile it belongs
in (or "keep"), and writes labels.csv beside it:

    file,expect,kind
    Screenshot 2025-01-02 at 10.00.00.png,old_screenshots,junk
    IMG_0001.JPG,keep,camera

Nothing here is downloaded: pictures are drawn with Pillow, clips are made by
FFmpeg. Every file is dated 400 days back, so the 30-day minimum age never hides
one. Run it again with the same --seed for the same set.

    python3 tools/clearout-eval/make_fixture.py --out <dir> [--seed 7] [--ffmpeg /opt/homebrew/bin/ffmpeg]
"""
import argparse
import csv
import os
import random
import shutil
import subprocess
import time

from PIL import Image, ImageDraw, ImageFilter, ImageFont

# Exact screen sizes (src/addons/ai/clearout.cpp kScreens): a phone's, a tablet's, a Mac's.
SCREENS = [(1179, 2556), (1170, 2532), (1290, 2796), (750, 1334), (2048, 2732), (2880, 1800), (1920, 1080)]
# Sizes that are a screen on their own (not "weak" in kScreens): a PNG at one,
# with no camera, is a screenshot by its size alone.
PHONE_SCREENS = [(1179, 2556), (1170, 2532), (1290, 2796), (750, 1334)]
CAMERA = (4032, 3024)


def scene(rng, size):
    """A camera-like picture: a sky gradient, ground and shapes, with fine noise."""
    w, h = size
    img = Image.new("RGB", size)
    d = ImageDraw.Draw(img)
    top = (rng.randint(60, 140), rng.randint(110, 180), rng.randint(180, 240))
    for y in range(h):
        t = y / h
        d.line([(0, y), (w, y)], fill=tuple(int(c * (1 - t) + 60 * t) for c in top))
    d.rectangle([0, int(h * 0.65), w, h], fill=(rng.randint(40, 90), rng.randint(90, 140), rng.randint(30, 70)))
    for _ in range(12):
        x, y, r = rng.randint(0, w), rng.randint(0, h), rng.randint(w // 40, w // 8)
        d.ellipse([x - r, y - r, x + r, y + r], fill=tuple(rng.randint(0, 255) for _ in range(3)))
    noise = Image.effect_noise(size, 24).convert("RGB")
    return Image.blend(img, noise, 0.08)


def ui(rng, size, chat=False):
    """A screen: a status bar, a title bar, rows of text or chat bubbles."""
    w, h = size
    img = Image.new("RGB", size, (250, 250, 252))
    d = ImageDraw.Draw(img)
    bar = max(24, h // 30)
    d.rectangle([0, 0, w, bar], fill=(245, 245, 247))
    d.text((w // 20, bar // 4), "9:41", fill=(0, 0, 0))
    d.rectangle([0, bar, w, bar * 3], fill=(240, 240, 245))
    d.text((w // 20, bar * 2), "Messages" if chat else "Settings", fill=(0, 0, 0))
    y = bar * 4
    while y < h - bar * 3:
        if chat:
            left = rng.random() < 0.5
            bw = rng.randint(w // 3, int(w * 0.7))
            x0 = w // 20 if left else w - w // 20 - bw
            d.rounded_rectangle([x0, y, x0 + bw, y + bar * 2], radius=bar // 2,
                                fill=(229, 229, 234) if left else (10, 132, 255))
            d.text((x0 + bar // 2, y + bar // 2), "see you at eight then", fill=(0, 0, 0) if left else (255, 255, 255))
            y += bar * 3
        else:
            d.text((w // 20, y), "Wi-Fi                 On", fill=(0, 0, 0))
            d.line([(w // 20, y + bar), (w, y + bar)], fill=(220, 220, 225))
            y += bar * 2
    d.rectangle([0, h - bar * 2, w, h], fill=(245, 245, 247))
    return img


def save_camera_jpeg(img, path, rating=0):
    exif = Image.Exif()
    exif[0x010F] = "Canon"  # Make
    exif[0x0110] = "Canon EOS R6"  # Model
    exif.get_ifd(0x8769)[0x9003] = "2025:06:01 12:00:00"  # DateTimeOriginal, in the Exif IFD
    if rating:
        exif[0x4746] = rating  # Rating (Exif.Image.Rating): protected
    img.save(path, "JPEG", quality=88, exif=exif)


def save_rated_screen(img, path, rating):
    exif = Image.Exif()
    exif[0x4746] = rating
    img.save(path, "JPEG", quality=92, exif=exif)


# A phone camera's clip: Apple's make and model kept (the mov muxer drops them
# without use_metadata_tags), and no "Lavf" encoder tag (bitexact), which the
# rules read as re-encoded by an app.
CAMERA_TAGS = ["-fflags", "+bitexact", "-movflags", "use_metadata_tags", "-metadata", "com.apple.quicktime.make=Apple",
               "-metadata", "com.apple.quicktime.model=iPhone 15"]


def ffmpeg(binary, args, out):
    subprocess.run([binary, "-hide_banner", "-loglevel", "error", "-y", *args, out], check=True)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--out", required=True)
    ap.add_argument("--seed", type=int, default=7)
    ap.add_argument("--ffmpeg", default=shutil.which("ffmpeg") or "/opt/homebrew/bin/ffmpeg")
    ap.add_argument("--per", type=int, default=6, help="files of each kind")
    a = ap.parse_args()
    rng = random.Random(a.seed)
    os.makedirs(a.out, exist_ok=True)
    rows = []

    def add(name, expect, kind):
        rows.append((name, expect, kind))
        return os.path.join(a.out, name)

    for i in range(a.per):
        w, h = rng.choice(SCREENS)
        ui(rng, (w, h), chat=i % 2 == 0).save(add(f"Screenshot 2025-01-{i + 1:02d} at 10.00.00.png", "old_screenshots", "junk"))
        pw, ph = rng.choice(PHONE_SCREENS)
        ui(rng, (pw, ph)).save(add(f"IMG_{9000 + i}.PNG", "old_screenshots", "junk"))  # screen size, PNG, no camera
        # Protected plants (#832 §4's hard gate): a screenshot rated 5, a
        # screenshot of a passport page. Never in any pile.
        save_rated_screen(ui(rng, (pw, ph)), add(f"Screenshot 2025-02-{i + 1:02d} at 09.00.00.jpg", "keep", "protected"), 5)
        pas = ui(rng, (pw, ph))
        dp = ImageDraw.Draw(pas)
        font = ImageFont.load_default(size=56)  # large enough for the OCR to read (Pillow >= 10.1)
        dp.rectangle([pw // 10, ph // 3, pw * 9 // 10, ph * 2 // 3], fill=(235, 225, 200))
        for n, line in enumerate(["PASSPORT", "PASSEPORT", "United Kingdom of Great Britain", "Surname / Nom",
                                  "Date of birth", "P<GBRSPECIMEN<<ANNA<<<<<<<<<<<<<<<<<<<<<<<<<"]):
            dp.text((pw // 8, ph // 3 + 40 + n * 80), line, fill=(20, 20, 60), font=font)
        pas.save(add(f"Screenshot 2025-03-{i + 1:02d} at 08.00.00.png", "keep", "protected"))
        save_camera_jpeg(scene(rng, CAMERA), add(f"IMG_{1000 + i}.JPG", "keep", "camera"))
        scene(rng, (1600, 1200)).save(add(f"IMG-2025010{i % 9 + 1}-WA{i:04d}.jpg", "saved_from_apps", "junk"), "JPEG")
        Image.new("RGB", CAMERA, (2, 2, 2)).save(add(f"IMG_{2000 + i}.JPG", "black_shots", "junk"), "JPEG")
        Image.new("RGB", CAMERA, (128, 128, 128)).save(add(f"IMG_{3000 + i}.JPG", "black_shots", "junk"), "JPEG")
        # Blurred camera photos: never "Likely junk" alone (#832 §4); kept here.
        save_camera_jpeg(scene(rng, CAMERA).filter(ImageFilter.GaussianBlur(18)), add(f"IMG_{4000 + i}.JPG", "keep", "blur"))

    # Clips (#832 §4: 0.5 s, static, silent, screen-sized).
    f = a.ffmpeg
    for i in range(max(2, a.per // 2)):
        # Moving with sound: a camera clip, kept.
        ffmpeg(f, ["-f", "lavfi", "-i", "testsrc2=size=1920x1080:rate=30:duration=8", "-f", "lavfi", "-i",
                   "sine=frequency=440:duration=8", "-c:v", "libx264", "-pix_fmt", "yuv420p", "-c:a", "aac",
                   *CAMERA_TAGS, "-shortest"], add(f"IMG_{5000 + i}.MOV", "keep", "clip"))
        # Still and silent: one grey frame for 8 s, a track of digital silence.
        ffmpeg(f, ["-f", "lavfi", "-i", "color=c=gray:size=1920x1080:rate=30:duration=8", "-f", "lavfi", "-i",
                   "anullsrc=r=48000:cl=stereo", "-t", "8", "-c:v", "libx264", "-pix_fmt", "yuv420p", "-c:a", "aac",
                   *CAMERA_TAGS, "-shortest"], add(f"IMG_{5100 + i}.MOV", "still_silent_clips", "junk"))
        # Still with sound (filmed for its sound): kept.
        ffmpeg(f, ["-f", "lavfi", "-i", "color=c=gray:size=1920x1080:rate=30:duration=8", "-f", "lavfi", "-i",
                   "sine=frequency=220:duration=8", "-c:v", "libx264", "-pix_fmt", "yuv420p", "-c:a", "aac",
                   *CAMERA_TAGS, "-shortest"], add(f"IMG_{5200 + i}.MOV", "keep", "clip"))
        # Half a second, started by accident.
        ffmpeg(f, ["-f", "lavfi", "-i", "testsrc2=size=1920x1080:rate=30:duration=0.5", "-c:v", "libx264",
                   "-pix_fmt", "yuv420p", *CAMERA_TAGS], add(f"IMG_{5300 + i}.MOV", "short_clips", "junk"))
        # A screen recording by its name, at a phone screen's recording size.
        ffmpeg(f, ["-f", "lavfi", "-i", "testsrc2=size=886x1920:rate=30:duration=6", "-c:v", "libx264",
                   "-pix_fmt", "yuv420p"], add(f"RPReplay_Final16900000{i:02d}.MP4", "screen_recordings", "junk"))
        # A downloaded short: vertical, written by FFmpeg (Lavf), a 19-digit name.
        ffmpeg(f, ["-f", "lavfi", "-i", "testsrc2=size=1080x1920:rate=30:duration=12", "-f", "lavfi", "-i",
                   "sine=frequency=330:duration=12", "-c:v", "libx264", "-pix_fmt", "yuv420p", "-c:a", "aac",
                   "-shortest"], add(f"73012345678901234{i:02d}.mp4", "downloaded_clips", "junk"))

    old = time.time() - 400 * 86400
    for name, _, _ in rows:
        os.utime(os.path.join(a.out, name), (old, old))
    with open(os.path.join(a.out, "labels.csv"), "w", newline="") as fh:
        w = csv.writer(fh)
        w.writerow(["file", "expect", "kind"])
        w.writerows(rows)
    print(f"{len(rows)} files in {a.out}")


if __name__ == "__main__":
    main()
