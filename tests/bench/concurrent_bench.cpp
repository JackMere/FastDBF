// FDBFConcurrent.h 同文件单例与高并发读写基准测试
//
// 用法: concurrent_bench <workdir>
//
// 基准项:
//   1. 同文件单线程模式对比（每笔 Open/Close vs 常开 CPDbf vs CDbfManager 单例）
//   2. 多线程同文件写入扩展性（1 / 2 / 4 / 8 线程：互斥锁 CPDbf vs Group Commit vs Buffered vs Group Fsync）
//   3. 多线程同文件并发读取扩展性（1 / 2 / 4 / 8 线程并行扫描 10 万行）
//   4. 混合并发负载（4 读 + 4 追加 + 2 更新同时操作同一文件）

#include "../../FDBFConcurrent.h"
#include "demo_schema.h"

#include <atomic>
#include <cstdio>
#include <cstring>
#include <mutex>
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

static inline void FillDemoRowBuilder(CDbfRowBuilder& rb, int i)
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
// 1. 单线程同文件逐笔写入模式对比
// ---------------------------------------------------------------------------
static void BenchSingleThreadSameFile(const std::string& dir)
{
	const int N = 10000;
	printf("--- [1] 单线程同文件逐笔写入对比 (N=%d 行, 18 字段/215 字节) ---\n", N);

	// A. 每笔 Open/Close (JS 模式)
	{
		const std::string f = dir + "/cb_js.dbf";
		{
			CPDbf d;
			d.SetLastUpdate(26, 12, 4);
			d.Create(f, DemoFields(), FV_FB3);
			d.Close();
		}
		double t0 = NowMs();
		for (int i = 0; i < N; ++i)
		{
			CPDbf d;
			d.Open(f, false);
			d.PrepareAppend(1);
			DemoWriteRow(d, 0, i);
			d.WriteCommit();
			d.Close();
		}
		double ms = NowMs() - t0;
		printf("  %-34s %8.2f ms  %7.2f us/行  %10.0f 行/秒\n",
			"CPDbf 每笔 Open/Close", ms, ms * 1000.0 / N, N * 1000.0 / ms);
	}

	// B. CPDbf 常开句柄逐笔提交
	{
		const std::string f = dir + "/cb_cpdbf.dbf";
		CPDbf d;
		d.SetLastUpdate(26, 12, 4);
		d.Create(f, DemoFields(), FV_FB3);
		double t0 = NowMs();
		for (int i = 0; i < N; ++i)
		{
			d.PrepareAppend(1);
			DemoWriteRow(d, 0, i);
			d.WriteCommit();
		}
		double ms = NowMs() - t0;
		d.Close();
		printf("  %-34s %8.2f ms  %7.2f us/行  %10.0f 行/秒\n",
			"CPDbf 常开 + 每行 WriteCommit", ms, ms * 1000.0 / N, N * 1000.0 / ms);
	}

	// C. CDbfManager 单例 (FLUSH_GROUP_COMMIT)
	{
		const std::string f = dir + "/cb_singleton_gc.dbf";
		SDbfOptions opts;
		opts.eFlushMode = FLUSH_GROUP_COMMIT;
		std::shared_ptr<CDbfSharedFile> sf = CDbfManager::Instance().Create(f, DemoFields(), FV_FB3, opts);
		sf->SetLastUpdate(26, 12, 4);
		CDbfRowBuilder rb(sf->Schema());
		double t0 = NowMs();
		for (int i = 0; i < N; ++i)
		{
			FillDemoRowBuilder(rb, i);
			sf->AppendRow(rb);
		}
		double ms = NowMs() - t0;
		CDbfManager::Instance().Close(f);
		printf("  %-34s %8.2f ms  %7.2f us/行  %10.0f 行/秒\n",
			"Singleton + FLUSH_GROUP_COMMIT", ms, ms * 1000.0 / N, N * 1000.0 / ms);
	}

	// D. CDbfManager 单例 (FLUSH_BUFFERED)
	{
		const std::string f = dir + "/cb_singleton_buf.dbf";
		SDbfOptions opts;
		opts.eFlushMode = FLUSH_BUFFERED;
		opts.nFlushThresholdBytes = 256 * 1024;
		opts.nFlushThresholdOps = 4096;
		std::shared_ptr<CDbfSharedFile> sf = CDbfManager::Instance().Create(f, DemoFields(), FV_FB3, opts);
		sf->SetLastUpdate(26, 12, 4);
		CDbfRowBuilder rb(sf->Schema());
		double t0 = NowMs();
		for (int i = 0; i < N; ++i)
		{
			FillDemoRowBuilder(rb, i);
			sf->AppendRow(rb);
		}
		sf->Flush();
		double ms = NowMs() - t0;
		CDbfManager::Instance().Close(f);
		printf("  %-34s %8.2f ms  %7.2f us/行  %10.0f 行/秒\n\n",
			"Singleton + FLUSH_BUFFERED", ms, ms * 1000.0 / N, N * 1000.0 / ms);
	}
}

