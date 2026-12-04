// FDBFConcurrent.h 并发、单例与落盘一致性全面测试
//
// 用法: test_concurrent <workdir>
//
// 覆盖:
//   1. 单例标识（不同路径写法/斜杠/大小写映射到同一实例 + RO->RW 无缝升级 + Close/Reopen）
//   2. 与 CPDbf 落盘逐字节一致性（FB3 / VFP 263B / 中文 GBK 截断 / 数值边界与舍入）
//   3. 8 线程并发写入同一文件（FLUSH_GROUP_COMMIT / FLUSH_BUFFERED / FLUSH_GROUP_FSYNC）
//   4. 混合读写并发压力（4 读 + 4 追加 + 2 原地更新 同时操作同一文件）
//   5. CACHE_DIRECT 直读模式并发读写与原地更新
//   6. Zap / Reload（感知外部 CPDbf 修改）/ 后台定时刷盘（nFlushIntervalMs）

#include "../../FDBFConcurrent.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <set>
#include <string>
#include <thread>
#include <vector>

static int g_nFail = 0;

static void Expect(bool bOk, const std::string& strMsg)
{
	if (!bOk)
	{
		++g_nFail;
		printf("  [FAIL] %s\n", strMsg.c_str());
	}
}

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

static std::vector<TDbfField> ConcurrentFields()
{
	std::vector<TDbfField> vf;
	vf.push_back(MF("TID",    'N', 6, 0));
	vf.push_back(MF("SEQ",    'N', 10, 0));
	vf.push_back(MF("CODE",   'C', 16, 0));
	vf.push_back(MF("AMOUNT", 'N', 14, 2));
	vf.push_back(MF("STATUS", 'C', 4, 0));
	return vf;
}

static bool ReadWholeFile(const std::string& path, std::string& out)
{
	FILE* p = fopen(path.c_str(), "rb");
	if (!p) return false;
	out.clear();
	char buf[4096];
	size_t n = 0;
	while ((n = fread(buf, 1, sizeof(buf), p)) > 0)
	{
		out.append(buf, n);
	}
	fclose(p);
	return true;
}

// ---------------------------------------------------------------------------
// 1. 单例标识与 RO -> RW 升级
// ---------------------------------------------------------------------------
static void TestSingletonAndUpgrade(const std::string& dir)
{
	printf("[1/6] TestSingletonAndUpgrade...\n");
	CDbfManager& mgr = CDbfManager::Instance();
	mgr.CloseAll();

	const std::string p1 = dir + "/singleton_test.dbf";
	{
		std::shared_ptr<CDbfSharedFile> f = mgr.Create(p1, ConcurrentFields(), FV_FB3);
		Expect(f != NULL && f->IsOpen(), "Create singleton_test.dbf");
		f->SetLastUpdate(26, 12, 4);
		CDbfRowBuilder row(f->Schema());
		row.SetInt("TID", 1);
		row.SetInt("SEQ", 100);
		row.SetString("CODE", "INIT");
		row.SetDouble("AMOUNT", 12.34);
		row.SetString("STATUS", "0");
		Expect(f->AppendRow(row) == CIDbf::DBF_SUCC, "Append initial row");
	}
	mgr.Close(p1);
	Expect(mgr.OpenCount() == 0, "Close removes from registry");

	SDbfOptions roOpts;
	roOpts.bReadOnly = true;
	std::shared_ptr<CDbfSharedFile> h1 = mgr.Open(p1, roOpts);
	Expect(h1 != NULL && h1->IsReadOnly(), "Open RO");

	const std::string p2 = dir + "/./singleton_test.dbf";
	std::shared_ptr<CDbfSharedFile> h2 = mgr.Open(p2, roOpts);
	Expect(h1.get() == h2.get(), "Path alias ./ returns same singleton");

#ifdef _WIN32
	std::string p3 = dir + "\\SINGLETON_TEST.DBF";
	std::shared_ptr<CDbfSharedFile> h3 = mgr.Open(p3, roOpts);
	Expect(h1.get() == h3.get(), "Windows backslash + uppercase returns same singleton");
#endif

	// 尝试以 RO 写入必须失败
	{
		CDbfRowBuilder row(h1->Schema());
		row.SetInt("TID", 2);
		Expect(h1->AppendRow(row) == CIDbf::DBF_PARA_ERROR, "Append in RO mode rejected");
	}

	// 同文件以 RW 打开，自动升级现有单例句柄
	SDbfOptions rwOpts;
	rwOpts.bReadOnly = false;
	std::shared_ptr<CDbfSharedFile> hRw = mgr.Open(p2, rwOpts);
	Expect(hRw.get() == h1.get(), "RO->RW upgrade keeps exact same shared_ptr instance");
	Expect(!h1->IsReadOnly(), "Upgraded handle is writable");

	{
		CDbfRowBuilder row(h1->Schema());
		row.SetInt("TID", 2);
		row.SetInt("SEQ", 200);
		row.SetString("CODE", "UPGRADED");
		row.SetDouble("AMOUNT", 56.78);
		row.SetString("STATUS", "1");
		Expect(h1->AppendRow(row) == CIDbf::DBF_SUCC, "Append after RW upgrade succeeds");
	}
	mgr.CloseAll();
	Expect(mgr.OpenCount() == 0, "CloseAll clears registry");

	// 重新用独立 CPDbf 打开校验持久化
	CPDbf check;
	Expect(check.Open(p1, true) == CIDbf::DBF_SUCC, "CPDbf reopen after CloseAll");
	Expect(check.GetRecNum() == 2, "Persisted record count == 2");
	Expect(check.Read(0, 2) == CIDbf::DBF_SUCC, "CPDbf Read 2");
	check.ReadGo(1);
	Expect(CIDbf::Trim(check.ReadString("CODE")) == "UPGRADED", "Persisted CODE[1] == UPGRADED");
	check.Close();
}

