// 统一对比基准的公共定义
//
// 本文件不包含任何 DBF 实现，只提供：
//   - 测试用表结构（18 字段 / 215 字节）
//   - 跨平台高精度计时
//   - 统一的结果输出格式
//
// 各实现的基准程序通过 -DHDR 引用各自的头文件，
// 但都 include 本文件来保证「表结构、计时、输出格式」三者一致。

#ifndef BENCH_COMMON_H
#define BENCH_COMMON_H

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

// ---------------------------------------------------------------------------
// 计时
// ---------------------------------------------------------------------------
#ifdef _WIN32
#include <windows.h>
static inline double BenchNowMs()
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
static inline double BenchNowMs()
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1.0e6;
}
#endif

// ---------------------------------------------------------------------------
// 测试表结构：18 字段 / 记录长度 215 字节
// ---------------------------------------------------------------------------
// 字段类型与宽度覆盖 C / N / D / L 四种，宽度取真实业务表的典型量级。
// 注意：本文件不定义 TDbfField，由各实现的头文件提供。
#define BENCH_COL_COUNT 18

#define BENCH_COL_ID       0
#define BENCH_COL_BIZDATE  1
#define BENCH_COL_BIZTIME  2
#define BENCH_COL_CODE     3
#define BENCH_COL_NAME     4
#define BENCH_COL_TYPE     5
#define BENCH_COL_AMOUNT   6
#define BENCH_COL_PRICE    7
#define BENCH_COL_QTY      8
#define BENCH_COL_BALANCE  9
#define BENCH_COL_ACCOUNT  10
#define BENCH_COL_BRANCH   11
#define BENCH_COL_OPERATOR 12
#define BENCH_COL_STATUS   13
#define BENCH_COL_FLAG     14
#define BENCH_COL_SEQ      15
#define BENCH_COL_EXT1     16
#define BENCH_COL_NOTE     17

// 字段名（与列号一一对应）
static inline const char* BenchFieldName(int i)
{
	static const char* kNames[BENCH_COL_COUNT] = {
		"ID", "BIZDATE", "BIZTIME", "CODE", "NAME", "TYPE",
		"AMOUNT", "PRICE", "QTY", "BALANCE", "ACCOUNT", "BRANCH",
		"OPERATOR", "STATUS", "FLAG", "SEQ", "EXT1", "NOTE"
	};
	return (i >= 0 && i < BENCH_COL_COUNT) ? kNames[i] : "";
}

// 字段类型与长度
static inline char BenchFieldType(int i)
{
	static const char kTypes[BENCH_COL_COUNT] = {
		'N', 'D', 'C', 'C', 'C', 'C',
		'N', 'N', 'N', 'N', 'C', 'C',
		'C', 'C', 'L', 'N', 'C', 'C'
	};
	return (i >= 0 && i < BENCH_COL_COUNT) ? kTypes[i] : 'C';
}

static inline int BenchFieldLen(int i)
{
	static const int kLens[BENCH_COL_COUNT] = {
		10, 8, 8, 12, 20, 4,
		16, 14, 12, 16, 20, 10,
		12, 2, 1, 9, 20, 20
	};
	return (i >= 0 && i < BENCH_COL_COUNT) ? kLens[i] : 0;
}

static inline int BenchFieldDec(int i)
{
	static const int kDecs[BENCH_COL_COUNT] = {
		0, 0, 0, 0, 0, 0,
		2, 3, 0, 2, 0, 0,
		0, 0, 0, 0, 0, 0
	};
	return (i >= 0 && i < BENCH_COL_COUNT) ? kDecs[i] : 0;
}

// 字段构造（BenchMakeField / BenchFields）依赖 TDbfField，
// 只对 CPDbf 系可用，放在 bench_fields.h 里按需 include。

// ---------------------------------------------------------------------------
// 统一结果输出
// ---------------------------------------------------------------------------
// 机器可读格式（CSV），便于汇总脚本解析：
//   RESULT,<实现>,<场景>,<行数>,<耗时ms>,<us/行>,<行/秒>
static inline void BenchReport(const char* impl, const char* scene,
                               int nRows, double ms)
{
	if (ms <= 0.0)
	{
		printf("RESULT,%s,%s,%d,FAILED,0,0\n", impl, scene, nRows);
		return;
	}
	printf("RESULT,%s,%s,%d,%.3f,%.4f,%.0f\n",
		impl, scene, nRows, ms, ms * 1000.0 / nRows, nRows * 1000.0 / ms);
	fflush(stdout);
}

// 取多轮中的最快值
static inline double BenchBestOf(int nRounds, double (*fn)(const std::string&, int),
                                 const std::string& dir, int n)
{
	double best = 1e300;
	for (int i = 0; i < nRounds; ++i)
	{
		double ms = fn(dir, n);
		if (ms < 0.0) return -1.0;
		if (ms < best) best = ms;
	}
	return best;
}

#endif // BENCH_COMMON_H
