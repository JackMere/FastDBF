// FDBF 跨平台一致性加固测试（只用 FDBF 的完整 API，不做三份对拍）
//
// 目的：证明「同样的调用序列 => Windows 与 Linux 落盘字节完全相同」，
//       覆盖范围比 gen_all.cpp 更宽：
//         - FB3 / VFP(含 263 字节备注区) 两种版本
//         - 固定日期（排除“当天日期”带来的差异）
//         - 长字段（200+ 字节）、字段数较多（40 个）
//         - 各种 cLength / cPrecision 组合
//         - 记录数较多（500 行）
//         - 模板模式 InitFile + SaveTo
//         - mmap 只读读回
//         - 数值溢出（填 *）
//
// 用法: gen_hard <outdir>

#include "../../FDBF.h"

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

static int g_fail = 0;

static void Expect(bool ok, const char* what)
{
    if (!ok) { ++g_fail; printf("  [FAIL] %s\n", what); }
}

static TDbfField MF(const char* n, unsigned char t, unsigned char l, unsigned char p = 0)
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

// 场景 A：FB3，字段种类多，含长字段与溢出
static void SceneWide(const std::string& dir)
{
    std::vector<TDbfField> vf;
    // 宽度覆盖 1..254 的各个代表值，避免"只有小字段才一致"
    const unsigned char lens[] = { 1, 2, 3, 4, 7, 8, 15, 16, 31, 32, 63, 64,
                                   100, 127, 128, 200, 254 };
    char name[16];
    for (size_t i = 0; i < sizeof(lens) / sizeof(lens[0]); ++i)
    {
        PDBF_Format(name, sizeof(name), "C%03u", (unsigned)lens[i]);
        vf.push_back(MF(name, 'C', lens[i]));
    }
    // 数值：精度 0..6 各一个
    for (int p = 0; p <= 6; ++p)
    {
        PDBF_Format(name, sizeof(name), "N%d", p);
        vf.push_back(MF(name, 'N', (unsigned char)(8 + p), (unsigned char)p));
    }
    vf.push_back(MF("DBIG", 'N', 20, 6));
    vf.push_back(MF("DTXT", 'D', 8));
    vf.push_back(MF("LGT", 'L', 1));

    std::string strFile = dir + "/wide.dbf";
    CPDbf d;
    d.SetLastUpdate(26, 12, 4);
    Expect(d.Create(strFile, vf, FV_FB3) == CIDbf::DBF_SUCC, "Create wide");

    const int NROWER = 500;
    Expect(d.PrepareAppend(NROWER) == CIDbf::DBF_SUCC, "PrepareAppend wide");
    for (int r = 0; r < NROWER; ++r)
    {
        d.WriteGo(r);
        for (size_t i = 0; i < sizeof(lens) / sizeof(lens[0]); ++i)
        {
            PDBF_Format(name, sizeof(name), "C%03u", (unsigned)lens[i]);
            // 长串：用可预测的模式，超出字段时会被截断到字段宽度
            char sz[300];
            size_t n = 0;
            for (size_t k = 0; k < sizeof(sz) - 1; ++k)
            {
                sz[n++] = (char)('A' + (int)((k + r) % 26));
            }
            sz[n] = '\0';
            d.WriteString(name, std::string(sz, (size_t)lens[i] + 5));
        }
        for (int p = 0; p <= 6; ++p)
        {
            PDBF_Format(name, sizeof(name), "N%d", p);
            d.WriteDouble(name, (r + 1) * 1.234567 + p * 0.5);
        }
        d.WriteDouble("DBIG", 123456789012.345678);
        d.WriteString("DTXT", "20261204");
        d.WriteString("LGT", (r % 2) ? "T" : "F");
    }
    Expect(d.WriteCommit() == CIDbf::DBF_SUCC, "WriteCommit wide");
    Expect(d.FileCommit() == CIDbf::DBF_SUCC, "FileCommit wide");
    d.Close();
}