// ---------------------------------------------------------------------------
// 2. 与 CPDbf 逐字节一致性验证（FB3 / VFP / 中文截断 / 数值边界）
// ---------------------------------------------------------------------------
static void TestByteIdenticalWithCPDbf(const std::string& dir)
{
	printf("[2/6] TestByteIdenticalWithCPDbf...\n");
	std::vector<TDbfField> vf;
	vf.push_back(MF("C_ASCII", 'C', 10));
	vf.push_back(MF("C_CN",    'C', 20));
	vf.push_back(MF("C_ODD",   'C',  7));
	vf.push_back(MF("N_INT",   'N',  8, 0));
	vf.push_back(MF("N_BIG",   'N', 20, 0));
	vf.push_back(MF("N_DEC2",  'N', 12, 2));
	vf.push_back(MF("N_TIE",   'N',  8, 0));
	vf.push_back(MF("N_OVER",  'N',  6, 2));
	vf.push_back(MF("D_OK",    'D',  8));
	vf.push_back(MF("L_FLAG",  'L',  1));

	const unsigned char versions[2] = { FV_FB3, FV_VFP };
	for (int v = 0; v < 2; ++v)
	{
		const std::string fOld = dir + (v == 0 ? "/cmp_old_fb3.dbf" : "/cmp_old_vfp.dbf");
		const std::string fNew = dir + (v == 0 ? "/cmp_new_fb3.dbf" : "/cmp_new_vfp.dbf");

		// 旧版 CPDbf 生成
		{
			CPDbf d;
			d.SetLastUpdate(26, 12, 4);
			Expect(d.Create(fOld, vf, versions[v]) == CIDbf::DBF_SUCC, "CPDbf Create");
			d.PrepareAppend(2);
			d.WriteGo(0);
			d.WriteString("C_ASCII", "ABC");
			d.WriteString("C_CN", "\xE6\xB5\x8B\xE8\xAF\x95\xE4\xB8\xAD\xE6\x96\x87");
			d.WriteString("C_ODD", "\xE4\xB8\xAD\xE6\x96\x87\xE6\x88\xAA\xE6\x96\xAD\xE6\xB5\x8B\xE8\xAF\x95");
			d.WriteInt("N_INT", -42);
			d.WriteLong("N_BIG", 9223372036854775807LL);
			d.WriteDouble("N_DEC2", 1234.5678);
			d.WriteDouble("N_TIE", -2.5);
			d.WriteDouble("N_OVER", 9999.999);
			d.WriteString("D_OK", "20261204");
			d.WriteString("L_FLAG", "T");

			d.WriteGo(1);
			d.WriteString("C_ASCII", "");
			d.WriteString("C_CN", "\xB2\xE2\xCA\xD4GBK");
			d.WriteString("C_ODD", "XYZ");
			d.WriteInt("N_INT", 0);
			d.WriteLong("N_BIG", (-9223372036854775807LL - 1));
			d.WriteDouble("N_DEC2", -0.005);
			d.WriteDouble("N_TIE", 3.5);
			d.WriteDouble("N_OVER", 0.5);
			d.WriteString("D_OK", "20261205");
			d.WriteString("L_FLAG", "F");
			d.WriteCommit();
			d.FileCommit();
			d.Close();
		}

		// 新版 CDbfManager + CDbfBatchBuilder 生成
		{
			SDbfOptions opts;
			opts.bAutoDate = false;
			std::shared_ptr<CDbfSharedFile> f = CDbfManager::Instance().Create(fNew, vf, versions[v], opts);
			Expect(f != NULL, "Shared Create");
			f->SetLastUpdate(26, 12, 4);
			CDbfBatchBuilder batch(f->Schema(), 2);
			batch.Go(0);
			batch.SetString("C_ASCII", "ABC");
			batch.SetString("C_CN", "\xE6\xB5\x8B\xE8\xAF\x95\xE4\xB8\xAD\xE6\x96\x87");
			batch.SetString("C_ODD", "\xE4\xB8\xAD\xE6\x96\x87\xE6\x88\xAA\xE6\x96\xAD\xE6\xB5\x8B\xE8\xAF\x95");
			batch.SetInt("N_INT", -42);
			batch.SetLong("N_BIG", 9223372036854775807LL);
			batch.SetDouble("N_DEC2", 1234.5678);
			batch.SetDouble("N_TIE", -2.5);
			batch.SetDouble("N_OVER", 9999.999);
			batch.SetString("D_OK", "20261204");
			batch.SetString("L_FLAG", "T");

			batch.Go(1);
			batch.SetString("C_ASCII", "");
			batch.SetString("C_CN", "\xB2\xE2\xCA\xD4GBK");
			batch.SetString("C_ODD", "XYZ");
			batch.SetInt("N_INT", 0);
			batch.SetLong("N_BIG", (-9223372036854775807LL - 1));
			batch.SetDouble("N_DEC2", -0.005);
			batch.SetDouble("N_TIE", 3.5);
			batch.SetDouble("N_OVER", 0.5);
			batch.SetString("D_OK", "20261205");
			batch.SetString("L_FLAG", "F");

			Expect(f->AppendBatch(batch) == CIDbf::DBF_SUCC, "Shared AppendBatch");
			CDbfManager::Instance().Close(fNew);
		}

		std::string sOld, sNew;
		Expect(ReadWholeFile(fOld, sOld) && ReadWholeFile(fNew, sNew), "Read both files");
		Expect(sOld == sNew, std::string("Byte-for-byte identical DBF: ") + (v == 0 ? "FB3" : "VFP"));
	}
}

