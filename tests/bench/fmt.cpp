// 验证 WriteDouble 的优化空间：sprintf("%*.*f") 到底占多少。
//
// 撮合程序的价格/数量本质是定点数（如 10.125 表示 10元12.5分）。
// 若用整数自己转字符串，能否绕开 sprintf 的浮点转换开销？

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

static std::vector<TDbfField> NumFields()
{
    std::vector<TDbfField> vf;
    char nm[16];
    for (int i = 0; i < 19; ++i)
    {
        PDBF_Format(nm, sizeof(nm), "F%02d", i);
        vf.push_back(MF(nm, 'N', 12, 3));
    }
    return vf;
}

// 定点数转字符串：把 v 乘以 10^dec 取整，再手工拼 "整数.小数"
// 仅支持非负、小数位 0~6，够撮合场景用
static int FixedToStr(char* out, size_t nOut, double v, int dec)
{
    static const long long POW10[] = { 1, 10, 100, 1000, 10000, 100000, 1000000 };
    if (dec < 0) dec = 0;
    if (dec > 6) dec = 6;
    bool neg = (v < 0);
    if (neg) v = -v;
    long long scale = POW10[dec];
    // 四舍五入
    long long iv = (long long)(v * (double)scale + 0.5);

    char tmp[32];
    int n = 0;
    if (iv == 0) tmp[n++] = '0';
    while (iv > 0 && n < (int)sizeof(tmp)) { tmp[n++] = (char)('0' + (int)(iv % 10)); iv /= 10; }
    // tmp 是逆序
    char digits[32];
    for (int i = 0; i < n; ++i) digits[i] = tmp[n - 1 - i];

    // 组装到 out，右对齐填满 nOut
    char body[48];
    int bn = 0;
    if (neg) body[bn++] = '-';
    if (dec == 0)
    {
        for (int i = 0; i < n; ++i) body[bn++] = digits[i];
    }
    else
    {
        int nIntPart = n - dec;
        if (nIntPart <= 0)
        {
            body[bn++] = '0';
            body[bn++] = '.';
            for (int i = 0; i < dec - n; ++i) body[bn++] = '0';
            for (int i = 0; i < n; ++i) body[bn++] = digits[i];
        }
        else
        {
            for (int i = 0; i < nIntPart; ++i) body[bn++] = digits[i];
            body[bn++] = '.';
            for (int i = nIntPart; i < n; ++i) body[bn++] = digits[i];
        }
    }
    body[bn] = '\0';
    if ((size_t)bn >= nOut) return -1;   // 放不下，交给调用方处理

    size_t pad = nOut - (size_t)bn;
    for (size_t i = 0; i < pad; ++i) out[i] = ' ';
    memcpy(out + pad, body, (size_t)bn);
    return (int)nOut;
}

// 模式 A：WriteDouble（内部 sprintf "%*.*f"）
static double RunSprintf(const std::string& dir)
{
    std::string f = dir + "/sp.dbf";
    CPDbf d;
    d.SetLastUpdate(26, 12, 4);
    if (d.Create(f, NumFields(), FV_FB3) != CIDbf::DBF_SUCC) return -1;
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

// 模式 B：自己定点转字符串 + WriteString
static double RunFixed(const std::string& dir)
{
    std::string f = dir + "/fx.dbf";
    CPDbf d;
    d.SetLastUpdate(26, 12, 4);
    if (d.Create(f, NumFields(), FV_FB3) != CIDbf::DBF_SUCC) return -1;
    if (d.PrepareAppend((size_t)N) != CIDbf::DBF_SUCC) { d.Close(); return -1; }

    char buf[32];
    double t0 = NowMs();
    for (int r = 0; r < N; ++r)
    {
        d.WriteGo(r);
        for (size_t c = 0; c < 19; ++c)
        {
            FixedToStr(buf, 12, 1234.5678, 3);
            d.WriteString(c, std::string(buf, 12));
        }
    }
    d.WriteCommit(); d.FileCommit();
    double ms = NowMs() - t0;
    d.Close();
    return ms;
}

// 模式 C：只做格式化，不写盘（隔离 sprintf 成本）
static double RunFormatOnly(int nTimes)
{
    char buf[64];
    volatile size_t sink = 0;
    double t0 = NowMs();
    for (int i = 0; i < nTimes; ++i)
    {
        int n = PDBF_Format(buf, sizeof(buf), "%*.*f", 12, 3, 1234.5678);
        sink += (size_t)n;
    }
    double ms = NowMs() - t0;
    (void)sink;
    return ms;
}

static double RunFixedOnly(int nTimes)
{
    char buf[32];
    volatile size_t sink = 0;
    double t0 = NowMs();
    for (int i = 0; i < nTimes; ++i)
    {
        FixedToStr(buf, 12, 1234.5678, 3);
        sink += (size_t)buf[0];
    }
    double ms = NowMs() - t0;
    (void)sink;
    return ms;
}

static void Rep(const char* name, double ms, long nOps)
{
    printf("%-34s %9.2f ms  %8.3f us/op\n", name, ms, ms * 1000.0 / (double)nOps);
}

int main(int argc, char** argv)
{
    if (argc < 2) { printf("usage: fmt <workdir>\n"); return 2; }
    std::string dir = argv[1];

    printf("== WriteDouble 优化空间验证 (N=%d, 19 字段) ==\n\n", N);

    std::vector<double> vs, vf;
    for (int k = 0; k < 3; ++k)
    {
        double a = RunSprintf(dir); if (a < 0) return 1; vs.push_back(a);
        double b = RunFixed(dir);   if (b < 0) return 1; vf.push_back(b);
    }
    std::sort(vs.begin(), vs.end());
    std::sort(vf.begin(), vf.end());
    double ms = vs[1], mf = vf[1];

    long nField = (long)N * 19;
    Rep("A. WriteDouble (sprintf %*.*f)", ms, nField);
    Rep("B. 定点转字符串 + WriteString", mf, nField);
    printf("     提速: %.2fx\n\n", ms / mf);

    // 纯格式化成本
    std::vector<double> v1, v2;
    for (int k = 0; k < 3; ++k)
    {
        v1.push_back(RunFormatOnly((int)nField));
        v2.push_back(RunFixedOnly((int)nField));
    }
    std::sort(v1.begin(), v1.end());
    std::sort(v2.begin(), v2.end());
    Rep("C. 仅 sprintf \"%*.*f\" (不写盘)", v1[1], nField);
    Rep("D. 仅定点转换 (不写盘)", v2[1], nField);
    printf("     格式化提速: %.2fx\n", v1[1] / v2[1]);
    return 0;
}
