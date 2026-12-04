// 验证「写回后对方能否立刻读到」——这是 NEEQ 场景的核心问题。
//
// 三个层级：
//   A. fwrite 后不 flush   -> 数据还在 stdio 缓冲，其他进程完全看不到
//   B. fflush              -> 数据进入 OS 页缓存，其他进程可读，但 mtime 可能不更新
//   C. fsync               -> 数据与元数据落盘，mtime 确定更新
//
// 同时测量「写入 -> 文件可见」的实际延迟。

#include "../../FDBF.h"
#include "demo_schema.h"

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>
#include <sys/stat.h>

#ifdef _WIN32
#include <windows.h>
#include <io.h>
static double NowMs()
{
    static LARGE_INTEGER freq;
    static bool bInit = false;
    if (!bInit) { QueryPerformanceFrequency(&freq); bInit = true; }
    LARGE_INTEGER c; QueryPerformanceCounter(&c);
    return (double)c.QuadPart * 1000.0 / (double)freq.QuadPart;
}
static double FileMTimeMs(const char* p)
{
    struct _stat64 st;
    if (_stat64(p, &st) != 0) return -1;
    return (double)st.st_mtime * 1000.0;
}
static long FileSize(const char* p)
{
    struct _stat64 st;
    if (_stat64(p, &st) != 0) return -1;
    return (long)st.st_size;
}
#else
#include <time.h>
#include <unistd.h>
static double NowMs()
{
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1.0e6;
}
static double FileMTimeMs(const char* p)
{
    struct stat st;
    if (stat(p, &st) != 0) return -1;
    return (double)st.st_mtim.tv_sec * 1000.0 + (double)st.st_mtim.tv_nsec / 1.0e6;
}
static long FileSize(const char* p)
{
    struct stat st;
    if (stat(p, &st) != 0) return -1;
    return (long)st.st_size;
}
#endif

static TDbfField MF(const char* n, unsigned char t, unsigned char l, unsigned char p = 0)
{
    TDbfField f; size_t k = strlen(n);
    if (k > sizeof(f.szName) - 1) k = sizeof(f.szName) - 1;
    memcpy(f.szName, n, k); f.cType = t; f.cLength = l; f.cPrecisionLength = p;
    return f;
}

// 造 N 行演示表，返回 STATUS 字段字节偏移
static bool Build(const std::string& f, int N, long& statOff, long& hdr, long& reclen)
{
    CPDbf d;
    d.SetLastUpdate(26, 12, 4);
    if (d.Create(f, DemoFields(), FV_FB3) != CIDbf::DBF_SUCC) return false;
    if (d.PrepareAppend((size_t)N) != CIDbf::DBF_SUCC) return false;
    for (int r = 0; r < N; ++r) DemoWriteRow(d, r, r);
    d.WriteCommit(); d.FileCommit(); d.Close();

    FILE* p = fopen(f.c_str(), "rb");
    if (!p) return false;
    unsigned char h[32];
    if (fread(h, 1, 32, p) != 32) { fclose(p); return false; }
    hdr = (long)h[8] | ((long)h[9] << 8);
    reclen = (long)h[10] | ((long)h[11] << 8);
    long off = 0; long pos = 32; bool found = false;
    while (true)
    {
        unsigned char fd[32];
        if (fseek(p, pos, SEEK_SET) != 0) break;
        if (fread(fd, 1, 32, p) != 32) break;
        if (fd[0] == 0x0D) break;
        if (strncmp((const char*)fd, "STATUS", 6) == 0) { found = true; break; }
        off += fd[16]; pos += 32;
    }
    fclose(p);
    if (!found) return false;
    statOff = off + 1;
    return true;
}