// ---------------------------------------------------------------------------
// 2. 多线程同文件写入扩展性
// ---------------------------------------------------------------------------
static void BenchMultiThreadWrite(const std::string& dir)
{
	const int threadsArr[4] = { 1, 2, 4, 8 };
	const int TOTAL_ROWS = 40000;
	printf("--- [2] 多线程同文件写入扩展性 (总行数=%d, 18 字段/215 字节) ---\n", TOTAL_ROWS);

	for (int k = 0; k < 4; ++k)
	{
		const int T = threadsArr[k];
		const int perThread = TOTAL_ROWS / T;

		// A. 传统思路: std::mutex + 常开 CPDbf
		double msMutex = 0.0;
		{
			const std::string f = dir + "/cb_mt_mutex.dbf";
			CPDbf d;
			d.SetLastUpdate(26, 12, 4);
			d.Create(f, DemoFields(), FV_FB3);
			std::mutex mtx;
			double t0 = NowMs();
			std::vector<std::thread> ths;
			for (int t = 0; t < T; ++t)
			{
				ths.emplace_back([&, t]() {
					for (int i = 0; i < perThread; ++i)
					{
						std::lock_guard<std::mutex> lk(mtx);
						d.PrepareAppend(1);
						DemoWriteRow(d, 0, t * perThread + i);
						d.WriteCommit();
					}
				});
			}
			for (size_t i = 0; i < ths.size(); ++i) ths[i].join();
			msMutex = NowMs() - t0;
			d.Close();
		}

		// B. CDbfSharedFile (FLUSH_GROUP_COMMIT)
		double msGc = 0.0;
		double avgBatch = 1.0;
		{
			const std::string f = dir + "/cb_mt_gc.dbf";
			SDbfOptions opts;
			opts.eFlushMode = FLUSH_GROUP_COMMIT;
			std::shared_ptr<CDbfSharedFile> sf = CDbfManager::Instance().Create(f, DemoFields(), FV_FB3, opts);
			sf->SetLastUpdate(26, 12, 4);
			double t0 = NowMs();
			std::vector<std::thread> ths;
			for (int t = 0; t < T; ++t)
			{
				ths.emplace_back([&, t]() {
					std::shared_ptr<CDbfSharedFile> h = CDbfManager::Instance().Open(f, opts);
					CDbfRowBuilder rb(h->Schema());
					for (int i = 0; i < perThread; ++i)
					{
						FillDemoRowBuilder(rb, t * perThread + i);
						h->AppendRow(rb);
					}
				});
			}
			for (size_t i = 0; i < ths.size(); ++i) ths[i].join();
			msGc = NowMs() - t0;
			SDbfStats st = sf->GetStats();
			if (st.groupCommitBatches > 0)
			{
				avgBatch = (double)st.appendOps / (double)st.groupCommitBatches;
			}
			CDbfManager::Instance().Close(f);
		}

		// C. CDbfSharedFile (FLUSH_BUFFERED)
		double msBuf = 0.0;
		{
			const std::string f = dir + "/cb_mt_buf.dbf";
			SDbfOptions opts;
			opts.eFlushMode = FLUSH_BUFFERED;
			opts.nFlushThresholdBytes = 256 * 1024;
			opts.nFlushThresholdOps = 4096;
			std::shared_ptr<CDbfSharedFile> sf = CDbfManager::Instance().Create(f, DemoFields(), FV_FB3, opts);
			sf->SetLastUpdate(26, 12, 4);
			double t0 = NowMs();
			std::vector<std::thread> ths;
			for (int t = 0; t < T; ++t)
			{
				ths.emplace_back([&, t]() {
					std::shared_ptr<CDbfSharedFile> h = CDbfManager::Instance().Open(f, opts);
					CDbfRowBuilder rb(h->Schema());
					for (int i = 0; i < perThread; ++i)
					{
						FillDemoRowBuilder(rb, t * perThread + i);
						h->AppendRow(rb);
					}
				});
			}
			for (size_t i = 0; i < ths.size(); ++i) ths[i].join();
			sf->Flush();
			msBuf = NowMs() - t0;
			CDbfManager::Instance().Close(f);
		}

		printf("  %d 线程:  mutex+CPDbf=%8.2f ms (%7.0f 行/秒) | GroupCommit=%8.2f ms (%7.0f 行/秒, %.2f ops/batch) | Buffered=%8.2f ms (%7.0f 行/秒)\n",
			T,
			msMutex, TOTAL_ROWS * 1000.0 / msMutex,
			msGc, TOTAL_ROWS * 1000.0 / msGc, avgBatch,
			msBuf, TOTAL_ROWS * 1000.0 / msBuf);
	}

	// D. 强持久化 Group Fsync 扩展性（1 vs 8 线程，800 行）
	{
		const int FSYNC_ROWS = 800;
		double ms1 = 0.0, ms8 = 0.0;
		for (int mode = 0; mode < 2; ++mode)
		{
			const int T = (mode == 0) ? 1 : 8;
			const int perT = FSYNC_ROWS / T;
			const std::string f = dir + "/cb_mt_fsync.dbf";
			SDbfOptions opts;
			opts.eFlushMode = FLUSH_GROUP_FSYNC;
			std::shared_ptr<CDbfSharedFile> sf = CDbfManager::Instance().Create(f, DemoFields(), FV_FB3, opts);
			sf->SetLastUpdate(26, 12, 4);
			double t0 = NowMs();
			std::vector<std::thread> ths;
			for (int t = 0; t < T; ++t)
			{
				ths.emplace_back([&, t]() {
					std::shared_ptr<CDbfSharedFile> h = CDbfManager::Instance().Open(f, opts);
					CDbfRowBuilder rb(h->Schema());
					for (int i = 0; i < perT; ++i)
					{
						FillDemoRowBuilder(rb, t * perT + i);
						h->AppendRow(rb);
					}
				});
			}
			for (size_t i = 0; i < ths.size(); ++i) ths[i].join();
			double ms = NowMs() - t0;
			SDbfStats st = sf->GetStats();
			if (mode == 0) ms1 = ms;
			else ms8 = ms;
			printf("  GROUP_FSYNC (%d 线程, %d 行): %8.2f ms (%6.0f 行/秒, fsyncs=%llu)\n",
				T, FSYNC_ROWS, ms, FSYNC_ROWS * 1000.0 / ms, (unsigned long long)st.fsyncCount);
			CDbfManager::Instance().Close(f);
		}
		if (ms8 > 0)
		{
			printf("  GROUP_FSYNC 8 线程组提交加速比: %.2fx\n\n", ms1 / ms8);
		}
	}
}

