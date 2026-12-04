// FDBF.h (CPDbf) vs FDBFConcurrent.h (CDbfSharedFile) 公平对比
//
// 之前两组数据规模差 50 倍（1 万 vs 50 万行），不可比。
// 本程序在完全相同的数据量下对比两者的读写吞吐。
//
// 用法: cmp_two <workdir> [rows]
//
// 对比项:
//   写入 - batch      FDBF 批量 PrepareAppend(N) vs Concurrent AppendBatch
//   写入 - perrow     FDBF 逐行 PrepareAppend(1) vs Concurrent AppendRow
//   读取 - cache      FDBF Read+ReadGo+ReadString vs Concurrent BatchReader
//
// 说明:
//   - 两者都写同样的 18 字段 / 215 字节。
//   - Concurrent 默认 FLUSH_GROUP_COMMIT，另测 FLUSH_BUFFERED。
//   - FDBF 走 CPDbf；Concurrent 走 CDbfManager 单例。

#include "../../FDBF.h"
#include "../../FDBFConcurrent.h"
#include "demo_schema.h"

#include <cstdio>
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

static inline void FillRowBuilder(CDbfRowBuilder& rb, int i)
{
    char sz[64];
    rb.Reset();
    rb.SetInt(COL_ID, i);
    rb.SetString(COL_BIZDATE, "20261204");
    rb.SetString(COL_BIZTIME, "09300000");
    PDBF_Format(sz, sizeof(sz), "C%06d", ((i % 999999) + 1));
    rb.SetString(COL_CODE, sz);
    PDBF_Format(sz, sizeof(sz), "ITEM-%04d", i % 10000);
    rb.SetString(COL_NAME, sz);
    rb.SetString(COL_TYPE, "B");
    rb.SetDouble(COL_AMOUNT, 1234.56 + (i % 100) * 0.01);
    rb.SetDouble(COL_PRICE, 10.125 + (i % 50) * 0.001);
    rb.SetInt(COL_QTY, 100 + i % 900);
    rb.SetDouble(COL_BALANCE, 98765.43 - (i % 1000) * 0.1);
    rb.SetString(COL_ACCOUNT, "A123456789012345");
    rb.SetString(COL_BRANCH, "888888");
    rb.SetString(COL_OPERATOR, "13800000000");
    rb.SetString(COL_STATUS, "0");
    rb.SetString(COL_FLAG, (i % 2) ? "T" : "F");
    rb.SetInt(COL_SEQ, i);
    rb.SetString(COL_EXT1, "");
    rb.SetString(COL_NOTE, "");
}

// ---------------------------------------------------------------------------
// 写入：FDBF 批量
// ---------------------------------------------------------------------------
static double RunFdbfWriteBatch(const std::string& dir, int N)
{
    std::string f = dir + "/two_fdbf_b.dbf";
    remove(f.c_str());
    double best = 1e30;
    for (int rep = 0; rep < 3; ++rep)
    {
        CPDbf d;
        d.SetLastUpdate(26, 12, 4);
        if (d.Create(f, DemoFields(), FV_FB3) != CIDbf::DBF_SUCC) return -1;

        double t0 = NowMs();
        if (d.PrepareAppend((size_t)N) != CIDbf::DBF_SUCC) { d.Close(); return -1; }
        for (int r = 0; r < N; ++r) DemoWriteRow(d, r, r);
        if (d.WriteCommit() != CIDbf::DBF_SUCC) { d.Close(); return -1; }
        d.FileCommit();
        double ms = NowMs() - t0;
        d.Close();
        if (ms < best) best = ms;
    }
    return best;
}

// 写入：FDBF 逐行
static double RunFdbfWritePerRow(const std::string& dir, int N)
{
    std::string f = dir + "/two_fdbf_p.dbf";
    remove(f.c_str());
    double best = 1e30;
    for (int rep = 0; rep < 3; ++rep)
    {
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
        d.FileCommit();
        double ms = NowMs() - t0;
        d.Close();
        if (ms < best) best = ms;
    }
    return best;
}

