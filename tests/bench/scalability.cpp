// 验证多线程写入是否真的「负扩展」
//
// 原基准固定总行数(40000)，线程越多每线程行数越少，
// 线程创建/销毁与锁竞争的开销占比因此放大，可能误判。
//
// 本程序改为「每线程固定行数」，总行数随线程数线性增长，
// 这样吞吐量的变化才反映真实的扩展性。

#include "../../FDBFConcurrent.h"
#include "demo_schema.h"

#include <atomic>
#include <cstdio>
#include <string>
#include <thread>
#include <vector>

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

static inline void FillRow(CDbfRowBuilder& rb, int i)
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

// 每线程固定 N 行
static void BenchPerThreadFixed(const std::string& dir, int nPerThread, EDbfFlushMode mode,
                                const char* tag, int rounds)
{
	const int threadsArr[4] = { 1, 2, 4, 8 };
	printf("\n  [%s] 每线程 %d 行\n", tag, nPerThread);
	printf("  %-8s %10s %14s %14s\n", "线程", "总行数", "耗时", "行/秒");

	for (int k = 0; k < 4; ++k)
	{
		const int T = threadsArr[k];
		const long long total = (long long)T * nPerThread;

		double best = 1e30;
		for (int rep = 0; rep < rounds; ++rep)
		{
			char fn[128];
			PDBF_Format(fn, sizeof(fn), "%s/pt_%s_%d_%d.dbf", dir.c_str(), tag, T, rep);

			SDbfOptions opts;
			opts.eFlushMode = mode;
			opts.nFlushThresholdBytes = 256 * 1024;
			opts.nFlushThresholdOps = 4096;

			std::shared_ptr<CDbfSharedFile> sf =
				CDbfManager::Instance().Create(fn, DemoFields(), FV_FB3, opts);
			sf->SetLastUpdate(26, 12, 4);

			double t0 = NowMs();
			std::vector<std::thread> ths;
			for (int t = 0; t < T; ++t)
			{
				ths.emplace_back([&, t]() {
					std::shared_ptr<CDbfSharedFile> h =
						CDbfManager::Instance().Open(fn, opts);
					CDbfRowBuilder rb(h->Schema());
					for (int i = 0; i < nPerThread; ++i)
					{
						FillRow(rb, t * nPerThread + i);
						h->AppendRow(rb);
					}
				});
			}
			for (size_t i = 0; i < ths.size(); ++i) ths[i].join();
			sf->Flush();
			double ms = NowMs() - t0;
			CDbfManager::Instance().Close(fn);

			if (ms < best) best = ms;
		}

		printf("  %-8d %10lld %11.2f ms %12.0f\n", T, total, best, total * 1000.0 / best);
	}
}

int main(int argc, char** argv)
{
	if (argc < 2) { printf("usage: scalability <workdir>\n"); return 2; }
	std::string dir = argv[1];

	printf("== 多线程写入扩展性（每线程固定行数）==\n");
	printf("   表: 18 字段 / 215 字节\n");

	BenchPerThreadFixed(dir, 5000,  FLUSH_GROUP_COMMIT, "GroupCommit", 3);
	BenchPerThreadFixed(dir, 5000,  FLUSH_BUFFERED,     "Buffered",    3);

	printf("\n  说明: 若行/秒随线程数增长 -> 正向扩展；\n");
	printf("        若持平 -> 写入被串行化；若下降 -> 锁竞争或内存带宽受限。\n");
	return 0;
}
