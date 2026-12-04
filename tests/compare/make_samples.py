#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
生成可公开的测试数据与基线校验值。

设计要点：
  - PDbf.h / pdbf_FZ.h 没有 SetLastUpdate()，文件头会写入「当天日期」，
    因此它们的完整文件校验值每天都会变。为了让校验值可长期复用，
    本脚本同时给出两种校验：
      full   —— 整个文件的 SHA256（只有 FDBF.h 能稳定，因为它固定了日期）
      body   —— 跳过文件头前 4 字节（版本+日期）后的 SHA256（三家都稳定）
  - 记录区（数据本体）逐字节比较，这一部分完全不受日期影响。

用法:
    python make_samples.py <outdir>
"""
import hashlib
import os
import struct
import sys

sys.stdout.reconfigure(encoding="utf-8")


def sha256_of(path, skip_head=0):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        data = f.read()
    h.update(data[skip_head:])
    return h.hexdigest()


def dbf_info(path):
    with open(path, "rb") as f:
        raw = f.read(32)
    ver = raw[0]
    yy, mm, dd = raw[1], raw[2], raw[3]
    n_rec = struct.unpack_from("<I", raw, 4)[0]
    n_head = struct.unpack_from("<H", raw, 8)[0]
    n_rec_len = struct.unpack_from("<H", raw, 10)[0]
    return dict(ver=ver, date="%02d-%02d-%02d" % (yy, mm, dd),
                n_rec=n_rec, n_head=n_head, n_rec_len=n_rec_len,
                size=os.path.getsize(path))


def main():
    if len(sys.argv) < 2:
        print("usage: make_samples.py <outdir>")
        return 2
    d = sys.argv[1]
    if not os.path.isdir(d):
        print("not a directory: %s" % d)
        return 2

    files = sorted(f for f in os.listdir(d) if f.endswith(".dbf"))
    if not files:
        print("no .dbf found in %s" % d)
        return 2

    print("=" * 72)
    print("测试数据基线校验值")
    print("=" * 72)
    print()

    lines = []
    lines.append("# 测试数据基线校验值")
    lines.append("#")
    lines.append("# full = 整个文件的 SHA256")
    lines.append("# body = 跳过文件头前 4 字节（版本号+最后更新日期）后的 SHA256")
    lines.append("#        由于 PDbf.h/pdbf_FZ.h 会写入当天日期，只有 body 可长期复用。")
    lines.append("#")
    lines.append("# 文件  字节数  版本  日期  记录数  头长度  记录长度  full  body")
    lines.append("")

    for fn in files:
        p = os.path.join(d, fn)
        info = dbf_info(p)
        full = sha256_of(p, 0)
        body = sha256_of(p, 4)
        line = "%-22s %8d  ver=0x%02X  date=%s  recs=%-5d hdr=%-4d reclen=%-3d  full=%s  body=%s" % (
            fn, info["size"], info["ver"], info["date"],
            info["n_rec"], info["n_head"], info["n_rec_len"], full, body)
        print("  " + line)
        lines.append(line)

    txt = os.path.join(d, "checksums.txt")
    with open(txt, "w", encoding="utf-8") as f:
        f.write("\n".join(lines) + "\n")
    print()
    print("已写入 %s" % txt)
    return 0


if __name__ == "__main__":
    sys.exit(main())