// ---------------------------------------------------------------------------
// 3. 多线程并发追加同一文件（Group Commit / Buffered / Group Fsync）
// ---------------------------------------------------------------------------
static void VerifyConcurrentAppends(const std::string& path, EDbfFlushMode mode, int nThreads, int nPerThread)
{
	SDbfOptions opts;
	opts.eFlushMode = mode;
	opts.nFlushThresholdBytes = 64 * 1024;
	opts.nFlushThresholdOps = 512;

	std::shared_ptr<CDbfSharedFile> f = CDbfManager::Instance().Create(path, ConcurrentFields(), FV_FB3, opts);
	Expect(f != NULL && f->IsOpen(), "Create concurrent append file");
	f->SetLastUpdate(26, 12, 4);

	std::vector<std::thread> threads;
	for (int t = 0; t < nThreads; ++t)
	{
		threads.emplace_back([&, t]() {
			std::shared_ptr<CDbfSharedFile> handle = CDbfManager::Instance().Open(path, opts);
			Expect(handle.get() == f.get(), "Worker thread gets same singleton");
			CDbfRowBuilder row(handle->Schema());
			char codeBuf[32];
			for (int i = 0; i < nPerThread; ++i)
			{
				row.Reset();
				row.SetInt(0, t);
				row.SetInt(1, i);
				PDBF_Format(codeBuf, sizeof(codeBuf), "T%02d-%06d", t, i);
				row.SetString(2, codeBuf);
				row.SetDouble(3, 100.0 + t + i * 0.01);
				row.SetString(4, "OK");
				Expect(handle->AppendRow(row) == CIDbf::DBF_SUCC, "Thread AppendRow");
			}
		});
	}
	for (size_t t = 0; t < threads.size(); ++t)
	{
		threads[t].join();
	}

	const size_t nExpected = (size_t)nThreads * (size_t)nPerThread;
	Expect(f->Flush() == CIDbf::DBF_SUCC, "Final Flush");
	Expect(f->GetRecNum() == nExpected, "GetRecNum matches total concurrent rows");

	SDbfStats st = f->GetStats();
	if (mode == FLUSH_GROUP_COMMIT && nThreads >= 4)
	{
		printf("    [GROUP_COMMIT] appendOps=%llu, batches=%llu (%.2f ops/batch)\n",
			(unsigned long long)st.appendOps,
			(unsigned long long)st.groupCommitBatches,
			st.groupCommitBatches ? (double)st.appendOps / (double)st.groupCommitBatches : 0.0);
		Expect(st.groupCommitBatches <= st.appendOps, "Group commit batches <= appendOps");
	}
	else if (mode == FLUSH_GROUP_FSYNC)
	{
		printf("    [GROUP_FSYNC ] appendOps=%llu, batches=%llu, fsyncs=%llu\n",
			(unsigned long long)st.appendOps,
			(unsigned long long)st.groupCommitBatches,
			(unsigned long long)st.fsyncCount);
		Expect(st.fsyncCount > 0 && st.fsyncCount <= st.appendOps, "Group fsync coalesced");
	}

	const size_t recOffset = f->Schema()->RecordOffset();
	const size_t recLen = f->Schema()->RecLen();
	CDbfManager::Instance().Close(path);

	// 校验物理文件大小与尾标志 0x1A
	std::string raw;
	Expect(ReadWholeFile(path, raw), "ReadWholeFile after concurrent append");
	Expect(raw.size() == recOffset + nExpected * recLen + 1, "Exact physical file size");
	if (!raw.empty())
	{
		Expect((unsigned char)raw.back() == 0x1A, "Trailing 0x1A EOF marker");
	}

	// 用独立 CPDbf 全量回读，校验每个 (tid, seq) 恰好出现一次
	CPDbf rd;
	Expect(rd.Open(path, true) == CIDbf::DBF_SUCC, "CPDbf Open concurrent result");
	Expect(rd.GetRecNum() == nExpected, "CPDbf GetRecNum matches");
	std::vector<int> seen((size_t)nThreads * (size_t)nPerThread, 0);
	const int BATCH = 4096;
	for (size_t base = 0; base < nExpected; base += BATCH)
	{
		int cnt = (int)MMin((size_t)BATCH, nExpected - base);
		Expect(rd.Read((int)base, cnt) == CIDbf::DBF_SUCC, "CPDbf Read batch");
		for (int j = 0; j < cnt; ++j)
		{
			rd.ReadGo(j);
			int tid = rd.ReadInt("TID");
			int seq = rd.ReadInt("SEQ");
			if (tid >= 0 && tid < nThreads && seq >= 0 && seq < nPerThread)
			{
				seen[(size_t)tid * (size_t)nPerThread + (size_t)seq] += 1;
			}
			else
			{
				Expect(false, "Invalid (TID, SEQ) read back");
			}
		}
	}
	rd.Close();

	bool bAllExactOnce = true;
	for (size_t k = 0; k < seen.size(); ++k)
	{
		if (seen[k] != 1)
		{
			bAllExactOnce = false;
			break;
		}
	}
	Expect(bAllExactOnce, "Every (TID, SEQ) appears exactly once without loss or duplication");
}

