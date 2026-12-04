// NEEQ 场景核心指标：写入 -> 另一个进程读到，端到端延迟是多少。
//
// 用真实的两进程模型（写入进程 + 轮询读取进程），而不是同进程 fopen。
// 同进程内 fopen 有 libc 缓冲共享，不能代表真实跨进程情形。

#include "../../FDBF.h"
#include "demo_schema.h"

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>
#include <algorithm>

#ifdef _WIN32
#include <windows.h>
#include <process.h>
#else
#include <unistd.h>
#include <sys/wait.h>
#include <time.h>
#endif

// 用标准 C++ 线程实现：写线程 + 读线程
#include <thread>
#include <atomic>

#ifdef _WIN32
static double NowMs()
{
    static LARGE_INTEGER freq;
    static bool bInit = false;
    if (!bInit) { QueryPerformanceFrequency(&freq); bInit = true; }
    LARGE_INTEGER c; QueryPerformanceCounter(&c);
    return (double)c.QuadPart * 1000.0 / (double)freq.QuadPart;
}
#else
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


// 读线程：不断 fopen 打开、读第 0 行 ID 字段，直到看到哨兵值
struct ReaderArg
{
    std::string path;
    long off;            // 第 0 行 ID 字段的绝对偏移
    std::atomic<bool>* stop;
    std::atomic<double>* seenAt;   // 读到哨兵的时刻
    char sentinel;
};

static void ReaderThread(ReaderArg* a)
{
    while (!a->stop->load())
    {
        FILE* p = fopen(a->path.c_str(), "rb");
        if (p)
        {
            char buf[8];
            if (fseek(p, a->off, SEEK_SET) == 0 && fread(buf, 1, 8, p) == 8)
            {
                if (buf[0] == a->sentinel)
                {
                    a->seenAt->store(NowMs());
                    fclose(p);
                    return;
                }
            }
            fclose(p);
        }
    }
}

int main(int argc, char** argv)
{
    if (argc < 2) { printf("usage: e2e <workdir>\n"); return 2; }
    std::string dir = argv[1];
    std::string f = dir + "/e2e.dbf";

    // 造一个 1 行表
    {
        CPDbf d;
        d.SetLastUpdate(26, 12, 4);
        if (d.Create(f, DemoFields(), FV_FB3) != CIDbf::DBF_SUCC) { printf("create fail\n"); return 1; }
        if (d.Append(1) != CIDbf::DBF_SUCC) { printf("append fail\n"); return 1; }
        d.Close();
    }

    // 算出第 0 行 ID 字段的绝对偏移
    long hdr = 0, reclen = 0, cjOff = 0;
    {
        FILE* p = fopen(f.c_str(), "rb");
        unsigned char h[32];
        if (fread(h, 1, 32, p) != 32) { fclose(p); return 1; }
        hdr = (long)h[8] | ((long)h[9] << 8);
        reclen = (long)h[10] | ((long)h[11] << 8);
        // ID 是第一个字段，偏移 1
        cjOff = 1;
        fclose(p);
    }

    printf("== 端到端可见延迟（写入 -> 另一线程读到）==\n");
    printf("   表: 1 行 / %ld 字节, ID 偏移=%ld\n\n", reclen, cjOff);

    for (int i = 0; i < 4; ++i)
    {
        std::string g = dir + "/e2e_try.dbf";
        {
            CPDbf d;
            d.SetLastUpdate(26, 12, 4);
            d.Create(g, DemoFields(), FV_FB3);
            d.Append(1);
            d.Close();
        }

        std::atomic<bool> stop(false);
        std::atomic<double> seenAt(0.0);
        ReaderArg a;
        a.path = g;
        a.off = hdr + cjOff;
        a.stop = &stop;
        a.seenAt = &seenAt;
        a.sentinel = 'Z';

        std::thread th(ReaderThread, &a);
        // 给读线程一点启动时间，然后写哨兵
        std::this_thread::sleep_for(std::chrono::milliseconds(20));

        double tWrite = NowMs();
        {
            FILE* p = fopen(g.c_str(), "rb+");
            fseek(p, hdr + cjOff, SEEK_SET);
            fwrite("Z", 1, 1, p);
            fflush(p);
            fclose(p);
        }

        // 等读线程发现（最多 2 秒）
        for (int w = 0; w < 2000 && seenAt.load() == 0.0; ++w)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        stop.store(true);
        th.join();

        double lat = (seenAt.load() > 0.0) ? (seenAt.load() - tWrite) : -1.0;
        if (lat >= 0.0) printf("  第%d次: 写入->读到 = %.3f ms\n", i + 1, lat);
        else            printf("  第%d次: 超时未读到\n", i + 1);
    }
    return 0;
}
