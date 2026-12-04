// CDbfSharedFile（FDBFConcurrent.h）的对比基准
//
// 与 compare_bench.cpp 输出同样的 CSV 格式，便于汇总。
// 单独编译，因为 FDBFConcurrent.h 依赖 FDBF.h，与 CPDbf 系不能共存于
// 其他实现的编译单元。
//
// 用法: compare_bench_conc <workdir> [rows]

#include "../../FDBFConcurrent.h"
#include "../bench/demo_schema.h"
#include "bench_fields.h"

#include <cstdio>
#include <string>

static const char* IMPL = "FDBFConcurrent";

// 用 CDbfRowBuilder 填一行
static void FillRow(CDbfRowBuilder& rb, int i)
{
	char sz[64];
	rb.Reset();
	rb.SetInt(BENCH_COL_ID, i);
	rb.SetString(BENCH_COL_BIZDATE, "20261204");
	rb.SetString(BENCH_COL_BIZTIME, "09300000");
	PDBF_Format(sz, sizeof(sz), "C%06d", (i % 999999) + 1);
	rb.SetString(BENCH_COL_CODE, sz);
	PDBF_Format(sz, sizeof(sz), "ITEM-%04d", i % 10000);
	rb.SetString(BENCH_COL_NAME, sz);
	rb.SetString(BENCH_COL_TYPE, "B");
	rb.SetDouble(BENCH_COL_AMOUNT, 1234.56 + (i % 100) * 0.01);
	rb.SetDouble(BENCH_COL_PRICE, 10.125 + (i % 50) * 0.001);
	rb.SetInt(BENCH_COL_QTY, 100 + i % 900);
	rb.SetDouble(BENCH_COL_BALANCE, 98765.43 - (i % 1000) * 0.1);
	rb.SetString(BENCH_COL_ACCOUNT, "A123456789012345");
	rb.SetString(BENCH_COL_BRANCH, "888888");
	rb.SetString(BENCH_COL_OPERATOR, "13800000000");
	rb.SetString(BENCH_COL_STATUS, "0");
	rb.SetString(BENCH_COL_FLAG, (i % 2) ? "T" : "F");
	rb.SetInt(BENCH_COL_SEQ, i);
	rb.SetString(BENCH_COL_EXT1, "");
	rb.SetString(BENCH_COL_NOTE, "");
}

static bool WriteBatch(const std::string& dir, int N, double* pOutMs)
{
	std::string f = dir + "/c_batch.dbf";
	remove(f.c_str());

	SDbfOptions opts;
	opts.eFlushMode = FLUSH_GROUP_COMMIT;

	std::shared_ptr<CDbfSharedFile> sf =
		CDbfManager::Instance().Create(f, DemoFields(), FV_FB3, opts);
	if (!sf) return false;
	sf->SetLastUpdate(26, 12, 4);

	CDbfBatchBuilder bb(sf->Schema());
	bb.Reserve((size_t)N);
	for (int r = 0; r < N; ++r)
	{
		bb.Go((size_t)r);
		char sz[64];
		bb.SetInt(BENCH_COL_ID, r);
		bb.SetString(BENCH_COL_BIZDATE, "20261204");
		bb.SetString(BENCH_COL_BIZTIME, "09300000");
		PDBF_Format(sz, sizeof(sz), "C%06d", (r % 999999) + 1);
		bb.SetString(BENCH_COL_CODE, sz);
		PDBF_Format(sz, sizeof(sz), "ITEM-%04d", r % 10000);
		bb.SetString(BENCH_COL_NAME, sz);
		bb.SetString(BENCH_COL_TYPE, "B");
		bb.SetDouble(BENCH_COL_AMOUNT, 1234.56 + (r % 100) * 0.01);
		bb.SetDouble(BENCH_COL_PRICE, 10.125 + (r % 50) * 0.001);
		bb.SetInt(BENCH_COL_QTY, 100 + r % 900);
		bb.SetDouble(BENCH_COL_BALANCE, 98765.43 - (r % 1000) * 0.1);
		bb.SetString(BENCH_COL_ACCOUNT, "A123456789012345");
		bb.SetString(BENCH_COL_BRANCH, "888888");
		bb.SetString(BENCH_COL_OPERATOR, "13800000000");
		bb.SetString(BENCH_COL_STATUS, "0");
		bb.SetString(BENCH_COL_FLAG, (r % 2) ? "T" : "F");
		bb.SetInt(BENCH_COL_SEQ, r);
		bb.SetString(BENCH_COL_EXT1, "");
		bb.SetString(BENCH_COL_NOTE, "");
	}

	double t0 = BenchNowMs();
	int rc = sf->AppendBatch(bb);
	sf->Flush();
	*pOutMs = BenchNowMs() - t0;

	CDbfManager::Instance().Close(f);
	return rc == CIDbf::DBF_SUCC;
}

