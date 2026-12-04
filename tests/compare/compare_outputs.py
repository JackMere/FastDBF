#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
对比各实现生成的 DBF：区分「格式差异」与「真实差异」

背景：
  PDbf.h 的 WriteDouble 用 "%f"，产出 "1234.560000"（左对齐、6位小数）
  FDBF.h 用 "%*.*f"，产出 "         1234.56"（右对齐到字段宽度、按字段精度）
  两者数值相同，只是填充与精度不同——这是格式差异，不是数据错。

  字段描述符的 18-19 字节：
    PDbf.h 写 nPosition（违反 xBase 规范，18-19 应为保留位 0）
    FDBF.h / pdbf_FZ.h 写 0

用法:
    python compare_outputs.py <dir> [实现1 实现2 ...]
"""
import os
import struct
import sys

sys.stdout.reconfigure(encoding="utf-8")


def read_dbf(path):
    """最小 DBF 解析：返回 (header, fields, records)"""
    with open(path, "rb") as f:
        raw = f.read()

    ver = raw[0]
    n_rec = struct.unpack_from("<I", raw, 4)[0]
    n_head = struct.unpack_from("<H", raw, 8)[0]
    n_rec_len = struct.unpack_from("<H", raw, 10)[0]

    fields = []
    pos = 32
    while pos + 32 <= len(raw) and raw[pos] != 0x0D:
        name = raw[pos:pos + 11].split(b"\x00")[0].decode("latin1")
        ftype = chr(raw[pos + 11])
        addr = struct.unpack_from("<I", raw, pos + 12)[0]
        length = raw[pos + 16]
        dec = raw[pos + 17]
        res18 = struct.unpack_from("<H", raw, pos + 18)[0]
        fields.append(dict(name=name, type=ftype, addr=addr,
                           length=length, dec=dec, res18=res18))
        pos += 32

    recs = []
    for r in range(n_rec):
        off = n_head + r * n_rec_len
        row = raw[off:off + n_rec_len]
        vals = []
        p = 1
        for f in fields:
            vals.append(row[p:p + f["length"]])
            p += f["length"]
        recs.append(vals)

    return dict(ver=ver, n_rec=n_rec, n_head=n_head, n_rec_len=n_rec_len,
                fields=fields, records=recs, size=len(raw))


def norm_value(ftype, chunk):
    """把字段原始字节归一化成可比较的值"""
    if ftype in ("N", "F"):
        s = chunk.strip()
        if not s:
            return ("num", None)
        try:
            # 用 Decimal 避免浮点误差；"10000." 这类非法文本会被捕获
            from decimal import Decimal, InvalidOperation
            try:
                return ("num", Decimal(s.decode("ascii")))
            except (InvalidOperation, UnicodeDecodeError):
                return ("num_bad", s.hex())
        except Exception:
            return ("num_bad", chunk.hex())
    if ftype == "C":
        return ("str", chunk.rstrip(b" \x00"))
    if ftype == "D":
        return ("date", chunk.strip())
    if ftype == "L":
        return ("bool", chunk.strip())
    return ("raw", chunk)


def compare(dirpath, names):
    data = {}
    for n in names:
        p = os.path.join(dirpath, n + ".dbf")
        if not os.path.exists(p):
            print("  跳过 %s（文件不存在）" % n)
            continue
        data[n] = read_dbf(p)

    if len(data) < 2:
        print("  可用实现不足两个")
        return 1

    labels = list(data.keys())
    base = labels[0]
    B = data[base]
    nf = len(B["fields"])
    nrec = B["n_rec"]

    print("=" * 74)
    print("一、文件结构")
    print("=" * 74)
    for n in labels:
        d = data[n]
        print("  %-10s size=%-8d ver=0x%02X recs=%-5d hdr=%-5d reclen=%d"
              % (n, d["size"], d["ver"], d["n_rec"], d["n_head"], d["n_rec_len"]))

    print()
    print("=" * 74)
    print("二、字段描述符（偏移 12-15 与 18-19）")
    print("=" * 74)
    print("  %-12s %-12s %-12s %-12s" % ("字段", "FDBF.addr", "PDbf.addr", "pdbf_FZ.addr"))
    for i in range(min(4, nf)):
        f = B["fields"][i]
        row = ["  %-12s" % f["name"]]
        for n in ("FDBF", "PDbf", "pdbf_FZ"):
            if n in data:
                fld = data[n]["fields"][i]
                row.append("%-12s" % ("0x%08X" % fld["addr"]))
        print("".join(row))
    print("  ...（共 %d 个字段）" % nf)
    print()
    note = []
    for n in labels:
        flds = data[n]["fields"]
        n_addr = sum(1 for f in flds if f["addr"] != 0)
        n_res18 = sum(1 for f in flds if f["res18"] != 0)
        note.append((n, n_addr, n_res18))
    print("  统计：字段描述符中非零的地址字段 / 非零的 18-19 字节")
    for n, a, r in note:
        print("    %-10s addr!=0: %-3d   res18!=0: %-3d" % (n, a, r))
    print()
    print("  说明：xBase 规范规定 18-19 为 multi-user 保留位，应填 0。")
    print("        PDbf.h 把记录偏移写在这里，属规范外用法（读取器一般忽略）。")

    print()
    print("=" * 74)
    print("三、记录内容（按数值归一化后比较）")
    print("=" * 74)

    for n in labels[1:]:
        D = data[n]
        if D["n_rec"] != nrec:
            print("  %s: 记录数不同 (%d vs %d)" % (n, D["n_rec"], nrec))
            continue

        str_diff = 0
        num_diff = 0
        fmt_only = 0
        samples = []

        for r in range(nrec):
            for c in range(nf):
                ftype = B["fields"][c]["type"]
                va = norm_value(ftype, B["records"][r][c])
                vb = norm_value(ftype, D["records"][r][c])
                if va[0] != vb[0]:
                    str_diff += 1
                    if len(samples) < 3:
                        samples.append((r, c, va, vb))
                elif va[1] != vb[1]:
                    if ftype in ("N", "F"):
                        num_diff += 1
                        if len(samples) < 6:
                            samples.append((r, c, va, vb))
                    else:
                        str_diff += 1
                        if len(samples) < 6:
                            samples.append((r, c, va, vb))
                else:
                    # 值相同，但原始字节可能不同（右对齐 vs 左对齐）
                    if B["records"][r][c] != D["records"][r][c]:
                        fmt_only += 1

        status = "值完全相同" if (str_diff == 0 and num_diff == 0) else "存在真实差异"
        print("  %s vs %s: %s" % (base, n, status))
        print("    原始字节不同但值相同（格式差异）: %d 处" % fmt_only)
        print("    数值不相等                        : %d 处" % num_diff)
        print("    字符串/日期等不等                 : %d 处" % str_diff)
        for r, c, va, vb in samples:
            print("      [%d] 字段%s: %r vs %r"
                  % (r, B["fields"][c]["name"], va[1], vb[1]))
        print()

    return 0


def main():
    if len(sys.argv) < 2:
        print("usage: compare_outputs.py <dir> [impl...]")
        return 2
    d = sys.argv[1]
    names = sys.argv[2:] if len(sys.argv) > 2 else ["FDBF", "PDbf", "pdbf_FZ"]
    return compare(d, names)


if __name__ == "__main__":
    sys.exit(main())
