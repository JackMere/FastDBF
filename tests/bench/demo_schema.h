// 通用演示表结构（不含任何业务语义，可安全公开）
//
// 18 字段 / 记录长度 215 字节，覆盖 C / N / D / L 四种类型，
// 字段宽度与真实业务表同量级，便于性能数据横向参考。
//
// 各 bench 程序共用本文件，避免每处重复定义。

#ifndef DEMO_SCHEMA_H
#define DEMO_SCHEMA_H

#include "../../FDBF.h"

#include <cstring>

// 列号常量（按列号访问可跳过 FindField 的字符串查找）
enum DemoCol
{
    COL_ID = 0,
    COL_BIZDATE,
    COL_BIZTIME,
    COL_CODE,
    COL_NAME,
    COL_TYPE,
    COL_AMOUNT,
    COL_PRICE,
    COL_QTY,
    COL_BALANCE,
    COL_ACCOUNT,
    COL_BRANCH,
    COL_OPERATOR,
    COL_STATUS,
    COL_FLAG,
    COL_SEQ,
    COL_EXT1,
    COL_NOTE,
    COL_COUNT
};

static inline TDbfField DemoMakeField(const char* n, unsigned char t,
                                      unsigned char l, unsigned char p = 0)
{
    TDbfField f;
    size_t k = strlen(n);
    if (k > sizeof(f.szName) - 1) k = sizeof(f.szName) - 1;
    memcpy(f.szName, n, k);
    f.cType = t;
    f.cLength = l;
    f.cPrecisionLength = p;
    return f;
}

// 演示表字段定义
static inline std::vector<TDbfField> DemoFields()
{
    std::vector<TDbfField> vf;
    vf.push_back(DemoMakeField("ID",       'N', 10, 0));
    vf.push_back(DemoMakeField("BIZDATE",  'D',  8, 0));
    vf.push_back(DemoMakeField("BIZTIME",  'C',  8, 0));
    vf.push_back(DemoMakeField("CODE",     'C', 12, 0));
    vf.push_back(DemoMakeField("NAME",     'C', 20, 0));
    vf.push_back(DemoMakeField("TYPE",     'C',  4, 0));
    vf.push_back(DemoMakeField("AMOUNT",   'N', 16, 2));
    vf.push_back(DemoMakeField("PRICE",    'N', 14, 3));
    vf.push_back(DemoMakeField("QTY",      'N', 12, 0));
    vf.push_back(DemoMakeField("BALANCE",  'N', 16, 2));
    vf.push_back(DemoMakeField("ACCOUNT",  'C', 20, 0));
    vf.push_back(DemoMakeField("BRANCH",   'C', 10, 0));
    vf.push_back(DemoMakeField("OPERATOR", 'C', 12, 0));
    vf.push_back(DemoMakeField("STATUS",   'C',  2, 0));
    vf.push_back(DemoMakeField("FLAG",     'L',  1, 0));
    vf.push_back(DemoMakeField("SEQ",      'N',  9, 0));
    vf.push_back(DemoMakeField("EXT1",     'C', 20, 0));
    vf.push_back(DemoMakeField("NOTE",     'C', 20, 0));
    return vf;
}

// 按列号填满一行（18 个字段），用于性能基准
// 字段名全部通用，不涉及任何具体业务
static inline void DemoWriteRow(CPDbf& d, int iRow, int i)
{
    char sz[64];
    d.WriteGo(iRow);

    PDBF_Format(sz, sizeof(sz), "%d", i);
    d.WriteString(COL_ID, sz);
    d.WriteString(COL_BIZDATE, "20261204");
    d.WriteString(COL_BIZTIME, "09300000");

    PDBF_Format(sz, sizeof(sz), "C%06d", ((i % 999999) + 1));
    d.WriteString(COL_CODE, sz);

    PDBF_Format(sz, sizeof(sz), "ITEM-%04d", i % 10000);
    d.WriteString(COL_NAME, sz);

    d.WriteString(COL_TYPE, "B");
    d.WriteDouble(COL_AMOUNT, 1234.56 + (i % 100) * 0.01);
    d.WriteDouble(COL_PRICE, 10.125 + (i % 50) * 0.001);
    d.WriteInt(COL_QTY, 100 + i % 900);
    d.WriteDouble(COL_BALANCE, 98765.43 - (i % 1000) * 0.1);
    d.WriteString(COL_ACCOUNT, "A123456789012345");
    d.WriteString(COL_BRANCH, "888888");
    d.WriteString(COL_OPERATOR, "13800000000");
    d.WriteString(COL_STATUS, "0");
    d.WriteString(COL_FLAG, (i % 2) ? "T" : "F");

    PDBF_Format(sz, sizeof(sz), "%d", i);
    d.WriteString(COL_SEQ, sz);
    d.WriteString(COL_EXT1, "");
    d.WriteString(COL_NOTE, "");
}

#endif // DEMO_SCHEMA_H