// 写入：Concurrent 批量（AppendBatch）
static double RunConcWriteBatch(const std::string& dir, int N, EDbfFlushMode mode, const char* tag)
{
    char fn[256];
    PDBF_Format(fn, sizeof(fn), "%s/two_conc_%s.dbf", dir.c_str(), tag);
    remove(fn);

    double best = 1e30;
    for (int rep = 0; rep < 3; ++rep)
    {
        SDbfOptions opts;
        opts.eFlushMode = mode;
        opts.nFlushThresholdBytes = 256 * 1024;
        opts.nFlushThresholdOps = 4096;

        std::shared_ptr<CDbfSharedFile> sf =
            CDbfManager::Instance().Create(fn, DemoFields(), FV_FB3, opts);
        sf->SetLastUpdate(26, 12, 4);

        // 先构造一个满批（N 行），再一次性 AppendBatch
        CDbfBatchBuilder bb(sf->Schema());
        bb.Reserve((size_t)N);
        for (int r = 0; r < N; ++r)
        {
            bb.Go((size_t)r);
            bb.SetInt(COL_ID, r);
            bb.SetString(COL_BIZDATE, "20261204");
            bb.SetString(COL_BIZTIME, "09300000");
            char sz[64];
            PDBF_Format(sz, sizeof(sz), "C%06d", ((r % 999999) + 1));
            bb.SetString(COL_CODE, sz);
            PDBF_Format(sz, sizeof(sz), "ITEM-%04d", r % 10000);
            bb.SetString(COL_NAME, sz);
            bb.SetString(COL_TYPE, "B");
            bb.SetDouble(COL_AMOUNT, 1234.56 + (r % 100) * 0.01);
            bb.SetDouble(COL_PRICE, 10.125 + (r % 50) * 0.001);
            bb.SetInt(COL_QTY, 100 + r % 900);
            bb.SetDouble(COL_BALANCE, 98765.43 - (r % 1000) * 0.1);
            bb.SetString(COL_ACCOUNT, "A123456789012345");
            bb.SetString(COL_BRANCH, "888888");
            bb.SetString(COL_OPERATOR, "13800000000");
            bb.SetString(COL_STATUS, "0");
            bb.SetString(COL_FLAG, (r % 2) ? "T" : "F");
            bb.SetInt(COL_SEQ, r);
            bb.SetString(COL_EXT1, "");
            bb.SetString(COL_NOTE, "");
        }

        double t0 = NowMs();
        int rc = sf->AppendBatch(bb);
        sf->Flush();
        double ms = NowMs() - t0;
        CDbfManager::Instance().Close(fn);
        if (rc != CIDbf::DBF_SUCC) return -1;
        if (ms < best) best = ms;
    }
    return best;
}

// 写入：Concurrent 逐行（AppendRow）
static double RunConcWritePerRow(const std::string& dir, int N, EDbfFlushMode mode, const char* tag)
{
    char fn[256];
    PDBF_Format(fn, sizeof(fn), "%s/two_conc_p_%s.dbf", dir.c_str(), tag);
    remove(fn);

    double best = 1e30;
    for (int rep = 0; rep < 3; ++rep)
    {
        SDbfOptions opts;
        opts.eFlushMode = mode;
        opts.nFlushThresholdBytes = 256 * 1024;
        opts.nFlushThresholdOps = 4096;

        std::shared_ptr<CDbfSharedFile> sf =
            CDbfManager::Instance().Create(fn, DemoFields(), FV_FB3, opts);
        sf->SetLastUpdate(26, 12, 4);

        CDbfRowBuilder rb(sf->Schema());
        double t0 = NowMs();
        for (int r = 0; r < N; ++r)
        {
            FillRowBuilder(rb, r);
            if (sf->AppendRow(rb) != CIDbf::DBF_SUCC) { CDbfManager::Instance().Close(fn); return -1; }
        }
        sf->Flush();
        double ms = NowMs() - t0;
        CDbfManager::Instance().Close(fn);
        if (ms < best) best = ms;
    }
    return best;
}

// ---------------------------------------------------------------------------
// 读取
// ---------------------------------------------------------------------------
static bool BuildReadFile(const std::string& f, int N)
{
    remove(f.c_str());
    CPDbf d;
    d.SetLastUpdate(26, 12, 4);
    if (d.Create(f, DemoFields(), FV_FB3) != CIDbf::DBF_SUCC) return false;
    if (d.PrepareAppend((size_t)N) != CIDbf::DBF_SUCC) { d.Close(); return false; }
    for (int r = 0; r < N; ++r) DemoWriteRow(d, r, r);
    d.WriteCommit();
    d.FileCommit();
    d.Close();
    return true;
}

