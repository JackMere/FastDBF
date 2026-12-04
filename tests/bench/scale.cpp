// 规模扫描：验证「每秒多少笔」是否随数据量增长而衰减
//
// 之前只测到 10 万行（约 20MB），可能全在页缓存里，数字偏乐观。
// 这里扫到 200 万行（约 400MB），看 us/row 是否上升。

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

// 一次性追加 N 行（模拟日终批量导出/持续追加）
static double RunAppend(const std::string& dir, int N)
{
    char fn[256];
    PDBF_Format(fn, sizeof(fn), "%s/scale_%d.dbf", dir.c_str(), N);

    CPDbf d;
    d.SetLastUpdate(26, 12, 4);
    if (d.Create(fn, DemoFields(), FV_FB3) != CIDbf::DBF_SUCC) return -1;
    if (d.PrepareAppend((size_t)N) != CIDbf::DBF_SUCC) { d.Close(); return -1; }

    double t0 = NowMs();
    for (int r = 0; r < N; ++r)
    {
        char sz[64];
        d.WriteGo(r);
        PDBF_Format(sz, sizeof(sz), "CJ%06d", r);
        d.WriteString(0, sz);
        d.WriteString(1, "600000");
        PDBF_Format(sz, sizeof(sz), "HT%016d", r);
        d.WriteString(2, sz);
        d.WriteString(3, "A123456789");
        d.WriteInt(4, 100 + r % 10);
        d.WriteDouble(5, 10.125 + (r % 100) * 0.005);
        d.WriteInt(6, 100 + r % 10);
        d.WriteString(7, "888888");
        d.WriteString(8, "B987654321");
        d.WriteString(9, "09300000");
        d.WriteString(10, "20261204");
        d.WriteString(11, "B");
        d.WriteString(12, "0");
        d.WriteString(13, "0");
        d.WriteString(14, "0");
        d.WriteString(15, "0");
        d.WriteDouble(16, 0.0);
        d.WriteDouble(17, 0.0);
        d.WriteString(18, "");
    }
    d.WriteCommit();
    d.FileCommit();
    double ms = NowMs() - t0;
    d.Close();
    return ms;
}

int main(int argc, char** argv)
{
    if (argc < 2) { printf("usage: scale <workdir>\n"); return 2; }
    std::string dir = argv[1];

    const int sizes[] = { 100000, 500000, 1000000, 2000000 };

    printf("== 规模扫描 (NQHB 19 字段 / 200 字节每行, 不 fsync) ==\n");
    printf("%-12s %10s %12s %14s %14s\n",
           "行数", "文件大小", "总耗时", "us/row", "行/秒");
    printf("%s\n", "--------------------------------------------------------------------");

    for (size_t i = 0; i < sizeof(sizes) / sizeof(sizes[0]); ++i)
    {
        int N = sizes[i];
        double ms = RunAppend(dir, N);
        if (ms < 0) { printf("%-12d FAILED\n", N); continue; }
        double bytes = (double)N * 200.0 / (1024.0 * 1024.0);
        printf("%-12d %9.1fMB %10.1fms %13.3f %14.0f\n",
               N, bytes, ms, ms * 1000.0 / N, N * 1000.0 / ms);
    }
    return 0;
}
