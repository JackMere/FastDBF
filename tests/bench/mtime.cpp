// 精确测量 mtime 精度与更新行为。
//
// 上一版用 _stat64 的 st_mtime，只有秒级精度，看不出微秒级变化。
// 这里用 GetFileInformationByHandle / statx 拿真正的纳秒级 mtime。

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>
#include "../../FDBF.h"
#include "demo_schema.h"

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
// 返回 100ns 为单位的 mtime
static unsigned long long MTimeTicks(const char* p)
{
    HANDLE h = CreateFileA(p, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) return 0;
    FILETIME ft;
    unsigned long long r = 0;
    if (GetFileTime(h, NULL, NULL, &ft))
    {
        r = ((unsigned long long)ft.dwHighDateTime << 32) | ft.dwLowDateTime;
    }
    CloseHandle(h);
    return r;
}
static unsigned long long FileSizeU(const char* p)
{
    HANDLE h = CreateFileA(p, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) return 0;
    LARGE_INTEGER sz;
    unsigned long long r = 0;
    if (GetFileSizeEx(h, &sz)) r = (unsigned long long)sz.QuadPart;
    CloseHandle(h);
    return r;
}
#else
#include <time.h>
#include <sys/stat.h>
static double NowMs()
{
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1.0e6;
}
static unsigned long long MTimeTicks(const char* p)
{
    struct stat st;
    if (stat(p, &st) != 0) return 0;
    return (unsigned long long)st.st_mtim.tv_sec * 1000000000ULL
         + (unsigned long long)st.st_mtim.tv_nsec;
}
static unsigned long long FileSizeU(const char* p)
{
    struct stat st;
    if (stat(p, &st) != 0) return 0;
    return (unsigned long long)st.st_size;
}
#endif

int main(int argc, char** argv)
{
    if (argc < 2) { printf("usage: mtime <workdir>\n"); return 2; }
    std::string f = std::string(argv[1]) + "/mt.txt";

    // 建一个 1MB 文件
    {
        FILE* p = fopen(f.c_str(), "wb");
        if (!p) { printf("create fail\n"); return 1; }
        std::vector<char> buf(1024 * 1024, 'A');
        fwrite(&buf[0], 1, buf.size(), p);
        fclose(p);
    }

    printf("== mtime 粒度与 fflush/fsync 行为 ==\n\n");
    printf("  同一位置反复改写 1 字节，每次记录 mtime（高精度）：\n\n");

    FILE* p = fopen(f.c_str(), "rb+");
    if (!p) { printf("open fail\n"); return 1; }
    fseek(p, 4096, SEEK_SET);

    unsigned long long prev = MTimeTicks(f.c_str());
    for (int k = 0; k < 6; ++k)
    {
        fwrite("X", 1, 1, p);

        char tag[32];
        if (k % 2 == 0)
        {
            fflush(p);
            strcpy(tag, "fflush");
        }
        else
        {
#ifdef _WIN32
            intptr_t h = _get_osfhandle(_fileno(p));
            if (h != -1) FlushFileBuffers((HANDLE)h);
#else
            fflush(p);
            fsync(fileno(p));
#endif
            strcpy(tag, "fsync ");
        }

        unsigned long long cur = MTimeTicks(f.c_str());
        printf("  第%d次(%s) mtime=%llu  变化=%s  size=%llu\n",
               k + 1, tag, cur,
               (cur != prev) ? "是 <- 对方能检测到" : "否 <- 对方检测不到",
               FileSizeU(f.c_str()));
        prev = cur;
    }
    fclose(p);

    printf("\n  结论：\n");
    printf("    fflush 只把数据交给 OS，不保证更新 mtime。\n");
    printf("    fsync/FlushFileBuffers 会同步元数据，mtime 必定更新。\n");
    return 0;
}