// ---------------------------------------------------------------------------
// 3. 多线程同文件并发读取扩展性
// ---------------------------------------------------------------------------
static void BenchMultiThreadRead(const std::string& dir)
{
	const int N = 100000;
	const std::string f = dir + "/cb_mt_read.dbf";
	{
		SDbfOptions opts;
		opts.eFlushMode = FLUSH_BUFFERED;
		std::shared_ptr<CDbfSharedFile> sf = CDbfManager::Instance().Create(f, DemoFields(), FV_FB3, opts);
		sf->SetLastUpdate(26, 12, 4);
		CDbfBatchBuilder batch(sf->Schema(), N);
		for (int i = 0; i < N; ++i)
		{
			batch.Go((size_t)i);
			batch.SetInt(COL_ID, i);
			batch.SetString(COL_BIZDATE, "20261204");
			batch.SetString(COL_CODE, "C000001");
			batch.SetDouble(COL_AMOUNT, 1234.56 + (i % 100) * 0.01);
			batch.SetDouble(COL_PRICE, 10.125);
			batch.SetInt(COL_QTY, 100 + (i % 900));
			batch.SetString(COL_STATUS, "0");
		}
		sf->AppendBatch(batch);
		CDbfManager::Instance().Close(f);
	}

	printf("--- [3] 多线程同文件并发读取对比 (每线程扫描 %d 行, CDbfBatchReader) ---\n", N);
	const int threadsArr[4] = { 1, 2, 4, 8 };
	for (int k = 0; k < 4; ++k)
	{
		const int T = threadsArr[k];
		std::atomic<long long> sink(0);
		double t0 = NowMs();
		std::vector<std::thread> ths;
		for (int t = 0; t < T; ++t)
		{
			ths.emplace_back([&]() {
				SDbfOptions ro;
				ro.bReadOnly = true;
				std::shared_ptr<CDbfSharedFile> h = CDbfManager::Instance().Open(f, ro);
				CDbfBatchReader br;
				long long localSum = 0;
				const size_t BATCH = 4096;
				for (size_t base = 0; base < (size_t)N; base += BATCH)
				{
					h->ReadBatch(base, BATCH, br);
					for (size_t i = 0; i < br.Count(); ++i)
					{
						CDbfRowView rv = br.Row(i);
						localSum += rv.GetInt(COL_QTY);
						localSum += (long long)rv.GetDouble(COL_AMOUNT);
					}
				}
				sink.fetch_add(localSum, std::memory_order_relaxed);
			});
		}
		for (size_t i = 0; i < ths.size(); ++i) ths[i].join();
		double ms = NowMs() - t0;
		const long long totalRows = (long long)T * (long long)N;
		printf("  %d 线程总吞吐: %8.2f ms  %10.0f 行/秒 (总扫描 %lld 行)\n",
			T, ms, totalRows * 1000.0 / ms, totalRows);
		(void)sink;
		CDbfManager::Instance().Close(f);
	}
	printf("\n");
}

