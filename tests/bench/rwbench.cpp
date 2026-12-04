// FDBF.h 本地读写性能基准（只测头文件本身，不涉及任何工程业务）
//
// 表结构用真实 DBF 的字段集：
//   演示表: 18 字段 / 215 字节每行
//   NQWT: 21 字段 / 231 字节每行
//
// 用法:
//   rwbench <workdir>
//
// 覆盖:
//   写入 - append-batch   一次 PrepareAppend(N) + N 行 + WriteCommit
//   写入 - append-perrow  每行 PrepareAppend(1) + 写 + WriteCommit（文件常开）
//   写入 - append-commit  批量 + FileCommit（写文件尾 0x1A）
//   写入 - update-field   原地改写已有行的单字段（WriteField(nRecNo,nCol)）
//   读取 - read-cache     Read(nRecNo,nRecNum) + ReadGo + ReadString(nCol)   ← 最常用
//   读取 - read-cache-num 同上但用 ReadInt/ReadDouble（含数值解析）
//   读取 - read-direct    ReadString(nRecNo, name) 逐字段直接读文件
//   读取 - read-mmap      Open(...,true,true) + 缓存读
//   读取 - read-name      ReadString(name) 按字段名（含 FindField 开销）

#include "../../FDBF.h"
#include "demo_schema.h"

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>
#include <algorithm>

// ---------------------------------------------------------------------------
// 计时
// ---------------------------------------------------------------------------
#ifdef _WIN32
#include <windows.h>
static double NowMs()
{
    static LARGE_INTEGER freq;
    static bool bInit = false;
    if (!bInit) { QueryPerformanceFrequency(&freq); bInit = true; }
    LARGE_INTEGER c;
    QueryPerformanceCounter(&c);
    return (double)c.QuadPart * 1000.0 / (double)freq.QuadPart;
}
#else
#include <time.h>
static double NowMs()
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1.0e6;
}
#endif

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

// 演示表：18 字段 / 215 字节
// 写一行（按列号，排除 FindField 影响）
// ---------------------------------------------------------------------------
// 写入场景
// ---------------------------------------------------------------------------
static double RunAppendBatch(const std::string& dir, int N)
{
    std::string f = dir + "/w_batch.dbf";
    CPDbf d;
    d.SetLastUpdate(26, 12, 4);
    if (d.Create(f, DemoFields(), FV_FB3) != CIDbf::DBF_SUCC) return -1;
    if (d.PrepareAppend((size_t)N) != CIDbf::DBF_SUCC) { d.Close(); return -1; }

    double t0 = NowMs();
    for (int r = 0; r < N; ++r) DemoWriteRow(d, r, r);
    int rc = d.WriteCommit();
    double ms = NowMs() - t0;
    d.Close();
    return (rc == CIDbf::DBF_SUCC) ? ms : -1;
}