static void TestMultiThreadAppend(const std::string& dir)
{
	printf("[3/6] TestMultiThreadAppend...\n");
	VerifyConcurrentAppends(dir + "/mt_group_commit.dbf", FLUSH_GROUP_COMMIT, 8, 5000);
	VerifyConcurrentAppends(dir + "/mt_buffered.dbf", FLUSH_BUFFERED, 8, 5000);
	VerifyConcurrentAppends(dir + "/mt_group_fsync.dbf", FLUSH_GROUP_FSYNC, 8, 100);
}

// ---------------------------------------------------------------------------
// 4. 混合并发压力：4 读 + 4 追加 + 2 原地更新同时操作同一文件
// ---------------------------------------------------------------------------
static void TestMixedConcurrentStress(const std::string& dir)
{
	printf("[4/6] TestMixedConcurrentStress...\n");
	const std::string path = dir + "/mt_mixed.dbf";
	const int PRELOAD = 1000;

	SDbfOptions opts;
	opts.eFlushMode = FLUSH_GROUP_COMMIT;
	std::shared_ptr<CDbfSharedFile> f = CDbfManager::Instance().Create(path, ConcurrentFields(), FV_FB3, opts);
	Expect(f != NULL, "Create mt_mixed.dbf");

	{
		CDbfBatchBuilder batch(f->Schema(), PRELOAD);
		for (int i = 0; i < PRELOAD; ++i)
		{
			batch.Go((size_t)i);
			batch.SetInt(0, 99);
			batch.SetInt(1, i);
			batch.SetString(2, "PRELOAD");
			batch.SetDouble(3, 1.0);
			batch.SetString(4, "INIT");
		}
		Expect(f->AppendBatch(batch) == CIDbf::DBF_SUCC, "Preload 1000 rows");
	}

	std::atomic<bool> stopReaders(false);
	std::vector<std::thread> writers;
	std::vector<std::thread> updaters;
	std::vector<std::thread> readers;

	// 4 读线程：持续并发读行 + 批读，校验行数单调递增且无撕裂数据
	for (int r = 0; r < 4; ++r)
	{
		readers.emplace_back([&, r]() {
			std::shared_ptr<CDbfSharedFile> h = CDbfManager::Instance().Open(path);
			size_t lastRecs = 0;
			CDbfRowReader rr;
			CDbfBatchReader br;
			int iter = 0;
			while (!stopReaders.load(std::memory_order_acquire))
			{
				size_t curRecs = h->GetRecNum();
				Expect(curRecs >= lastRecs, "GetRecNum monotonic");
				lastRecs = curRecs;
				if (curRecs > 0)
				{
					size_t idx = (size_t)((iter * 37 + r * 13) % curRecs);
					if (h->ReadRow(idx, rr) == CIDbf::DBF_SUCC)
					{
						int seq = rr.GetInt(1);
						std::string st = rr.GetStringTrimmed(4);
						Expect(seq >= 0 && !st.empty(), "No torn row read");
					}
					size_t batchStart = idx > 10 ? idx - 10 : 0;
					Expect(h->ReadBatch(batchStart, 10, br) == CIDbf::DBF_SUCC, "Concurrent ReadBatch");
				}
				++iter;
			}
		});
	}

	// 4 写线程：各追加 2000 行
	const int WRITE_PER_THREAD = 2000;
	for (int w = 0; w < 4; ++w)
	{
		writers.emplace_back([&, w]() {
			std::shared_ptr<CDbfSharedFile> h = CDbfManager::Instance().Open(path);
			CDbfRowBuilder row(h->Schema());
			for (int i = 0; i < WRITE_PER_THREAD; ++i)
			{
				row.Reset();
				row.SetInt(0, w);
				row.SetInt(1, i);
				row.SetString(2, "APPENDED");
				row.SetDouble(3, 50.0 + i);
				row.SetString(4, "NEW");
				Expect(h->AppendRow(row) == CIDbf::DBF_SUCC, "Mixed AppendRow");
			}
		});
	}

	// 2 更新线程：分别对前 1000 行的偶数/奇数行做原地更新
	for (int u = 0; u < 2; ++u)
	{
		updaters.emplace_back([&, u]() {
			std::shared_ptr<CDbfSharedFile> h = CDbfManager::Instance().Open(path);
			for (int i = u; i < PRELOAD; i += 2)
			{
				Expect(h->UpdateField((size_t)i, 4, u == 0 ? "UPD0" : "UPD1") == CIDbf::DBF_SUCC, "Mixed UpdateField");
				Expect(h->UpdateDouble((size_t)i, 3, 777.25 + i) == CIDbf::DBF_SUCC, "Mixed UpdateDouble");
			}
		});
	}

	for (size_t i = 0; i < writers.size(); ++i) writers[i].join();
	for (size_t i = 0; i < updaters.size(); ++i) updaters[i].join();
	stopReaders.store(true, std::memory_order_release);
	for (size_t i = 0; i < readers.size(); ++i) readers[i].join();

	const size_t totalExpected = PRELOAD + 4 * WRITE_PER_THREAD;
	Expect(f->GetRecNum() == totalExpected, "Mixed total record count");
	CDbfManager::Instance().Close(path);

	// 独立 CPDbf 回读校验所有原地更新和追加记录
	CPDbf rd;
	Expect(rd.Open(path, true) == CIDbf::DBF_SUCC, "CPDbf open mixed result");
	Expect(rd.GetRecNum() == totalExpected, "CPDbf mixed GetRecNum");
	Expect(rd.Read(0, (int)totalExpected) == CIDbf::DBF_SUCC, "CPDbf Read all mixed rows");
	for (int i = 0; i < PRELOAD; ++i)
	{
		rd.ReadGo(i);
		std::string st = CIDbf::Trim(rd.ReadString("STATUS"));
		double amt = rd.ReadDouble("AMOUNT");
		Expect(st == ((i % 2 == 0) ? "UPD0" : "UPD1"), "Preload row updated STATUS");
		Expect(amt > 777.24 + i && amt < 777.26 + i, "Preload row updated AMOUNT");
	}
	rd.Close();
}

