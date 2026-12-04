#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
从 results_*/raw.csv 生成 README 用的 ASCII 柱状图。

为什么要脚本生成：
  README 里的图表如果手工画，数据一更新就会与数据脱节。
  本脚本直接读原始 CSV，保证图表与数据永远一致。

用法:
    python gen_charts.py                # 读 results_win/ 与 results_linux/
    python gen_charts.py <win_dir> <linux_dir>

输出: 可直接贴进 Markdown 的片段（打印到 stdout）
"""
import os
import sys
import unicodedata

sys.stdout.reconfigure(encoding="utf-8")

IMPLS = [
    ("FDBFConcurrent", "FDBFConcurrent"),
    ("FDBF",           "**FDBF**"),
    ("PDbf",           "PDbf"),
    ("pdbf_FZ",        "pdbf_FZ"),
    ("DBFEngine",      "DBFEngine"),
    ("dbflib",         "dbflib"),
]

SCENES = [
    ("write_batch",  "批量写入"),
    ("write_perrow", "逐行写入"),
    ("read_all",     "全量读取"),
]

BAR_WIDTH = 34


def disp_width(s):
    """终端显示宽度：东亚宽字符算 2，其余算 1"""
    w = 0
    for ch in s:
        if unicodedata.east_asian_width(ch) in ("W", "F"):
            w += 2
        else:
            w += 1
    return w


def pad_to(s, width):
    """按显示宽度右侧补空格"""
    return s + " " * max(0, width - disp_width(s))


def load(path):
    """读取 raw.csv，返回 {(impl, scene): rate}；FAILED 记 None"""
    out = {}
    if not os.path.exists(path):
        return out
    with open(path, encoding="utf-8") as f:
        for line in f:
            line = line.strip()
            if not line.startswith("RESULT,"):
                continue
            parts = line.split(",")
            if len(parts) != 7:
                continue
            _, impl, scene, _rows, _ms, _us, rate = parts
            out[(impl, scene)] = None if rate == "0" else int(rate)
    return out


def bar(value, vmax, width=BAR_WIDTH):
    if not vmax or not value:
        return ""
    n = int(round(value / vmax * width))
    if n < 1:
        n = 1
    return "█" * n


def render_scene(title, scene, data, unit_note):
    rows = [(label.replace("**", ""), data.get((key, scene))) for key, label in IMPLS]
    known = [(lb, v) for lb, v in rows if v is not None]
    if not known:
        return ""

    vmax = max(v for _, v in known)
    wlab = max(disp_width(lb) for lb, _ in rows)

    out = []
    out.append("#### " + title + unit_note)
    out.append("")
    out.append("```")
    for lb, v in rows:
        if v is None:
            out.append(pad_to(lb, wlab) + "  " + pad_to("(无此接口)", BAR_WIDTH) + "        —")
        else:
            out.append(pad_to(lb, wlab) + "  " + pad_to(bar(v, vmax), BAR_WIDTH)
                       + "  %7.1f 万行/秒" % (v / 10000.0))
    out.append("```")
    out.append("")
    return "\n".join(out)


def render_relative_table(title, data):
    out = []
    out.append("**" + title + "**")
    out.append("")
    out.append("| 实现 | 批量写 | 逐行写 | 全量读 |")
    out.append("|---|---:|---:|---:|")
    for key, label in IMPLS:
        cells = [label]
        for scene, _ in SCENES:
            b = data.get(("FDBF", scene))
            v = data.get((key, scene))
            cells.append("%.2f×" % (v / b) if (b and v) else "—")
        out.append("| " + " | ".join(cells) + " |")
    out.append("")
    return "\n".join(out)


def main():
    d_win = sys.argv[1] if len(sys.argv) > 1 else "results_win"
    d_lin = sys.argv[2] if len(sys.argv) > 2 else "results_linux"

    w = load(os.path.join(d_win, "raw.csv"))
    l = load(os.path.join(d_lin, "raw.csv"))

    if not w and not l:
        print("未找到 raw.csv，请先运行 run_all.sh")
        return 1

    print("<!-- 本节由 tests/compare/gen_charts.py 从 raw.csv 自动生成，勿手工修改 -->")
    print()

    for scene, title in SCENES:
        if l:
            print(render_scene(title, scene, l, "（Linux，越大越好）"))
        if w:
            print(render_scene(title, scene, w, "（Windows，越大越好）"))

    print("#### 相对倍数（以 FDBF 为 1.0）")
    print()
    if w:
        print(render_relative_table("Windows", w))
    if l:
        print(render_relative_table("Linux", l))
    return 0


if __name__ == "__main__":
    sys.exit(main())
