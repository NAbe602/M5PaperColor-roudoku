#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""青空文庫テキストのルビ形式を {漢字|よみ} 形式に変換する。

青空文庫形式:
    倚《よ》りかかる
    ｜夏目漱石《なつめそうせき》
    漢字《よみ》  (ルビ対象は直前の漢字連続)

変換後 (AivisSpeech / VOICEVOX 形式):
    {倚|よ}りかかる
    {夏目漱石|なつめそうせき}

使い方:
    python aozora_ruby.py input.txt              # 標準出力へ
    python aozora_ruby.py input.txt -o out.txt   # ファイルへ
    python aozora_ruby.py input.txt --strip      # ルビを外して本文のみ
    python aozora_ruby.py input.txt --kana       # ルビ対象を読みに置換
    python aozora_ruby.py input.txt --wrap 80    # 1行を全角80文字程度で改行

青空文庫の注記 ［＃...］ は半角 [＃...] に変換して残す。
AivisSpeech / VOICEVOX では [ ] 内は注釈として音声化されない。
外字 ※［＃...］ も [※...] と注釈化し、音声化に影響させない。
入力は UTF-8 / Shift_JIS どちらでも可。出力は UTF-8。
"""
import argparse
import re
import sys
import unicodedata
from pathlib import Path

# ルビ対象として取り込む文字: 漢字・々・〆・ヶ・ヵ
KANJI = r"一-龥々〆ヶヵ"
# ｜対象《よみ》 形式
RUBY_MARKED = re.compile(r"｜([^《｜]+)《([^》]+)》")
# 漢字連続《よみ》 形式
RUBY_KANJI = re.compile(r"([" + KANJI + r"]+)《([^》]+)》")
# 青空文庫注記
NOTE = re.compile(r"［(＃[^］]*)］")
# 外字
GAIJI = re.compile(r"※［(＃[^］]*)］")


def convert(text, mode="brace"):
    # 外字と注記は半角 [ ] の注釈に変換 (音声化されない)
    text = GAIJI.sub(r"[※\1]", text)
    text = NOTE.sub(r"[\1]", text)
    if mode == "brace":
        text = RUBY_MARKED.sub(r"{\1|\2}", text)
        text = RUBY_KANJI.sub(r"{\1|\2}", text)
    elif mode == "strip":
        text = RUBY_MARKED.sub(r"\1", text)
        text = RUBY_KANJI.sub(r"\1", text)
    elif mode == "kana":
        text = RUBY_MARKED.sub(r"\2", text)
        text = RUBY_KANJI.sub(r"\2", text)
    # 残った単独の ｜ は除去
    text = text.replace("｜", "")
    return text


# ---- 行の折り返し -------------------------------------------------------
# {漢字|よみ} と [注釈] は途中で割らない
PROTECTED = re.compile(r"\{[^}]*\}|\[[^\]]*\]")
BREAK_CHARS = "。、！？」』）"


def char_width(ch):
    # 半角記号 ({ } | [ ] 等) も1文字として数える。
    # 音声化側の上限は見かけの文字数で効くため、厳しめに数える。
    return 1.0


def text_width(s):
    return sum(char_width(c) for c in s)


def split_units(line):
    """保護区間を1単位として、文字列を単位の列に割る。"""
    units = []
    pos = 0
    for m in PROTECTED.finditer(line):
        for ch in line[pos:m.start()]:
            units.append(ch)
        units.append(m.group())
        pos = m.end()
    for ch in line[pos:]:
        units.append(ch)
    return units


def wrap_line(line, limit):
    if text_width(line) <= limit:
        return [line]
    units = split_units(line)
    lines = []
    cur = []
    cur_w = 0.0
    last_break = -1  # cur 内で改行してよい最後の位置 (その直後)
    for unit in units:
        w = text_width(unit)
        if cur and cur_w + w > limit:
            if last_break > 0:
                lines.append("".join(cur[:last_break]))
                cur = cur[last_break:]
                cur_w = text_width("".join(cur))
            else:
                lines.append("".join(cur))
                cur = []
                cur_w = 0.0
            last_break = -1
            # 残りの中の改行候補を数え直す
            for i, u in enumerate(cur):
                if u[-1] in BREAK_CHARS:
                    last_break = i + 1
        cur.append(unit)
        cur_w += w
        if unit[-1] in BREAK_CHARS:
            last_break = len(cur)
    if cur:
        lines.append("".join(cur))
    return lines


def wrap_text(text, limit):
    out = []
    for line in text.split("\n"):
        out.extend(wrap_line(line, limit))
    return "\n".join(out)


def read_text(path):
    data = Path(path).read_bytes()
    for enc in ("utf-8-sig", "cp932"):
        try:
            return data.decode(enc)
        except UnicodeDecodeError:
            continue
    return data.decode("utf-8", errors="replace")


def main():
    ap = argparse.ArgumentParser(description="青空文庫ルビ形式の変換")
    ap.add_argument("input", help="入力テキストファイル")
    ap.add_argument("-o", "--output", help="出力ファイル (省略時は標準出力)")
    group = ap.add_mutually_exclusive_group()
    group.add_argument("--strip", action="store_true", help="ルビを外して本文のみ")
    group.add_argument("--kana", action="store_true", help="ルビ対象を読みに置換")
    ap.add_argument("--wrap", type=int, metavar="N",
                    help="1行を全角N文字程度で改行 (句読点優先、なければ強制改行)")
    args = ap.parse_args()

    mode = "strip" if args.strip else "kana" if args.kana else "brace"
    result = convert(read_text(args.input), mode)
    if args.wrap:
        result = wrap_text(result, args.wrap)

    if args.output:
        Path(args.output).write_text(result, encoding="utf-8")
    else:
        sys.stdout.write(result)


if __name__ == "__main__":
    main()