static double RunAppendPerRow(const std::string& dir, int N)
{
    std::string f = dir + "/w_perrow.dbf";
    CPDbf d;
    d.SetLastUpdate(26, 12, 4);
    if (d.Create(f, DemoFields(), FV_FB3) != CIDbf::DBF_SUCC) return -1;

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

static double RunAppendCommit(const std::string& dir, int N)
{
    std::string f = dir + "/w_commit.dbf";
    CPDbf d;
    d.SetLastUpdate(26, 12, 4);
    if (d.Create(f, DemoFields(), FV_FB3) != CIDbf::DBF_SUCC) return -1;
    if (d.PrepareAppend((size_t)N) != CIDbf::DBF_SUCC) { d.Close(); return -1; }

    double t0 = NowMs();
    for (int r = 0; r < N; ++r) DemoWriteRow(d, r, r);
    int rc1 = d.WriteCommit();
    int rc2 = d.FileCommit();
    double ms = NowMs() - t0;
    d.Close();
    return (rc1 == CIDbf::DBF_SUCC && rc2 == CIDbf::DBF_SUCC) ? ms : -1;
}

// 原地改写已有行的一个字段（模拟状态更新）
static double RunUpdateField(const std::string& dir, int N)
{
    std::string f = dir + "/w_update.dbf";
    {
        CPDbf d;
        d.SetLastUpdate(26, 12, 4);
        if (d.Create(f, DemoFields(), FV_FB3) != CIDbf::DBF_SUCC) return -1;
        if (d.PrepareAppend((size_t)N) != CIDbf::DBF_SUCC) { d.Close(); return -1; }
        for (int r = 0; r < N; ++r) DemoWriteRow(d, r, r);
        d.WriteCommit();
        d.FileCommit();
        d.Close();
    }

    CPDbf d;
    if (d.Open(f, false) != CIDbf::DBF_SUCC) return -1;
    // ID 是第 0 列

    double t0 = NowMs();
    for (int r = 0; r < N; ++r)
    {
        if (d.WriteField((size_t)r, COL_CODE, "UPDATED!") != CIDbf::DBF_SUCC) { d.Close(); return -1; }
    }
    double ms = NowMs() - t0;
    d.Close();
    return ms;
}

// ---------------------------------------------------------------------------
// 读取场景
// ---------------------------------------------------------------------------
// 建一个 N 行的表供读取测试
static bool BuildData(const std::string& f, int N)
{
    CPDbf d;
    d.SetLastUpdate(26, 12, 4);
    if (d.Create(f, DemoFields(), FV_FB3) != CIDbf::DBF_SUCC) return false;
    if (d.PrepareAppend((size_t)N) != CIDbf::DBF_SUCC) { d.Close(); return false; }
    for (int r = 0; r < N; ++r) DemoWriteRow(d, r, r);
    if (d.WriteCommit() != CIDbf::DBF_SUCC) { d.Close(); return false; }
    if (d.FileCommit() != CIDbf::DBF_SUCC) { d.Close(); return false; }
    d.Close();
    return true;
}

// 缓存读：分批 Read + ReadGo + ReadString(nCol)，遍历全部字段
static double RunReadCache(const std::string& dir, int N, bool bMmap)
{
    std::string f = dir + "/r_data.dbf";
    if (!BuildData(f, N)) return -1;

    CPDbf d;
    if (bMmap)
    {
        if (d.Open(f, true, true) != CIDbf::DBF_SUCC) return -1;
    }
    else
    {
        if (d.Open(f, true) != CIDbf::DBF_SUCC) return -1;
    }

    const int BATCH = 10000;
    std::string s;
    double t0 = NowMs();
    for (int base = 0; base < N; base += BATCH)
    {
        int cnt = MMin(BATCH, N - base);
        if (d.Read(base, cnt) != CIDbf::DBF_SUCC) { d.Close(); return -1; }
        for (int i = 0; i < cnt; ++i)
        {
            if (d.ReadGo(i) != CIDbf::DBF_SUCC) { d.Close(); return -1; }
            for (size_t c = 0; c < COL_COUNT; ++c)
            {
                if (d.ReadString(c, s) != CIDbf::DBF_SUCC) { d.Close(); return -1; }
            }
        }
    }
    double ms = NowMs() - t0;
    d.Close();
    return ms;
}

// 缓存读 + 数值解析
static double RunReadCacheNum(const std::string& dir, int N)
{
    std::string f = dir + "/r_data.dbf";
    if (!BuildData(f, N)) return -1;

    CPDbf d;
    if (d.Open(f, true) != CIDbf::DBF_SUCC) return -1;

    const int BATCH = 10000;
    long long sink = 0;
    double t0 = NowMs();
    for (int base = 0; base < N; base += BATCH)
    {
        int cnt = MMin(BATCH, N - base);
        if (d.Read(base, cnt) != CIDbf::DBF_SUCC) { d.Close(); return -1; }
        for (int i = 0; i < cnt; ++i)
        {
            d.ReadGo(i);
            int a = 0; double b = 0.0;
            d.ReadInt(COL_QTY, a);  sink += a;
            d.ReadDouble(COL_PRICE, b); sink += (long long)(b * 1000);
            d.ReadInt(COL_SEQ, a);  sink += a;
            d.ReadDouble(COL_AMOUNT, b); sink += (long long)b;
            d.ReadDouble(COL_BALANCE, b); sink += (long long)b;
        }
    }
    double ms = NowMs() - t0;
    d.Close();
    (void)sink;
    return ms;
}

// 直接读：ReadString(nRecNo, name) 每字段一次 fseek+fread
static double RunReadDirect(const std::string& dir, int N)
{
    std::string f = dir + "/r_data.dbf";
    if (!BuildData(f, N)) return -1;

    CPDbf d;
    if (d.Open(f, true) != CIDbf::DBF_SUCC) return -1;

    static const char* names[19] = {
        "ID","BIZDATE","BIZTIME","CODE","NAME","TYPE","AMOUNT",
        "PRICE","QTY","BALANCE","ACCOUNT","BRANCH","OPERATOR",
        "STATUS","FLAG","SEQ","EXT1","NOTE" };
    std::string s;
    double t0 = NowMs();
    for (int r = 0; r < N; ++r)
    {
        for (int c = 0; c < COL_COUNT; ++c)
        {
            s = d.ReadString((size_t)r, names[c]);
        }
    }
    double ms = NowMs() - t0;
    d.Close();
    return ms;
}

// 按字段名读（含 FindField）
static double RunReadByName(const std::string& dir, int N)
{
    std::string f = dir + "/r_data.dbf";
    if (!BuildData(f, N)) return -1;

    CPDbf d;
    if (d.Open(f, true) != CIDbf::DBF_SUCC) return -1;

    const int BATCH = 10000;
    static const char* names[19] = {
        "ID","BIZDATE","BIZTIME","CODE","NAME","TYPE","AMOUNT",
        "PRICE","QTY","BALANCE","ACCOUNT","BRANCH","OPERATOR",
        "STATUS","FLAG","SEQ","EXT1","NOTE" };
    std::string s;
    double t0 = NowMs();
    for (int base = 0; base < N; base += BATCH)
    {
        int cnt = MMin(BATCH, N - base);
        if (d.Read(base, cnt) != CIDbf::DBF_SUCC) { d.Close(); return -1; }
        for (int i = 0; i < cnt; ++i)
        {
            d.ReadGo(i);
            for (int c = 0; c < COL_COUNT; ++c) d.ReadString(names[c], s);
        }
    }
    double ms = NowMs() - t0;
    d.Close();
    return ms;
}

// ---------------------------------------------------------------------------
// 给带 bool 参数的版本加默认值，使其可匹配 StrFn
static double RunReadCacheFile(const std::string& dir, int N)
{
    return RunReadCache(dir, N, false);
}

typedef double (*StrFn)(const std::string&, int);

static double Med(StrFn fn, const std::string& dir, int N, int rounds)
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

static void Rep(const char* name, int N, double ms, int fieldsPerRow)
{
    if (ms < 0) { printf("  %-22s FAILED\n", name); return; }
    double ops = (double)N * fieldsPerRow;
    printf("  %-22s %9.2f ms  %8.2f us/行  %7.3f us/字段  %10.0f 行/秒\n",
           name, ms, ms * 1000.0 / N, ms * 1000.0 / ops, N * 1000.0 / ms);
}

int main(int argc, char** argv)
{
    if (argc < 2) { printf("usage: rwbench <workdir>\n"); return 2; }
    std::string dir = argv[1];

    const int N = 500000;   // 50 万行 = 约 95MB
    const int R = 3;

    printf("== FDBF.h 本地读写性能 ==\n");
    printf("   表: 18 字段 / 215 字节每行  行数: %d (约 %.0f MB)\n",
           N, N * 215.0 / (1024.0 * 1024.0));
    printf("   环境: 本地磁盘, 单线程, -O2, 中位数(%d 轮)\n\n", R);

    printf("--- 写入 ---\n");
    Rep("append-batch",   N, Med(RunAppendBatch,   dir, N, R), COL_COUNT);
    Rep("append-perrow",  N, Med(RunAppendPerRow,  dir, N, R), COL_COUNT);
    Rep("append+FileCommit", N, Med(RunAppendCommit, dir, N, R), COL_COUNT);
    Rep("update-field",   N, Med(RunUpdateField,   dir, N, R), 1);

    printf("\n--- 读取 ---\n");
    Rep("read-cache (nCol)",   N, Med(RunReadCacheFile, dir, N, R), COL_COUNT);
    Rep("read-cache (num)",    N, Med(RunReadCacheNum,  dir, N, R), 6);
    Rep("read-name (FindField)", N, Med(RunReadByName,  dir, N, R), COL_COUNT);
    Rep("read-direct",         N, Med(RunReadDirect,    dir, N, R), COL_COUNT);

    {
        // mmap 读单独跑（需要额外的 bool 参数，用包装）
        std::vector<double> v;
        for (int i = 0; i < R; ++i)
        {
            double x = RunReadCache(dir, N, true);
            if (x < 0) { printf("  %-22s FAILED\n", "read-mmap"); return 0; }
            v.push_back(x);
        }
        std::sort(v.begin(), v.end());
        Rep("read-mmap", N, v[v.size() / 2], COL_COUNT);
    }
    return 0;
}