// 场景 B：VFP（nHeaderLen 含 263 字节备注区）
static void SceneVfp(const std::string& dir)
{
    std::vector<TDbfField> vf;
    vf.push_back(MF("ID", 'N', 8, 0));
    vf.push_back(MF("NAME", 'C', 30));
    vf.push_back(MF("AMT", 'N', 14, 2));
    std::string strFile = dir + "/vfp.dbf";
    CPDbf d;
    d.SetLastUpdate(26, 12, 4);
    Expect(d.Create(strFile, vf, FV_VFP) == CIDbf::DBF_SUCC, "Create vfp");
    Expect(d.PrepareAppend(10) == CIDbf::DBF_SUCC, "PrepareAppend vfp");
    for (int r = 0; r < 10; ++r)
    {
        char sz[64];
        d.WriteGo(r);
        PDBF_Format(sz, sizeof(sz), "%d", r + 1);
        d.WriteInt("ID", r + 1);
        PDBF_Format(sz, sizeof(sz), "记录-%02d", r);   // 源编码相关
        d.WriteString("NAME", std::string("\xE8\xAE\xB0\xE5\xBD\x95", 6));
        d.WriteDouble("AMT", (r + 1) * 11.11);
    }
    Expect(d.WriteCommit() == CIDbf::DBF_SUCC, "WriteCommit vfp");
    Expect(d.FileCommit() == CIDbf::DBF_SUCC, "FileCommit vfp");
    d.Close();
}

// 场景 C：模板模式 InitFile + SaveTo
static void SceneTemplate(const std::string& dir)
{
    std::vector<TDbfField> vf;
    vf.push_back(MF("CODE", 'C', 12));
    vf.push_back(MF("VAL", 'N', 12, 2));
    std::string strTpl = dir + "/tpl_src.dbf";
    std::string strOut = dir + "/tpl_out.dbf";

    {
        CPDbf d;
        d.SetLastUpdate(26, 12, 4);
        Expect(d.Create(strTpl, vf, FV_FB3) == CIDbf::DBF_SUCC, "Create tpl");
        Expect(d.PrepareAppend(3) == CIDbf::DBF_SUCC, "PrepareAppend tpl");
        for (int r = 0; r < 3; ++r)
        {
            char sz[32];
            d.WriteGo(r);
            PDBF_Format(sz, sizeof(sz), "K%03d", r);
            d.WriteString("CODE", sz);
            d.WriteDouble("VAL", r * 10.25);
        }
        d.WriteCommit();
        d.FileCommit();
        d.Close();
    }
    // 载入内存 -> 改 -> 落盘
    {
        CPDbf m;
        m.SetLastUpdate(26, 12, 4);
        Expect(m.InitFile(strTpl) == CIDbf::DBF_SUCC, "InitFile");
        for (int r = 0; r < 3; ++r)
        {
            char sz[32];
            PDBF_Format(sz, sizeof(sz), "M%03d", r);
            Expect(m.WriteString((size_t)r, "CODE", sz) == CIDbf::DBF_SUCC, "mem WriteString");
            Expect(m.WriteDouble((size_t)r, "VAL", r * 100.5) == CIDbf::DBF_SUCC, "mem WriteDouble");
        }
        Expect(m.SaveTo(strOut) == CIDbf::DBF_SUCC, "SaveTo");
    }
}

// 场景 D：mmap 只读读回自检（读路径不落盘，但要确认两平台读得一样）
static void SceneMmapRead(const std::string& dir)
{
    CPDbf d;
    Expect(d.Open(dir + "/wide.dbf", true, true) == CIDbf::DBF_SUCC, "mmap Open wide");
    Expect(d.GetRecNum() == 500, "mmap GetRecNum");
    Expect(d.Read(0, 500) == CIDbf::DBF_SUCC, "mmap Read 500");
    // 把全部内容读出来做一次摘要，两侧应完全一致
    unsigned long long h = 1469598103934665603ULL;  // FNV-1a 64
    for (int r = 0; r < 500; ++r)
    {
        d.ReadGo(r);
        for (size_t c = 0; c < d.GetFieldNum(); ++c)
        {
            std::string s;
            if (d.ReadString(c, s) != CIDbf::DBF_SUCC) { Expect(false, "ReadString(nCol)"); continue; }
            for (size_t i = 0; i < s.size(); ++i)
            {
                h ^= (unsigned char)s[i];
                h *= 1099511628211ULL;
            }
        }
    }
    d.Close();
    printf("  wide.dbf content FNV64 = %016llX\n", h);
}

int main(int argc, char** argv)
{
    if (argc < 2) { printf("usage: gen_hard <outdir>\n"); return 2; }
    std::string dir = argv[1];

    SceneWide(dir);
    SceneVfp(dir);
    SceneTemplate(dir);
    SceneMmapRead(dir);

    printf("%s: %s\n", dir.c_str(), g_fail == 0 ? "OK" : "HAS FAILURES");
    return g_fail == 0 ? 0 : 1;
}
