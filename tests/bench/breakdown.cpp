// 拆解 hb-append 的开销构成：19 次 WriteString 里，究竟花在哪。
//
// 用法: breakdown <workdir>

#include "../../FDBF.h"
#include "demo_schema.h"

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#ifdef _WIN32
#include <windows.h>
static double NowMs()
{
    static LARGE_INTEGER freq;
    static bool bInit = false;
    if (!bInit) { QueryPerformanceFrequency(&freq); bInit = true; }
    LARGE_INTEGER c; QueryPerformanceCounter(&c);
    return (double)c.QuadPart * 1000.0 / (double)freq.QuadPart;
}
#else
#include <time.h>
static double NowMs()
{
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1.0e6;
}
#endif

static TDbfField MF(const char* n, unsigned char t, unsigned char l, unsigned char p = 0)
{
    TDbfField f; size_t k = strlen(n);
    if (k > sizeof(f.szName) - 1) k = sizeof(f.szName) - 1;
    memcpy(f.szName, n, k); f.cType = t; f.cLength = l; f.cPrecisionLength = p;
    return f;
}

int main(int argc, char** argv)
{
    if (argc < 2) { printf("usage: breakdown <workdir>\n"); return 2; }
    std::string dir = argv[1];
    const int N = 100000;

    std::string f = dir + "/bd.dbf";
    CPDbf d;
    d.SetLastUpdate(26, 12, 4);
    if (d.Create(f, DemoFields(), FV_FB3) != CIDbf::DBF_SUCC) return 1;
    if (d.PrepareAppend((size_t)N) != CIDbf::DBF_SUCC) return 1;

    // ---- A. 按字段名写入 ----
    double t0 = NowMs();
    for (int r = 0; r < N; ++r)
    {
        char sz[64];
        d.WriteGo(r);
        PDBF_Format(sz, sizeof(sz), "%d", r);
        d.WriteString("ID", sz);
        d.WriteString("BIZDATE", "20261204");
        d.WriteString("BIZTIME", "09300000");
        PDBF_Format(sz, sizeof(sz), "C%06d", ((r % 999999) + 1));
        d.WriteString("CODE", sz);
        PDBF_Format(sz, sizeof(sz), "ITEM-%04d", r % 10000);
        d.WriteString("NAME", sz);
        d.WriteString("TYPE", "B");
        d.WriteDouble("AMOUNT", 1234.56 + (r % 100) * 0.01);
        d.WriteDouble("PRICE", 10.125 + (r % 50) * 0.001);
        d.WriteInt("QTY", 100 + r % 900);
        d.WriteDouble("BALANCE", 98765.43 - (r % 1000) * 0.1);
        d.WriteString("ACCOUNT", "A123456789012345");
        d.WriteString("BRANCH", "888888");
        d.WriteString("OPERATOR", "13800000000");
        d.WriteString("STATUS", "0");
        d.WriteString("FLAG", (r % 2) ? "T" : "F");
        PDBF_Format(sz, sizeof(sz), "%d", r);
        d.WriteString("SEQ", sz);
        d.WriteString("EXT1", "");
        d.WriteString("NOTE", "");
    }
    double tA = NowMs() - t0;
    d.WriteCommit(); d.FileCommit();
    // 注意：这里不能 Close()——B/C 两段要继续用同一个文件句柄，
    // 关闭后再 PrepareAppend 会返回 DBF_FILE_ERROR。统一在最后关闭。

    // ---- B. 按列号写入（跳过 FindField）----
    if (d.PrepareAppend((size_t)N) != CIDbf::DBF_SUCC) { d.Close(); return 1; }
    double t0b = NowMs();
    for (int r = 0; r < N; ++r) DemoWriteRow(d, r, r);
    double tB = NowMs() - t0b;
    d.WriteCommit(); d.FileCommit();

    // ---- C. 仅 WriteGo + 1 个字段（隔离 WriteGo 开销）----
    if (d.PrepareAppend((size_t)N) != CIDbf::DBF_SUCC) { d.Close(); return 1; }
    double t0c = NowMs();
    for (int r = 0; r < N; ++r)
    {
        d.WriteGo(r);
        d.WriteString(0, "X");
    }
    double tC = NowMs() - t0c;
    d.WriteCommit(); d.FileCommit();
    d.Close();          // 三段共用句柄，此处统一关闭

    printf("== hb-append 开销拆解 (N=%d rows, 19 fields) ==\n\n", N);
    printf("%-40s %9.2f ms  %7.2f us/row\n", "A. 按字段名写 (19 次 FindField)", tA, tA * 1000.0 / N);
    printf("%-40s %9.2f ms  %7.2f us/row\n", "B. 按列号写 (跳过 FindField)", tB, tB * 1000.0 / N);
    printf("%-40s %9.2f ms  %7.2f us/row\n", "C. 仅 WriteGo + 1 字段", tC, tC * 1000.0 / N);
    printf("\n");
    printf("  FindField 占 A 的比例 : %.1f%%\n", (tA - tB) / tA * 100.0);
    printf("  纯 WriteGo 占比       : %.1f%%\n", tC / tA * 100.0);
    printf("  单行 19 字段填充成本  : %.2f us\n", (tA - tC) * 1000.0 / N);
    return 0;
}
