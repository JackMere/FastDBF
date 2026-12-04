// 两个工程的真实写入模式对比（不是合成基准，而是照抄调用序列）
//
// A. JS 模式: 每笔 Open -> PrepareAppend(1) -> Write*19 -> WriteCommit -> Close
//              照抄 VMarket_JS/handleHKQTSL.cpp
// B. NEEQ 模式: 一次 Open -> 循环 PrepareAppend(1) -> Write*19 -> WriteCommit
//              照抄 VMarket_NEEQ/handleHbData.cpp（文件常开）
// C. NEEQ 批量: 一次 Open -> PrepareAppend(N) -> N 行 -> WriteCommit
//
// 关键差异：A 每笔都重新打开/关闭文件，这是最大的开销来源。

#include "../../FDBF.h"
#include "demo_schema.h"

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>
#include <algorithm>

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

// 照抄真实 nqhb.dbf 的 19 字段（200 字节行）
// A. JS 模式：每笔 Open/Close
static double RunJsMode(const std::string& dir, int N)
{
    std::string f = dir + "/m_js.dbf";
    {
        CPDbf d;
        d.SetLastUpdate(26, 12, 4);
        if (d.Create(f, DemoFields(), FV_FB3) != CIDbf::DBF_SUCC) return -1;
        d.Close();
    }

    double t0 = NowMs();
    for (int r = 0; r < N; ++r)
    {
        CPDbf d;
        if (d.Open(f, false) != CIDbf::DBF_SUCC) return -1;
        if (d.PrepareAppend(1) != CIDbf::DBF_SUCC) { d.Close(); return -1; }
        DemoWriteRow(d, 0, r);
        if (d.WriteCommit() != CIDbf::DBF_SUCC) { d.Close(); return -1; }
        d.Close();
    }
    return NowMs() - t0;
}

// B. NEEQ 模式：文件常开，每笔提交
static double RunNeeqMode(const std::string& dir, int N)
{
    std::string f = dir + "/m_neeq.dbf";
    {
        CPDbf d;
        d.SetLastUpdate(26, 12, 4);
        if (d.Create(f, DemoFields(), FV_FB3) != CIDbf::DBF_SUCC) return -1;
        d.Close();
    }

    CPDbf d;
    if (d.Open(f, false) != CIDbf::DBF_SUCC) return -1;

    double t0 = NowMs();
    for (int r = 0; r < N; ++r)
    {
        if (d.PrepareAppend(1) != CIDbf::DBF_SUCC) { d.Close(); return -1; }
        DemoWriteRow(d, 0, r);
        if (d.WriteCommit() != CIDbf::DBF_SUCC) { d.Close(); return -1; }
    }
    double ms = NowMs() - t0;
    d.Close();
    return ms;
}

// C. 批量：一次 PrepareAppend(N)
static double RunBatchMode(const std::string& dir, int N)
{
    std::string f = dir + "/m_batch.dbf";
    {
        CPDbf d;
        d.SetLastUpdate(26, 12, 4);
        if (d.Create(f, DemoFields(), FV_FB3) != CIDbf::DBF_SUCC) return -1;
        d.Close();
    }

    CPDbf d;
    if (d.Open(f, false) != CIDbf::DBF_SUCC) return -1;

    double t0 = NowMs();
    if (d.PrepareAppend((size_t)N) != CIDbf::DBF_SUCC) { d.Close(); return -1; }
    for (int r = 0; r < N; ++r) DemoWriteRow(d, r, r);
    if (d.WriteCommit() != CIDbf::DBF_SUCC) { d.Close(); return -1; }
    double ms = NowMs() - t0;
    d.Close();
    return ms;
}

// D. 批量 + 一次 FileCommit（写文件尾标志）
static double RunBatchFile(const std::string& dir, int N)
{
    std::string f = dir + "/m_batchf.dbf";
    {
        CPDbf d;
        d.SetLastUpdate(26, 12, 4);
        if (d.Create(f, DemoFields(), FV_FB3) != CIDbf::DBF_SUCC) return -1;
        d.Close();
    }

    CPDbf d;
    if (d.Open(f, false) != CIDbf::DBF_SUCC) return -1;

    double t0 = NowMs();
    if (d.PrepareAppend((size_t)N) != CIDbf::DBF_SUCC) { d.Close(); return -1; }
    for (int r = 0; r < N; ++r) DemoWriteRow(d, r, r);
    if (d.WriteCommit() != CIDbf::DBF_SUCC) { d.Close(); return -1; }
    if (d.FileCommit() != CIDbf::DBF_SUCC) { d.Close(); return -1; }
    double ms = NowMs() - t0;
    d.Close();
    return ms;
}

static void Rep(const char* name, int N, double ms)
{
    if (ms < 0) { printf("%-24s FAILED\n", name); return; }
    printf("%-24s %9.2f ms  %8.2f us/笔  %11.0f 笔/秒\n",
           name, ms, ms * 1000.0 / N, N * 1000.0 / ms);
}

typedef double (*Fn)(const std::string&, int);

static double Med(Fn fn, const std::string& dir, int N, int rounds)
{
    std::vector<double> v;
    for (int i = 0; i < rounds; ++i)
    {
        double x = fn(dir, N);
        if (x < 0) return -1;
        v.push_back(x);
    }
    std::sort(v.begin(), v.end());
    return v[v.size() / 2];
}

int main(int argc, char** argv)
{
    if (argc < 2) { printf("usage: modes <workdir>\n"); return 2; }
    std::string dir = argv[1];

    const int N = 20000;
    const int R = 3;

    printf("== 两个工程的真实写入模式 (N=%d 笔, 19 字段/200 字节) ==\n\n", N);

    double a = Med(RunJsMode,    dir, N, R);
    double b = Med(RunNeeqMode,  dir, N, R);
    double c = Med(RunBatchMode, dir, N, R);
    double e = Med(RunBatchFile, dir, N, R);

    Rep("JS: 每笔 Open/Close", N, a);
    Rep("NEEQ: 常开+每笔提交", N, b);
    Rep("批量: 一次 PrepareAppend", N, c);
    Rep("批量+FileCommit", N, e);

    printf("\n  相对批量基准:\n");
    if (c > 0)
    {
        printf("    JS 模式慢 %.1f 倍\n", a / c);
        printf("    NEEQ 模式慢 %.1f 倍\n", b / c);
    }
    return 0;
}
