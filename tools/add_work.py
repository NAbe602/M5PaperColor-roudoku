#!/usr/bin/env python3
"""Add a work to the M5Paper Color roudoku shelf.

Usage:
  python add_work.py --sd E:/roudoku --id momotaro --title 桃太郎 \
      --audio momotaro.mp3 --cover momotaro.jpg --text momotaro.txt

Converts audio to 22050Hz mono 16bit WAV (needs ffmpeg), cover to
400x600 PNG (needs Pillow), copies the text file, and appends a line
to shelf.txt. The firmware reads shelf.txt at boot, so no rebuild is
needed. id must be 8 chars or less, lowercase letters/digits.
"""
import argparse, re, subprocess, sys
from pathlib import Path

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--sd", required=True, help="roudoku folder on the SD card")
    ap.add_argument("--id", required=True, help="work id, <=8 chars [a-z0-9]")
    ap.add_argument("--title", required=True)
    ap.add_argument("--audio", required=True, help="mp3/wav/m4a etc.")
    ap.add_argument("--cover", help="cover image (any size, will be cropped)")
    ap.add_argument("--text", help="UTF-8 text, paragraphs separated by blank lines")
    a = ap.parse_args()
    if not re.fullmatch(r"[a-z0-9]{1,8}", a.id):
        sys.exit("id must be 1-8 chars of [a-z0-9]")
    sd = Path(a.sd); sd.mkdir(parents=True, exist_ok=True)

    wav = sd / f"{a.id}.wav"
    subprocess.run(["ffmpeg", "-y", "-i", a.audio, "-ar", "22050",
                    "-ac", "1", "-sample_fmt", "s16", str(wav)], check=True)
    print("audio:", wav)

    if a.cover:
        from PIL import Image
        im = Image.open(a.cover).convert("RGB")
        w, h = im.size; target = 400 / 600
        if w / h > target:
            nw = int(h * target); x = (w - nw) // 2; im = im.crop((x, 0, x + nw, h))
        else:
            nh = int(w / target); y = (h - nh) // 2; im = im.crop((0, y, w, y + nh))
        im = im.resize((400, 600))
        im.save(sd / f"{a.id}.png")
        print("cover:", sd / f"{a.id}.png")

    if a.text:
        (sd / f"{a.id}.txt").write_text(
            Path(a.text).read_text(encoding="utf-8"), encoding="utf-8")
        print("text:", sd / f"{a.id}.txt")

    shelf = sd / "shelf.txt"
    lines = shelf.read_text(encoding="utf-8").splitlines() if shelf.exists() else []
    lines = [l for l in lines if not l.startswith(a.id + "\t")]
    lines.append(f"{a.id}\t{a.title}")
    shelf.write_text("\n".join(lines) + "\n", encoding="utf-8")
    print("shelf updated:", shelf)

if __name__ == "__main__":
    main()
