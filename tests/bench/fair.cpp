// 公平对比：同样写 19 个字段，内存模式 vs 直接落盘模式
//
// 之前 hb-template 只写 1 个字段(HBCJSL)，hb-append 写 19 个，两者不可比。
// 这里让两者写完全相同的 19 个字段，只改写入介质。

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

// 写满 19 个字段（按列号，排除 FindField 干扰）
// 模式 0：直接落盘（Open + PrepareAppend + 写 + WriteCommit）
static double RunFileMode(const std::string& dir, int N)
{
    std::string f = dir + "/fm_file.dbf";
    CPDbf d;
    d.SetLastUpdate(26, 12, 4);
    if (d.Create(f, DemoFields(), FV_FB3) != CIDbf::DBF_SUCC) return -1;
    if (d.PrepareAppend((size_t)N) != CIDbf::DBF_SUCC) { d.Close(); return -1; }

    double t0 = NowMs();
    for (int r = 0; r < N; ++r)
    {
        d.WriteGo(r);
        DemoWriteRow(d, r, r);
    }
    d.WriteCommit(); d.FileCommit();
    double ms = NowMs() - t0;
    d.Close();
    return ms;
}

// 模式 1：内存模式（InitFile 空表 + 内存写 + SaveTo）
static double RunMemMode(const std::string& dir, int N)
{
    // 先造一个 N 行空表作模板
    std::string tpl = dir + "/fm_tpl.dbf";
    {
        CPDbf t;
        t.SetLastUpdate(26, 12, 4);
        if (t.Create(tpl, DemoFields(), FV_FB3) != CIDbf::DBF_SUCC) return -1;
        // 注意：PrepareAppend 只分配缓冲，不产生记录；要预分配 N 行真实记录
        // 必须用 Append(N)。这里需要的是「N 行模板」，所以用 Append。
        if (t.Append((size_t)N) != CIDbf::DBF_SUCC) { t.Close(); return -1; }
        t.Close();
    }
    std::string out = dir + "/fm_mem.dbf";

    double t0 = NowMs();
    CPDbf d;
    if (d.InitFile(tpl) != CIDbf::DBF_SUCC) return -1;
    for (int r = 0; r < N; ++r)
    {
        d.WriteGo(r);
        DemoWriteRow(d, r, r);
    }
    int rc = d.SaveTo(out);
    double ms = NowMs() - t0;
    if (rc != CIDbf::DBF_SUCC) return -1;
    return ms;
}

int main(int argc, char** argv)
{
    if (argc < 2) { printf("usage: fair <workdir>\n"); return 2; }
    std::string dir = argv[1];
    const int N = 100000;
    const int ROUNDS = 5;

    printf("== 公平对比: 同样写 19 个字段 (N=%d) ==\n\n", N);

    std::vector<double> vf, vm;
    for (int i = 0; i < ROUNDS; ++i)
    {
        double a = RunFileMode(dir, N);
        if (a < 0) { printf("file mode failed\n"); return 1; }
        vf.push_back(a);
        double b = RunMemMode(dir, N);
        if (b < 0) { printf("mem mode failed\n"); return 1; }
        vm.push_back(b);
    }
    std::sort(vf.begin(), vf.end());
    std::sort(vm.begin(), vm.end());
    double mf = vf[vf.size() / 2];
    double mm = vm[vm.size() / 2];

    printf("%-26s %9.2f ms  %7.2f us/row\n", "直接落盘 (Open+Commit)", mf, mf * 1000.0 / N);
    printf("%-26s %9.2f ms  %7.2f us/row\n", "内存模式 (InitFile+SaveTo)", mm, mm * 1000.0 / N);
    printf("\n  内存模式相对提速: %.2fx\n", mf / mm);
    return 0;
}