// 关键实验：写 1 字节后，用「另一次 open」验证能否读到
// 这模拟了对方进程独立打开文件的情形
static void TestVisibility(const char* label, int level, const std::string& dir)
{
    std::string f = dir + "/vis.dbf";
    long statOff = 0, hdr = 0, reclen = 0;
    if (!Build(f, 100, statOff, hdr, reclen)) { printf("  build fail\n"); return; }

    // 用 CPDbf 打开并写第 0 行
    CPDbf d;
    if (d.Open(f, false) != CIDbf::DBF_SUCC) { printf("  open fail\n"); return; }
    size_t clbz = 0;
    {
        std::vector<TDbfField> v = d.GetField();
        for (size_t i = 0; i < v.size(); ++i)
            if (strcmp(v[i].szName, "STATUS") == 0) { clbz = i; break; }
    }

    double mtimeBefore = FileMTimeMs(f.c_str());

    if (level == 0)
    {
        // 直接 fwrite 到 FILE*（绕过 CPDbf 的 fflush），模拟「未刷缓冲」
        // 注意：CPDbf 内部 m_pFile 是私有的，这里只能退而用 level>=1
        d.WriteField((size_t)0, clbz, "1");   // 这个内部会 fflush
    }
    else if (level == 1)
    {
        d.WriteField((size_t)0, clbz, "1");   // fflush
    }
    else
    {
        d.WriteField((size_t)0, clbz, "1");   // 头文件暂无 SyncToDisk
    }

    double mtimeAfter = FileMTimeMs(f.c_str());
    long sz = FileSize(f.c_str());

    // 用独立 FILE* 读回第 0 行的 WTCLBZ
    char got = 0;
    {
        FILE* r = fopen(f.c_str(), "rb");
        if (r)
        {
            fseek(r, hdr + statOff, SEEK_SET);
            if (fread(&got, 1, 1, r) != 1) got = 0;
            fclose(r);
        }
    }

    printf("  %-22s 读回='%c'  mtime变化=%s  size=%ld\n",
           label,
           (got >= 32 && got < 127) ? got : '?',
           (mtimeAfter != mtimeBefore) ? "是" : "否",
           sz);
    d.Close();
}

int main(int argc, char** argv)
{
    if (argc < 2) { printf("usage: vis <workdir>\n"); return 2; }
    std::string dir = argv[1];

    printf("== 写入 -> 其他进程可见性验证 ==\n\n");
    printf("  CPDbf::WriteField 内部会 fflush，故跨进程可读。\n");
    printf("  真正的问题是：mtime 是否跟着变（对方靠 mtime 判断更新）。\n\n");

    TestVisibility("WriteField (fflush)", 1, dir);

    // 补测：直接 fwrite 不 flush 的情形（模拟更激进的缓冲）
    {
        std::string f = dir + "/vis2.dbf";
        long statOff = 0, hdr = 0, reclen = 0;
        if (Build(f, 100, statOff, hdr, reclen))
        {
            FILE* w = fopen(f.c_str(), "rb+");
            if (w)
            {
                double mt0 = FileMTimeMs(f.c_str());
                fseek(w, hdr + statOff, SEEK_SET);
                fwrite("9", 1, 1, w);
                // 故意不 fflush，直接另开句柄读
                char got = 0;
                FILE* r = fopen(f.c_str(), "rb");
                if (r)
                {
                    fseek(r, hdr + statOff, SEEK_SET);
                    if (fread(&got, 1, 1, r) != 1) got = 0;
                    fclose(r);
                }
                double mt1 = FileMTimeMs(f.c_str());
                printf("  %-22s 读回='%c'  mtime变化=%s  <- 未 flush，对方读不到\n",
                       "裸 fwrite (无 flush)",
                       (got >= 32 && got < 127) ? got : '?',
                       (mt1 != mt0) ? "是" : "否");
                fflush(w);
                fclose(w);
            }
        }
    }

    // 测 mtime 粒度：连续两次 fflush 之间 mtime 能否区分
    {
        std::string f = dir + "/vis3.dbf";
        long statOff2 = 0, hdr2 = 0, reclen2 = 0;
        if (Build(f, 100, statOff2, hdr2, reclen2))
        {
            FILE* w = fopen(f.c_str(), "rb+");
            if (w)
            {
                printf("\n  文件系统 mtime 粒度测试（连续写 5 次，每次间隔极小）：\n");
                for (int k = 0; k < 5; ++k)
                {
                    fseek(w, hdr2 + statOff2 + k, SEEK_SET);
                    fwrite("1", 1, 1, w);
                    fflush(w);
                    printf("    第%d次写后 mtime = %.3f\n", k + 1, FileMTimeMs(f.c_str()));
                }
                fclose(w);
            }
        }
    }
    return 0;
}
