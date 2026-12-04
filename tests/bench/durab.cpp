// 真落盘代价对照：fflush 只进 OS 页缓存，fsync/F_FULLFLUSH 才真正落盘。
//
// 用法: durab <workdir>
//
// 对比同一操作序列在三种保障级别下的代价：
//   cache   : 只 fflush（进页缓存，进程崩溃不丢，断电会丢）
//   fsync   : 每次 fwrite 后 fsync
//   batch   : 攒 N 笔后一次 fsync

#include "../../FDBF.h"
#include "demo_schema.h"

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>
#include <algorithm>

#ifdef _WIN32
#include <windows.h>
#include <io.h>
static double NowMs()
{
    static LARGE_INTEGER freq;
    static bool bInit = false;
    if (!bInit) { QueryPerformanceFrequency(&freq); bInit = true; }
    LARGE_INTEGER c;
    QueryPerformanceCounter(&c);
    return (double)c.QuadPart * 1000.0 / (double)freq.QuadPart;
}
static void SyncFile(FILE* p)
{
    fflush(p);
    intptr_t h = _get_osfhandle(_fileno(p));
    if (h != -1) FlushFileBuffers((HANDLE)h);
}
#else
#include <time.h>
#include <unistd.h>
static double NowMs()
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1.0e6;
}
static void SyncFile(FILE* p)
{
    fflush(p);
    fsync(fileno(p));
}
#endif

static TDbfField MF(const char* n, unsigned char t, unsigned char l, unsigned char p = 0)
{
    TDbfField f;
    size_t k = strlen(n);
    if (k > sizeof(f.szName) - 1) k = sizeof(f.szName) - 1;
    memcpy(f.szName, n, k);
    f.cType = t; f.cLength = l; f.cPrecisionLength = p;
    return f;
}

// 建一个 nRows 行的演示表；返回 STATUS 字段的字节偏移
static bool Build(const std::string& f, int nRows, long& statOff, long& headerLen, long& recLen)
{
    CPDbf d;
    d.SetLastUpdate(26, 12, 4);
    if (d.Create(f, DemoFields(), FV_FB3) != CIDbf::DBF_SUCC) return false;
    if (d.PrepareAppend((size_t)nRows) != CIDbf::DBF_SUCC) return false;
    for (int r = 0; r < nRows; ++r) DemoWriteRow(d, r, r);
    d.WriteCommit();
    d.FileCommit();
    d.Close();

    // 从文件头读出 header/record 长度，并算出 STATUS 字段偏移
    FILE* p = fopen(f.c_str(), "rb");
    if (!p) return false;
    unsigned char h[32];
    if (fread(h, 1, 32, p) != 32) { fclose(p); return false; }
    headerLen = (long)h[8] | ((long)h[9] << 8);
    recLen = (long)h[10] | ((long)h[11] << 8);
    // 找 STATUS 描述符
    long off = 0;
    long pos = 32;
    bool found = false;
    while (true)
    {
        unsigned char fd[32];
        if (fseek(p, pos, SEEK_SET) != 0) break;
        if (fread(fd, 1, 32, p) != 32) break;
        if (fd[0] == 0x0D) break;
        if (strncmp((const char*)fd, "STATUS", 6) == 0) { found = true; break; }
        off += fd[16];
        pos += 32;
    }
    fclose(p);
    if (!found) return false;
    statOff = off + 1;   // +1 跳过删除标志字节
    return true;
}

// 在已建好的表上做 nOps 次「定位 + 写 1 字节」，按策略决定是否 sync
static double Run(const std::string& f, int nOps, int mode, int batchN)
{
    long statOff = 0, headerLen = 0, recLen = 0;
    if (!Build(f, nOps, statOff, headerLen, recLen)) { printf("  build failed\n"); return -1; }

    FILE* p = fopen(f.c_str(), "rb+");
    if (!p) { printf("  fopen failed\n"); return -1; }

    const char one = '1';
    int nPending = 0;
    double t0 = NowMs();
    for (int r = 0; r < nOps; ++r)
    {
        fseek(p, headerLen + (long)r * recLen + statOff, SEEK_SET);
        fwrite(&one, 1, 1, p);

        if (mode == 0)          // cache: 只 fflush
        {
            fflush(p);
        }
        else if (mode == 1)     // fsync: 每次都真落盘
        {
            SyncFile(p);
        }
        else                    // batch: 攒 batchN 笔一次
        {
            if (++nPending >= batchN) { SyncFile(p); nPending = 0; }
        }
    }
    if (mode == 2 && nPending > 0) SyncFile(p);
    double ms = NowMs() - t0;
    fclose(p);
    return ms;
}

static void Rep(const char* name, int nOps, double ms)
{
    if (ms < 0) { printf("%-18s FAILED\n", name); return; }
    printf("%-18s ops=%-7d %9.2f ms  %11.0f ops/s  %9.2f us/op\n",
           name, nOps, ms, nOps * 1000.0 / ms, ms * 1000.0 / nOps);
}

int main(int argc, char** argv)
{
    if (argc < 2) { printf("usage: durab <workdir>\n"); return 2; }
    std::string dir = argv[1];
    const int N = 2000;

    printf("== durability cost (same ops, different sync strategy) ==\n");
    printf("   table: NQWT 21 fields / 231 bytes per row, ops=%d\n\n", N);

    // 各跑 3 次取中位
    for (int m = 0; m < 3; ++m)
    {
        std::vector<double> v;
        for (int k = 0; k < 3; ++k)
        {
            char buf[64];
            if (m == 0) PDBF_Format(buf, sizeof(buf), "%s/durab_cache.dbf", dir.c_str());
            else if (m == 1) PDBF_Format(buf, sizeof(buf), "%s/durab_fsync.dbf", dir.c_str());
            else PDBF_Format(buf, sizeof(buf), "%s/durab_batch.dbf", dir.c_str());
            double ms = Run(buf, N, m, 100);
            if (ms < 0) return 1;
            v.push_back(ms);
        }
        std::sort(v.begin(), v.end());
        if (m == 0) Rep("cache (fflush)", N, v[1]);
        else if (m == 1) Rep("fsync (每笔)", N, v[1]);
        else Rep("fsync (攒100笔)", N, v[1]);
    }
    return 0;
}