// ---------------------------------------------------------------------------
// 5. CACHE_DIRECT 直读模式并发读写与更新
// ---------------------------------------------------------------------------
static void TestCacheDirectMode(const std::string& dir)
{
	printf("[5/6] TestCacheDirectMode...\n");
	const std::string path = dir + "/direct_mode.dbf";

	SDbfOptions opts;
	opts.eCacheMode = CACHE_DIRECT;
	opts.eFlushMode = FLUSH_BUFFERED;
	opts.nFlushThresholdOps = 128;

	std::shared_ptr<CDbfSharedFile> f = CDbfManager::Instance().Create(path, ConcurrentFields(), FV_FB3, opts);
	Expect(f != NULL, "Create direct_mode.dbf");

	std::vector<std::thread> threads;
	const int NTHREADS = 4;
	const int NPER = 500;
	for (int t = 0; t < NTHREADS; ++t)
	{
		threads.emplace_back([&, t]() {
			std::shared_ptr<CDbfSharedFile> h = CDbfManager::Instance().Open(path, opts);
			CDbfRowBuilder row(h->Schema());
			for (int i = 0; i < NPER; ++i)
			{
				row.Reset();
				row.SetInt(0, t);
				row.SetInt(1, i);
				row.SetString(2, "DIRECT");
				row.SetDouble(3, 1.5 * i);
				row.SetString(4, "D");
				Expect(h->AppendRow(row) == CIDbf::DBF_SUCC, "Direct AppendRow");
			}
		});
	}
	for (size_t i = 0; i < threads.size(); ++i) threads[i].join();

	// 测试未显式 Flush 时 CACHE_DIRECT 的读自动刷新并能更新
	Expect(f->UpdateField(10, 4, "DUPD") == CIDbf::DBF_SUCC, "Direct UpdateField");
	CDbfRowReader rr;
	Expect(f->ReadRow(10, rr) == CIDbf::DBF_SUCC, "Direct ReadRow after buffered write");
	Expect(rr.GetStringTrimmed(4) == "DUPD", "Direct ReadRow sees updated field");
	Expect(f->GetRecNum() == (size_t)(NTHREADS * NPER), "Direct GetRecNum");

	CDbfManager::Instance().Close(path);
}