// ---------------------------------------------------------------------------
// 4. 混合并发负载（4 读 + 4 追加 + 2 更新）
// ---------------------------------------------------------------------------
static void BenchMixedWorkload(const std::string& dir)
{
	const std::string f = dir + "/cb_mixed.dbf";
	SDbfOptions opts;
	opts.eFlushMode = FLUSH_GROUP_COMMIT;
	std::shared_ptr<CDbfSharedFile> sf = CDbfManager::Instance().Create(f, DemoFields(), FV_FB3, opts);
	sf->SetLastUpdate(26, 12, 4);

	{
		CDbfBatchBuilder batch(sf->Schema(), 2000);
		for (int i = 0; i < 2000; ++i)
		{
			batch.Go((size_t)i);
			batch.SetInt(COL_ID, i);
			batch.SetString(COL_CODE, "PRE");
			batch.SetDouble(COL_AMOUNT, 100.0);
			batch.SetString(COL_STATUS, "0");
		}
		sf->AppendBatch(batch);
	}

	const int WRITES_PER_THREAD = 3000;
	const int UPDATES_PER_THREAD = 3000;
	std::atomic<bool> stopReaders(false);
	std::atomic<uint64_t> readOps(0);
	std::atomic<uint64_t> readRows(0);

	double t0 = NowMs();
	std::vector<std::thread> readers;
	std::vector<std::thread> writers;
	std::vector<std::thread> updaters;

	for (int r = 0; r < 4; ++r)
	{
		readers.emplace_back([&, r]() {
			std::shared_ptr<CDbfSharedFile> h = CDbfManager::Instance().Open(f);
			CDbfBatchReader br;
			uint64_t ops = 0, rows = 0;
			int idx = 0;
			while (!stopReaders.load(std::memory_order_acquire))
			{
				size_t total = h->GetRecNum();
				size_t start = total > 64 ? (size_t)((idx * 17 + r * 7) % (total - 64)) : 0;
				if (h->ReadBatch(start, 64, br) == CIDbf::DBF_SUCC)
				{
					++ops;
					rows += br.Count();
				}
				++idx;
			}
			readOps.fetch_add(ops, std::memory_order_relaxed);
			readRows.fetch_add(rows, std::memory_order_relaxed);
		});
	}
	for (int w = 0; w < 4; ++w)
	{
		writers.emplace_back([&, w]() {
			std::shared_ptr<CDbfSharedFile> h = CDbfManager::Instance().Open(f);
			CDbfRowBuilder rb(h->Schema());
			for (int i = 0; i < WRITES_PER_THREAD; ++i)
			{
				FillDemoRowBuilder(rb, w * WRITES_PER_THREAD + i);
				h->AppendRow(rb);
			}
		});
	}
	for (int u = 0; u < 2; ++u)
	{
		updaters.emplace_back([&, u]() {
			std::shared_ptr<CDbfSharedFile> h = CDbfManager::Instance().Open(f);
			for (int i = 0; i < UPDATES_PER_THREAD; ++i)
			{
				h->UpdateField((size_t)(i % 2000), COL_STATUS, u == 0 ? "1" : "2");
			}
		});
	}

	for (size_t i = 0; i < writers.size(); ++i) writers[i].join();
	for (size_t i = 0; i < updaters.size(); ++i) updaters[i].join();
	stopReaders.store(true, std::memory_order_release);
	for (size_t i = 0; i < readers.size(); ++i) readers[i].join();

	double ms = NowMs() - t0;
	SDbfStats st = sf->GetStats();
	printf("--- [4] 混合并发负载 (4 读 + 4 追加 + 2 更新, 同一文件) ---\n");
	printf("  总耗时: %.2f ms | 追加: %llu 行 (%.0f 行/秒) | 更新: %llu 次 | 并发批读: %llu 次 (%llu 行, %.0f 万行/秒)\n",
		ms,
		(unsigned long long)(4 * WRITES_PER_THREAD),
		(4.0 * WRITES_PER_THREAD) * 1000.0 / ms,
		(unsigned long long)(2 * UPDATES_PER_THREAD),
		(unsigned long long)readOps.load(),
		(unsigned long long)readRows.load(),
		(double)readRows.load() * 1000.0 / ms / 10000.0);
	printf("  GroupCommit 合并比: %llu write ops -> %llu batches (%.2f ops/batch)\n",
		(unsigned long long)(st.appendOps + st.updateOps),
		(unsigned long long)st.groupCommitBatches,
		st.groupCommitBatches ? (double)(st.appendOps + st.updateOps) / (double)st.groupCommitBatches : 0.0);

	CDbfManager::Instance().CloseAll();
}

int main(int argc, char** argv)
{
	if (argc < 2)
	{
		printf("usage: concurrent_bench <workdir>\n");
		return 2;
	}
	const std::string dir = argv[1];
	printf("== FDBFConcurrent 单例与并发性能基准 ==\n\n");

	BenchSingleThreadSameFile(dir);
	BenchMultiThreadWrite(dir);
	BenchMultiThreadRead(dir);
	BenchMixedWorkload(dir);

	return 0;
}