static bool WritePerRow(const std::string& dir, int N, double* pOutMs)
{
	std::string f = dir + "/c_perrow.dbf";
	remove(f.c_str());

	SDbfOptions opts;
	opts.eFlushMode = FLUSH_GROUP_COMMIT;

	std::shared_ptr<CDbfSharedFile> sf =
		CDbfManager::Instance().Create(f, DemoFields(), FV_FB3, opts);
	if (!sf) return false;
	sf->SetLastUpdate(26, 12, 4);

	CDbfRowBuilder rb(sf->Schema());

	double t0 = BenchNowMs();
	for (int r = 0; r < N; ++r)
	{
		FillRow(rb, r);
		if (sf->AppendRow(rb) != CIDbf::DBF_SUCC)
		{
			CDbfManager::Instance().Close(f);
			return false;
		}
	}
	sf->Flush();
	*pOutMs = BenchNowMs() - t0;

	CDbfManager::Instance().Close(f);
	return true;
}

static bool ReadAll(const std::string& file, double* pOutMs)
{
	SDbfOptions opts;
	opts.eFlushMode = FLUSH_GROUP_COMMIT;
	opts.eCacheMode = CACHE_FULL;

	std::shared_ptr<CDbfSharedFile> sf = CDbfManager::Instance().Open(file, opts);
	if (!sf) return false;

	std::shared_ptr<const CDbfSchema> schema = sf->Schema();
	const size_t nRec = sf->GetRecNum();
	const size_t nField = schema->FieldCount();
	const size_t BATCH = 10000;
	std::string s;
	volatile size_t sink = 0;

	CDbfBatchReader rd;
	double t0 = BenchNowMs();
	for (size_t base = 0; base < nRec; base += BATCH)
	{
		size_t cnt = ((nRec - base) < BATCH) ? (nRec - base) : BATCH;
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
	*pOutMs = BenchNowMs() - t0;

	CDbfManager::Instance().Close(file);
	(void)sink;
	return true;
}

int main(int argc, char** argv)
{
	if (argc < 2)
	{
		fprintf(stderr, "usage: %s <workdir> [rows]\n", argv[0]);
		return 2;
	}
	std::string dir = argv[1];
	int N = (argc > 2) ? atoi(argv[2]) : 50000;
	if (N < 1) N = 1;
	const int ROUNDS = 3;

	// 写入：批量
	{
		double best = 1e300;
		bool ok = true;
		for (int i = 0; i < ROUNDS && ok; ++i)
		{
			double ms = 0.0;
			if (!WriteBatch(dir, N, &ms)) { ok = false; break; }
			if (ms < best) best = ms;
		}
		BenchReport(IMPL, "write_batch", N, ok ? best : -1.0);
	}

	// 写入：逐行
	{
		double best = 1e300;
		bool ok = true;
		for (int i = 0; i < ROUNDS && ok; ++i)
		{
			double ms = 0.0;
			if (!WritePerRow(dir, N, &ms)) { ok = false; break; }
			if (ms < best) best = ms;
		}
		BenchReport(IMPL, "write_perrow", N, ok ? best : -1.0);
	}

	// 读取：先用 FDBF 生成文件（保证是同一份数据）
	{
		std::string f = dir + "/read_data.dbf";
		// 若文件不存在，用 CDbfSharedFile 自己造
		FILE* p = fopen(f.c_str(), "rb");
		if (p) fclose(p);
		else
		{
			SDbfOptions o;
			std::shared_ptr<CDbfSharedFile> s2 =
				CDbfManager::Instance().Create(f, DemoFields(), FV_FB3, o);
			if (s2)
			{
				s2->SetLastUpdate(26, 12, 4);
				CDbfBatchBuilder b2(s2->Schema());
				b2.Reserve((size_t)N);
				for (int r = 0; r < N; ++r)
				{
					b2.Go((size_t)r);
					char sz[64];
					b2.SetInt(BENCH_COL_ID, r);
					b2.SetString(BENCH_COL_BIZDATE, "20261204");
					b2.SetString(BENCH_COL_BIZTIME, "09300000");
					PDBF_Format(sz, sizeof(sz), "C%06d", (r % 999999) + 1);
					b2.SetString(BENCH_COL_CODE, sz);
					b2.SetString(BENCH_COL_NAME, "ITEM-0000");
					b2.SetString(BENCH_COL_TYPE, "B");
					b2.SetDouble(BENCH_COL_AMOUNT, 1234.56);
					b2.SetDouble(BENCH_COL_PRICE, 10.125);
					b2.SetInt(BENCH_COL_QTY, 100);
					b2.SetDouble(BENCH_COL_BALANCE, 98765.43);
					b2.SetString(BENCH_COL_ACCOUNT, "A123456789012345");
					b2.SetString(BENCH_COL_BRANCH, "888888");
					b2.SetString(BENCH_COL_OPERATOR, "13800000000");
					b2.SetString(BENCH_COL_STATUS, "0");
					b2.SetString(BENCH_COL_FLAG, "T");
					b2.SetInt(BENCH_COL_SEQ, r);
					b2.SetString(BENCH_COL_EXT1, "");
					b2.SetString(BENCH_COL_NOTE, "");
				}
				s2->AppendBatch(b2);
				s2->Flush();
				CDbfManager::Instance().Close(f);
			}
		}

		double best = 1e300;
		bool ok = true;
		for (int i = 0; i < ROUNDS && ok; ++i)
		{
			double ms = 0.0;
			if (!ReadAll(f, &ms)) { ok = false; break; }
			if (ms < best) best = ms;
		}
		BenchReport(IMPL, "read_all", N, ok ? best : -1.0);
	}

	return 0;
}
