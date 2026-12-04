// 数据类型全覆盖生成程序（三份头文件共用同一份源码，仅靠 -DHDR 切换）
//
// 只用三份头文件都有的公共 API：
//   Create(strFile, vecField)
//   PrepareAppend / WriteGo / WriteString(name) / WriteInt(name) /
//   WriteLong(name) / WriteDouble(name) / WriteCommit / FileCommit / Close
// 不使用 SetLastUpdate / InitFile / SaveTo / WriteFieldBatch / 3 参 Open，
// 因为它们并非三份都提供，用了就不是公平对拍了。
//
// 中文一律用 UTF-8 字节串（GCC/MSVC 下的字面量形态），
// 让「转不转 GBK」这一差异能真实暴露出来。

// 默认用合并版 FDBF.h；做三份对拍时用 -DHDR='"PDbf.h"' 之类覆盖
#ifndef HDR
#  define HDR "../../FDBF.h"
#endif
#include HDR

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

int main(int argc, char** argv)
{
    if (argc < 2) { printf("usage: gen <outdir>\n"); return 2; }
    std::string dir = argv[1];

    // ------------------------------------------------------------------
    // 字段定义：覆盖 C / N / D / L / F 五种类型及其边界
    // ------------------------------------------------------------------
    std::vector<TDbfField> vf;
    // C 型
    vf.push_back(MF("C_ASCII",  'C', 10));   // 普通 ASCII
    vf.push_back(MF("C_CN",     'C', 20));   // 中文，UTF-8 输入
    vf.push_back(MF("C_FULL",   'C', 10));   // 恰好写满 10 字节
    vf.push_back(MF("C_ODD",    'C',  7));   // 奇数字节，考验字符边界截断
    vf.push_back(MF("C_EMPTY",  'C',  6));   // 空串
    vf.push_back(MF("C_OVER",   'C', 10));   // 超长 ASCII，必须截断
    // N 型
    vf.push_back(MF("N_INT",    'N',  8, 0));
    vf.push_back(MF("N_NEG",    'N',  8, 0));
    vf.push_back(MF("N_ZERO",   'N',  6, 0));
    vf.push_back(MF("N_DEC2",   'N', 14, 2));
    vf.push_back(MF("N_DEC4",   'N', 12, 4));
    vf.push_back(MF("N_BIG",    'N', 16, 2));
    vf.push_back(MF("N_PREC0",  'N', 10, 0)); // 精度 0，输入带小数
    vf.push_back(MF("N_NEGDEC", 'N', 12, 2));
    vf.push_back(MF("N_TIGHT",  'N',  6, 2)); // 长度不足以容纳，考验溢出处理
    // D 型
    vf.push_back(MF("D_OK",     'D',  8));
    vf.push_back(MF("D_EMPTY",  'D',  8));
    // L 型
    vf.push_back(MF("L_T",      'L',  1));
    vf.push_back(MF("L_F",      'L',  1));
    vf.push_back(MF("L_SPACE",  'L',  1));
    // F 型（浮点）
    vf.push_back(MF("F_DEC",    'F', 12, 2));

    std::string strFile = dir + "/all.dbf";
    CPDbf d;
    int rc = d.Create(strFile, vf);
    Expect(rc == CIDbf::DBF_SUCC, "Create");

    rc = d.PrepareAppend(2);
    Expect(rc == CIDbf::DBF_SUCC, "PrepareAppend");

    // ---------------------------- 第 0 行 ----------------------------
    d.WriteGo(0);
    d.WriteString("C_ASCII", "ABC");
    d.WriteString("C_CN",    "\xE6\xB5\x8B\xE8\xAF\x95\xE4\xB8\xAD\xE6\x96\x87"); // 测试中文
    d.WriteString("C_FULL",  "0123456789");
    // "中文截断测试" 的 UTF-8 共 18 字节，字段只有 7 字节：
    // 正确行为是按字符边界截断到 6 字节（3 个汉字）
    d.WriteString("C_ODD",   "\xE4\xB8\xAD\xE6\x96\x87\xE6\x88\xAA\xE6\x96\xAD\xE6\xB5\x8B\xE8\xAF\x95");
    d.WriteString("C_EMPTY", "");
    d.WriteString("C_OVER",  "ABCDEFGHIJKLMNOP");

    d.WriteInt   ("N_INT",    42);
    d.WriteInt   ("N_NEG",    -17);
    d.WriteInt   ("N_ZERO",   0);
    d.WriteDouble("N_DEC2",   1234.5678);
    d.WriteDouble("N_DEC4",   -0.125);
    d.WriteDouble("N_BIG",    12345678.9);
    d.WriteDouble("N_PREC0",  3.7);
    d.WriteDouble("N_NEGDEC", -9876.54);
    d.WriteDouble("N_TIGHT",  9999.999);

    d.WriteString("D_OK",    "20261204");
    d.WriteString("D_EMPTY", "");

    d.WriteString("L_T",     "T");
    d.WriteString("L_F",     "F");
    d.WriteString("L_SPACE", " ");

    d.WriteDouble("F_DEC",   1.25);

    // ---------------------------- 第 1 行 ----------------------------
    // 空值 / 零值 / 边界值
    d.WriteGo(1);
    d.WriteString("C_ASCII", "");
    d.WriteString("C_CN",    "");
    d.WriteString("C_FULL",  "");
    d.WriteString("C_ODD",   "A");
    d.WriteString("C_EMPTY", "X");
    d.WriteString("C_OVER",  "");
    d.WriteInt   ("N_INT",   0);
    d.WriteLong  ("N_NEG",   9223372036854775807LL);
    d.WriteInt   ("N_ZERO",  0);
    d.WriteDouble("N_DEC2",  0.0);
    d.WriteDouble("N_DEC4",  1e-10);
    d.WriteDouble("N_BIG",   -987654321.125);
    d.WriteDouble("N_PREC0", -2.5);
    d.WriteDouble("N_NEGDEC", 0.01);
    d.WriteDouble("N_TIGHT", 0.5);
    d.WriteString("D_OK",    "");
    d.WriteString("D_EMPTY", "");
    d.WriteString("L_T",     "F");
    d.WriteString("L_F",     "T");
    d.WriteString("L_SPACE", "?");
    d.WriteDouble("F_DEC",   -0.005);

    rc = d.WriteCommit();
    Expect(rc == CIDbf::DBF_SUCC, "WriteCommit");
    rc = d.FileCommit();
    Expect(rc == CIDbf::DBF_SUCC, "FileCommit");
    d.Close();

    // ------------------------------------------------------------------
    // 回读自检：确认三份实现自己都能把写进去的值读回来
    // （这一步只验证读写闭环，不跨实现比较）
    // ------------------------------------------------------------------
    CPDbf rd;
    rc = rd.Open(strFile, true);
    Expect(rc == CIDbf::DBF_SUCC, "Open(readonly)");
    Expect(rd.GetRecNum() == 2, "GetRecNum==2");
    Expect(rd.GetFieldNum() == vf.size(), "GetFieldNum");
    rc = rd.Read(0, 2);
    Expect(rc == CIDbf::DBF_SUCC, "Read");
    rd.ReadGo(0);
    std::string s;
    rd.ReadString("C_ASCII", s);
    Expect(CIDbf::Trim(s) == "ABC", "read C_ASCII");
    rd.ReadGo(0);
    rd.ReadString("C_FULL", s);
    Expect(CIDbf::Trim(s) == "0123456789", "read C_FULL");
    rd.ReadGo(0);
    int iv = 0;
    rd.ReadInt("N_INT", iv);
    Expect(iv == 42, "read N_INT");
    rd.ReadGo(0);
    double dv = 0;
    rd.ReadDouble("N_DEC2", dv);
    Expect(dv > 1234.56 && dv < 1234.58, "read N_DEC2");
    rd.Close();

    printf("%s: %s\n", strFile.c_str(), g_fail == 0 ? "OK" : "HAS FAILURES");
    return g_fail == 0 ? 0 : 1;
}
