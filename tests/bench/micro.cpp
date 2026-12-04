// 细粒度拆解：19 字段里，数值 vs 字符串各占多少成本
//
// 撮合程序是数值密集的（价格、数量），所以这个比例决定优化方向：
//   若数值占大头 -> 优化格式化（预生成格式串 / 更快转换）
//   若字符串占大头 -> 优化 FillField（memset+memcpy 次数）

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

static const int N = 100000;

// 造一个只有 C 字段的表（19 个，长度和真实表一致）
static std::vector<TDbfField> AllStrFields()
{
    std::vector<TDbfField> vf;
    const unsigned char lens[19] = { 8, 6, 22, 10, 11, 12, 11, 6, 10, 8, 8, 2, 2, 1, 1, 1, 20, 20, 40 };
    char nm[16];
    for (int i = 0; i < 19; ++i)
    {
        PDBF_Format(nm, sizeof(nm), "F%02d", i);
        vf.push_back(MF(nm, 'C', lens[i]));
    }
    return vf;
}

// 造一个全是 N 字段的表（19 个，长度 11~20）
static std::vector<TDbfField> AllNumFields()
{
    std::vector<TDbfField> vf;
    char nm[16];
    for (int i = 0; i < 19; ++i)
    {
        PDBF_Format(nm, sizeof(nm), "F%02d", i);
        vf.push_back(MF(nm, 'N', (unsigned char)(11 + (i % 10)), 3));
    }
    return vf;
}

static double RunStrCol(const std::string& dir)
{
    std::string f = dir + "/micro_str.dbf";
    CPDbf d;
    d.SetLastUpdate(26, 12, 4);
    if (d.Create(f, AllStrFields(), FV_FB3) != CIDbf::DBF_SUCC) return -1;
    if (d.PrepareAppend((size_t)N) != CIDbf::DBF_SUCC) { d.Close(); return -1; }

    double t0 = NowMs();
    for (int r = 0; r < N; ++r)
    {
        d.WriteGo(r);
        for (size_t c = 0; c < 19; ++c) d.WriteString(c, "ABCDEFGHIJ");
    }
    d.WriteCommit(); d.FileCommit();
    double ms = NowMs() - t0;
    d.Close();
    return ms;
}

static double RunNumCol(const std::string& dir)
{
    std::string f = dir + "/micro_num.dbf";
    CPDbf d;
    d.SetLastUpdate(26, 12, 4);
    if (d.Create(f, AllNumFields(), FV_FB3) != CIDbf::DBF_SUCC) return -1;
    if (d.PrepareAppend((size_t)N) != CIDbf::DBF_SUCC) { d.Close(); return -1; }

    double t0 = NowMs();
    for (int r = 0; r < N; ++r)
    {
        d.WriteGo(r);
        for (size_t c = 0; c < 19; ++c) d.WriteDouble(c, 1234.5678);
    }
    d.WriteCommit(); d.FileCommit();
    double ms = NowMs() - t0;
    d.Close();
    return ms;
}

static double RunNumInt(const std::string& dir)
{
    std::string f = dir + "/micro_int.dbf";
    CPDbf d;
    d.SetLastUpdate(26, 12, 4);
    if (d.Create(f, AllNumFields(), FV_FB3) != CIDbf::DBF_SUCC) return -1;
    if (d.PrepareAppend((size_t)N) != CIDbf::DBF_SUCC) { d.Close(); return -1; }

    double t0 = NowMs();
    for (int r = 0; r < N; ++r)
    {
        d.WriteGo(r);
        for (size_t c = 0; c < 19; ++c) d.WriteInt(c, 123456);
    }
    d.WriteCommit(); d.FileCommit();
    double ms = NowMs() - t0;
    d.Close();
    return ms;
}

static void Rep(const char* name, double ms)
{
    printf("%-28s %9.2f ms  %7.2f us/row  %6.3f us/field\n",
           name, ms, ms * 1000.0 / N, ms * 1000.0 / (N * 19));
}

int main(int argc, char** argv)
{
    if (argc < 2) { printf("usage: micro <workdir>\n"); return 2; }
    std::string dir = argv[1];

    printf("== 字段类型成本拆解 (N=%d rows x 19 fields) ==\n\n", N);

    std::vector<double> vs, vn, vi;
    for (int k = 0; k < 3; ++k)
    {
        double a = RunStrCol(dir); if (a < 0) return 1; vs.push_back(a);
        double b = RunNumCol(dir); if (b < 0) return 1; vn.push_back(b);
        double c = RunNumInt(dir); if (c < 0) return 1; vi.push_back(c);
    }
    std::sort(vs.begin(), vs.end());
    std::sort(vn.begin(), vn.end());
    std::sort(vi.begin(), vi.end());
    double ms = vs[1], mn = vn[1], mi = vi[1];

    Rep("19 个 C 字段 (10字节)", ms);
    Rep("19 个 N 字段 (WriteDouble)", mn);
    Rep("19 个 N 字段 (WriteInt)", mi);
    printf("\n  double 相对字符串: %.2fx\n", mn / ms);
    printf("  int    相对字符串: %.2fx\n", mi / ms);
    return 0;
}