// ---------------------------------------------------------------------------
// 6. Zap / Reload / 后台定时刷盘线程
// ---------------------------------------------------------------------------
static void TestZapReloadAndBgFlush(const std::string& dir)
{
	printf("[6/6] TestZapReloadAndBgFlush...\n");
	const std::string path = dir + "/zap_reload.dbf";

	SDbfOptions opts;
	opts.eFlushMode = FLUSH_BUFFERED;
	opts.nFlushThresholdBytes = 1024 * 1024;
	opts.nFlushThresholdOps = 100000;
	opts.nFlushIntervalMs = 15;

	std::shared_ptr<CDbfSharedFile> f = CDbfManager::Instance().Create(path, ConcurrentFields(), FV_FB3, opts);
	Expect(f != NULL, "Create zap_reload.dbf");

	{
		CDbfRowBuilder row(f->Schema());
		row.SetInt(0, 7);
		row.SetInt(1, 42);
		row.SetString(2, "BGFLUSH");
		row.SetDouble(3, 99.5);
		row.SetString(4, "BG");
		Expect(f->AppendRow(row) == CIDbf::DBF_SUCC, "Buffered append with bg timer");
	}

	// 等待后台定时线程自动落盘（最多等 500ms）
	bool bSeenByExternal = false;
	for (int w = 0; w < 50; ++w)
	{
		CPDbf ext;
		if (ext.Open(path, true) == CIDbf::DBF_SUCC)
		{
			if (ext.GetRecNum() == 1)
			{
				bSeenByExternal = true;
				ext.Close();
				break;
			}
			ext.Close();
		}
		PDBF_SleepMs(10);
	}
	Expect(bSeenByExternal, "Background flusher made row visible to external CPDbf");

	// Zap
	Expect(f->Zap() == CIDbf::DBF_SUCC, "Zap succeeds");
	Expect(f->GetRecNum() == 0, "Zap resets GetRecNum to 0");

	// 外部进程通过 CPDbf 写入 3 行，然后 Reload() 感知
	CDbfManager::Instance().Close(path);
	{
		SDbfOptions ro;
		ro.bReadOnly = true;
		f = CDbfManager::Instance().Open(path, ro);
		Expect(f != NULL && f->GetRecNum() == 0, "Reopen RO with 0 rows");

		CPDbf ext;
		Expect(ext.Open(path, false) == CIDbf::DBF_SUCC, "External CPDbf open");
		ext.PrepareAppend(3);
		for (int i = 0; i < 3; ++i)
		{
			ext.WriteGo(i);
			ext.WriteInt("TID", 88);
			ext.WriteInt("SEQ", i + 10);
			ext.WriteString("CODE", "EXT");
			ext.WriteDouble("AMOUNT", 3.14);
			ext.WriteString("STATUS", "EX");
		}
		ext.WriteCommit();
		ext.FileCommit();
		ext.Close();

		Expect(f->Reload() == CIDbf::DBF_SUCC, "Reload succeeds");
		Expect(f->GetRecNum() == 3, "Reload sees 3 external rows");
		CDbfRowReader rr;
		Expect(f->ReadRow(2, rr) == CIDbf::DBF_SUCC, "ReadRow after Reload");
		Expect(rr.GetInt("SEQ") == 12, "Reload row[2].SEQ == 12");
	}

	CDbfManager::Instance().CloseAll();
}

int main(int argc, char** argv)
{
	if (argc < 2)
	{
		printf("usage: test_concurrent <workdir>\n");
		return 2;
	}
	const std::string dir = argv[1];

	TestSingletonAndUpgrade(dir);
	TestByteIdenticalWithCPDbf(dir);
	TestMultiThreadAppend(dir);
	TestMixedConcurrentStress(dir);
	TestCacheDirectMode(dir);
	TestZapReloadAndBgFlush(dir);

	if (g_nFail == 0)
	{
		printf("ALL CONCURRENT TESTS PASSED\n");
		return 0;
	}
	printf("CONCURRENT TESTS FAILED: %d failures\n", g_nFail);
	return 1;
}
