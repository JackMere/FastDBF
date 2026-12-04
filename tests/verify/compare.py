#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
三份实现 x 两个平台 的 DBF 语义对拍。

用法:
    python compare.py <标签>=<file.dbf> [<标签>=<file.dbf> ...]

输出:
  A. 每个文件的规范合规检查结果
  B. 每个字段、每条记录的跨实现语义差异矩阵
  C. 判定：哪些字段三份完全一致 / 哪些不一致及原因
"""
import sys
import os

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
sys.stdout.reconfigure(encoding="utf-8")

from dbflint import parse


def load(specs):
    out = []
    for spec in specs:
        label, path = spec.split("=", 1)
        d = parse(path)
        out.append((label, d))
    return out


def main():
    data = load(sys.argv[1:])
    if not data:
        print("no input")
        return 2

    # ---------- A. 规范合规 ----------
    print("=" * 78)
    print("A. 规范合规检查")
    print("=" * 78)
    for label, d in data:
        status = "PASS" if not d["problems"] else "FAIL(%d)" % len(d["problems"])
        print("  %-14s %-42s %s" % (label, os.path.basename(d["path"]), status))
    print()

    # 汇总违规类型
    kinds = {}
    for label, d in data:
        for p in d["problems"]:
            key = p.split("（")[0].split("=")[0]
            kinds.setdefault(key, []).append(label)
    if kinds:
        print("  违规类型汇总:")
        for k, labels in kinds.items():
            print("    - %s  <- %s" % (k, ", ".join(sorted(set(labels)))))
        print()

    # ---------- B. 语义差异矩阵 ----------
    print("=" * 78)
    print("B. 字段语义差异矩阵（按记录）")
    print("=" * 78)

    fields = data[0][1]["fields"]
    nrec = min(d["n_records"] for _, d in data)
    labels = [l for l, _ in data]

    diff_count = 0
    same_count = 0

    for r in range(nrec):
        print("  --- 记录 [%d] ---" % r)
        for f in fields:
            name = f["name"]
            vals = []
            for label, d in data:
                vals.append(d["records"][r]["values"].get(name))
            uniq = []
            for v in vals:
                if v not in uniq:
                    uniq.append(v)
            if len(uniq) == 1:
                same_count += 1
                continue
            diff_count += 1
            print("    %-10s 不一致:" % name)
            for label, v in zip(labels, vals):
                print("        %-14s = %r" % (label, v))
        print()

    print("  小计: 一致字段 %d 个，不一致字段 %d 个" % (same_count, diff_count))
    print()

    # ---------- C. 分类判定 ----------
    print("=" * 78)
    print("C. 不一致项归类")
    print("=" * 78)

    # 检查每一组不一致字段的成因
    for r in range(nrec):
        for f in fields:
            name = f["name"]
            vals = [d["records"][r]["values"].get(name) for _, d in data]
            if len(set(str(v) for v in vals)) == 1:
                continue
            labels_v = list(zip(labels, vals))
            # 判断是否只是编码差异（同一中文不同编码）
            stripped = [v for _, v in labels_v if isinstance(v, str) and not v.startswith("HEX:")]
            hexed = [v for _, v in labels_v if isinstance(v, str) and v.startswith("HEX:")]
            cause = ""
            if hexed and stripped:
                cause = "编码差异：部分实现落 UTF-8 字节，部分落 GBK"
            elif f["type"] in ("N", "F"):
                cause = "数值格式化差异"
            elif f["type"] == "C":
                cause = "字符串处理差异（截断/编码）"
            else:
                cause = "其他"
            print("    [%d] %-10s type=%s  -> %s" % (r, name, f["type"], cause))
    print()
    return 0


if __name__ == "__main__":
    sys.exit(main())