static double RunFdbfRead(const std::string& dir, int N)
{
    std::string f = dir + "/two_read.dbf";
    if (!BuildReadFile(f, N)) return -1;

    double best = 1e30;
    for (int rep = 0; rep < 3; ++rep)
    {
        CPDbf d;
        if (d.Open(f, true) != CIDbf::DBF_SUCC) return -1;
        const size_t nField = d.GetFieldNum();
        const int BATCH = 10000;
        std::string s;
        volatile size_t sink = 0;

        double t0 = NowMs();
        for (int base = 0; base < N; base += BATCH)
        {
            int cnt = (N - base < BATCH) ? (N - base) : BATCH;
            if (d.Read(base, cnt) != CIDbf::DBF_SUCC) { d.Close(); return -1; }
            for (int i = 0; i < cnt; ++i)
            {
                d.ReadGo(i);
                for (size_t c = 0; c < nField; ++c)
                {
                    d.ReadString(c, s);
                    sink += s.size();
                }
            }
        }
        double ms = NowMs() - t0;
        d.Close();
        (void)sink;
        if (ms < best) best = ms;
    }
    return best;
}

static double RunConcRead(const std::string& dir, int N)
{
    std::string f = dir + "/two_read.dbf";
    if (!BuildReadFile(f, N)) return -1;

    double best = 1e30;
    for (int rep = 0; rep < 3; ++rep)
    {
        SDbfOptions opts;
        opts.eFlushMode = FLUSH_GROUP_COMMIT;
        opts.eCacheMode = CACHE_FULL;
        std::shared_ptr<CDbfSharedFile> sf = CDbfManager::Instance().Open(f, opts);
        if (!sf) return -1;

        CDbfBatchReader rd;
        std::shared_ptr<const CDbfSchema> schema = sf->Schema();
        const size_t nField = schema->FieldCount();
        const size_t BATCH = 10000;
        std::string s;
        volatile size_t sink = 0;

        double t0 = NowMs();
        for (size_t base = 0; base < (size_t)N; base += BATCH)
        {
            size_t cnt = ((size_t)N - base < BATCH) ? ((size_t)N - base) : BATCH;
            rd.Prepare(schema, base, cnt);
            for (size_t i = 0; i < cnt; ++i)
            {
                CDbfRowView row = rd.Row(i);
                for (size_t c = 0; c < nField; ++c)
                {
                    row.GetString(c, s);
                    sink += s.size();
                }
            }
        }
        double ms = NowMs() - t0;
        CDbfManager::Instance().Close(f);
        (void)sink;
        if (ms < best) best = ms;
    }
    return best;
}

static void Rep(const char* name, int N, double ms)
{
    if (ms < 0) { printf("  %-34s FAILED\n", name); return; }
    printf("  %-34s %8.2f ms  %8.3f us/行  %10.0f 行/秒\n",
           name, ms, ms * 1000.0 / N, N * 1000.0 / ms);
}

int main(int argc, char** argv)
{
    if (argc < 2) { printf("usage: cmp_two <workdir> [rows]\n"); return 2; }
    std::string dir = argv[1];
    int N = (argc > 2) ? atoi(argv[2]) : 50000;

    printf("== FDBF.h (CPDbf) vs FDBFConcurrent.h (CDbfSharedFile) ==\n");
    printf("   同样 %d 行 x 18 字段 / 215 字节，单线程，取 3 轮最快\n\n", N);

    printf("--- 写入 ---\n");
    Rep("FDBF 批量 PrepareAppend", N, RunFdbfWriteBatch(dir, N));
    Rep("FDBF 逐行 PrepareAppend(1)", N, RunFdbfWritePerRow(dir, N));
    Rep("Concurrent AppendBatch+COMMIT", N, RunConcWriteBatch(dir, N, FLUSH_GROUP_COMMIT, "gc"));
    Rep("Concurrent AppendRow+COMMIT", N, RunConcWritePerRow(dir, N, FLUSH_GROUP_COMMIT, "gc"));
    Rep("Concurrent AppendRow+BUFFERED", N, RunConcWritePerRow(dir, N, FLUSH_BUFFERED, "buf"));

    printf("\n--- 读取 ---\n");
    Rep("FDBF Read+ReadGo+ReadString", N, RunFdbfRead(dir, N));
    Rep("Concurrent BatchReader+RowView", N, RunConcRead(dir, N));
    return 0;
}
