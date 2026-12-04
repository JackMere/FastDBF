#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
独立的 DBF 解析器 / 合规检查器（不使用被测 C++ 代码的任何逻辑）。

用途：作为第三方裁判，把三份头文件生成的 .dbf 解析成「字段名 -> 值」的
语义视图，并检查其是否满足 dBASE/xBase 规范（clicketyclick.dk 版规范）。

用法：
    python dbflint.py dump  <file.dbf>   # 打印全部结构 + 记录 + 合规报告
    python dbflint.py json  <file.dbf>   # 输出 JSON（供比对）
"""
import json
import struct
import sys

VALID_TYPES = set("CNDLMFGBIYTV@+O")

# 字段描述符布局（32 字节）
#  0-10  name(11)  11 type  12-15 field data address  16 length
#  17    decimal  18-19 reserved(multi-user dBASE)   20 work area id
#  21-22 reserved  23 SET FIELDS flag  24-30 reserved  31 index flag


def parse(path):
    with open(path, "rb") as f:
        raw = f.read()

    if len(raw) < 32:
        raise ValueError("file too short: %d bytes" % len(raw))

    ver = raw[0]
    yy, mm, dd = raw[1], raw[2], raw[3]
    n_rec = struct.unpack_from("<I", raw, 4)[0]
    n_head = struct.unpack_from("<H", raw, 8)[0]
    n_rec_len = struct.unpack_from("<H", raw, 10)[0]

    problems = []

    # FoxPro / VFP 系：0x30 / 0x31 / 0x32 / 0xF5 / 0x02 / 0xFB
    is_foxpro = ver in (0x30, 0x31, 0x32, 0xF5, 0x02, 0xFB)

    # ---- 字段描述符区 ----
    fields = []
    pos = 32
    term_pos = -1
    while pos + 32 <= len(raw):
        if raw[pos] == 0x0D:
            term_pos = pos
            break
        if raw[pos] == 0x00:
            problems.append("字段描述符区出现 0x00 填充（pos=%d）" % pos)
            break
        name = raw[pos:pos + 11].split(b"\x00")[0]
        ftype = chr(raw[pos + 11])
        faddr = struct.unpack_from("<I", raw, pos + 12)[0]
        length = raw[pos + 16]
        dec = raw[pos + 17]
        res18 = struct.unpack_from("<H", raw, pos + 18)[0]
        work_id = raw[pos + 20]
        setfields = raw[pos + 23]
        index_flag = raw[pos + 31]

        if ftype not in VALID_TYPES:
            problems.append("字段 %s 类型非法: %r" % (name.decode("latin1"), ftype))
        if length == 0:
            problems.append("字段 %s 长度为 0" % name.decode("latin1"))
        # 偏移 18-19 的语义随版本而变（见 clicketyclick 规范）：
        #   dBASE III/IV       : "Reserved for multi-user dBASE"，注 3 要求填 00h
        #   FoxPro/VFP (0x30/1): "Field Flags"，bit0=系统列, bit1=可存null, bit2=二进制
        # 只有非 FoxPro 版本才把非 0 视为违规。
        if res18 != 0 and not is_foxpro:
            problems.append("字段 %s 的偏移 18-19 非 0（=0x%04X），"
                            "dBASE III/IV 要求保留为 0"
                            % (name.decode("latin1"), res18))
        elif res18 != 0 and (res18 & ~0x07) != 0:
            problems.append("字段 %s 的 Field Flags 0x%04X 含未定义位"
                            % (name.decode("latin1"), res18))

        fields.append({
            "name": name.decode("latin1"),
            "type": ftype,
            "field_data_address": faddr,
            "length": length,
            "decimal": dec,
            "reserved_18_19": res18,
            "work_area_id": work_id,
            "set_fields_flag": setfields,
            "index_flag": index_flag,
        })
        pos += 32

    if term_pos < 0:
        problems.append("字段描述符区未找到 0x0D 结束标志")

    # ---- 头部长度一致性 ----
    expect_head = 32 + 32 * len(fields) + 1
    if n_head < expect_head:
        problems.append("nHeaderLen=%d 小于 32+32*%d+1=%d" % (n_head, len(fields), expect_head))
        rec_start = n_head
    else:
        # 其余部分视为头部备注/填充（VFP 的 263 字节 DBC backlink 属此类）
        rec_start = n_head

    # ---- 记录长度一致性 ----
    sum_len = 1 + sum(f["length"] for f in fields)
    if n_rec_len != sum_len:
        problems.append("nRecLen=%d 与 1+sum(字段长度)=%d 不一致" % (n_rec_len, sum_len))

    # ---- 文件尾 ----
    if len(raw) >= 1 and raw[-1] != 0x1A:
        problems.append("文件末尾不是 0x1A（实际 0x%02X）" % raw[-1])

    # ---- 记录区 ----
    records = []
    for r in range(n_rec):
        off = rec_start + r * n_rec_len
        if off + n_rec_len > len(raw):
            problems.append("记录 %d 超出文件末尾" % r)
            break
        row = raw[off:off + n_rec_len]
        deleted = row[0:1]
        if deleted not in (b" ", b"*"):
            problems.append("记录 %d 的删除标志非法: %r" % (r, deleted))
        p = 1
        vals = {}
        rawvals = {}
        for f in fields:
            chunk = row[p:p + f["length"]]
            p += f["length"]
            rawvals[f["name"]] = chunk
            vals[f["name"]] = decode_value(f, chunk)
        records.append({
            "deleted": deleted == b"*",
            "values": vals,
            "raw": rawvals,
        })

    return {
        "path": path,
        "size": len(raw),
        "version": ver,
        "last_update": "%02d-%02d-%02d" % (yy, mm, dd),
        "n_records": n_rec,
        "n_header_len": n_head,
        "n_rec_len": n_rec_len,
        "record_start": rec_start,
        "header_padding": n_head - expect_head,
        "fields": fields,
        "records": records,
        "problems": problems,
    }


def decode_value(f, chunk):
    t = f["type"]
    if t == "C":
        # 按 GBK 解码；解码失败则原样给 hex，便于发现半字符截断
        s = chunk.rstrip(b" \x00")
        try:
            return s.decode("gbk")
        except UnicodeDecodeError:
            return "HEX:" + s.hex()
    if t == "N" or t == "F":
        s = chunk.strip()
        if not s:
            return None
        try:
            txt = s.decode("ascii")
        except UnicodeDecodeError:
            return "HEX:" + s.hex()
        # 记录原始文本，同时给数值，便于同时验证格式与语义
        return txt
    if t == "D":
        s = chunk.strip()
        return s.decode("ascii", "replace") if s else None
    if t == "L":
        s = chunk.strip()
        return s.decode("ascii", "replace") if s else None
    return chunk.hex()


def dump(d):
    print("== %s ==" % d["path"])
    print("  文件大小      : %d" % d["size"])
    print("  版本字节      : 0x%02X" % d["version"])
    print("  最后更新      : %s" % d["last_update"])
    print("  记录数        : %d" % d["n_records"])
    print("  头长度        : %d (其中备注/填充 %d)" % (d["n_header_len"], d["header_padding"]))
    print("  记录长度      : %d" % d["n_rec_len"])
    print("  记录起始偏移  : %d" % d["record_start"])
    print("  字段数        : %d" % len(d["fields"]))
    print("  --- 字段描述符 ---")
    for f in d["fields"]:
        print("    %-10s type=%s len=%3d dec=%d addr=0x%08X res18=%04X" % (
            f["name"], f["type"], f["length"], f["decimal"],
            f["field_data_address"], f["reserved_18_19"]))
    print("  --- 记录 ---")
    for i, r in enumerate(d["records"]):
        print("    [%d]%s" % (i, " (deleted)" if r["deleted"] else ""))
        for f in d["fields"]:
            n = f["name"]
            raw = r["raw"][n]
            print("        %-10s = %-24r  raw=%s" % (n, r["values"][n], raw.hex()))
    if d["problems"]:
        print("  --- 规范问题 (%d) ---" % len(d["problems"]))
        for p in d["problems"]:
            print("    ! %s" % p)
    else:
        print("  --- 规范检查: 通过 ---")


def to_json(d):
    out = {
        "size": d["size"],
        "version": d["version"],
        "n_records": d["n_records"],
        "n_header_len": d["n_header_len"],
        "n_rec_len": d["n_rec_len"],
        "header_padding": d["header_padding"],
        "fields": d["fields"],
        "records": [{"deleted": r["deleted"], "values": r["values"]} for r in d["records"]],
        "problems": d["problems"],
    }
    return json.dumps(out, ensure_ascii=False, indent=2, sort_keys=True)


if __name__ == "__main__":
    sys.stdout.reconfigure(encoding="utf-8")
    mode = sys.argv[1] if len(sys.argv) > 1 else "dump"
    for path in sys.argv[2:]:
        d = parse(path)
        if mode == "json":
            print(to_json(d))
        else:
            dump(d)
            print()
