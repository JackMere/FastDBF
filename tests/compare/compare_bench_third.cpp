// 第三方库（DBFEngine / dbflib）的对比基准
//
// 与 compare_bench.cpp 输出同样的 CSV 格式。
//
// 用法: compare_bench_third <impl> <workdir> [rows]
//   impl: dbfengine | dbflib

#include "bench_common.h"

#include <cstdio>
#include <string>
#include <vector>

#if defined(USE_DBFENGINE)
#  include "dbf.h"
#elif defined(USE_DBFLIB)
#  include "dbflib.h"
#endif

// ---------------------------------------------------------------------------
// DBFEngine
// ---------------------------------------------------------------------------
#if defined(USE_DBFENGINE)

static const char* IMPL = "DBFEngine";

// DBFEngine 硬编码要求记录起始 = 32 + 32*nFields + 264，
// 只支持 VFP 布局（0x30 + 263 字节备注区）。
// 所以这里用 FDBF 先造一个 VFP 文件，再交给它读写。

static bool WriteBatch(const std::string& dir, int N, double* pOutMs)
{
	// DBFEngine 只能逐条 append，没有批量接口。
	// 为公平起见，"write_batch" 这一项对它标为不支持。
	(void)dir; (void)N; (void)pOutMs;
	return false;
}

static bool WritePerRow(const std::string& dir, int N, double* pOutMs)
{
	std::string f = dir + "/e_append.dbf";
	remove(f.c_str());

	DBF db;
	if (db.create(f.c_str(), BENCH_COL_COUNT) != 0) return false;

	for (int i = 0; i < BENCH_COL_COUNT; ++i)
	{
		fieldDefinition fd;
		memset(&fd, 0, sizeof(fd));
		strncpy(fd.cFieldName, BenchFieldName(i), 10);
		fd.cFieldType = BenchFieldType(i);
		fd.uLength = (unsigned char)BenchFieldLen(i);
		fd.uNumberOfDecimalPlaces = (unsigned char)BenchFieldDec(i);
		if (db.assignField(fd, i) != 0) { db.close(); return false; }
	}

	std::vector<std::string> vals((size_t)BENCH_COL_COUNT);
	char sz[64];

	double t0 = BenchNowMs();
	for (int r = 0; r < N; ++r)
	{
		snprintf(sz, sizeof(sz), "%d", r);
		vals[BENCH_COL_ID] = sz;
		vals[BENCH_COL_BIZDATE] = "20261204";
		vals[BENCH_COL_BIZTIME] = "09300000";
		snprintf(sz, sizeof(sz), "C%06d", (r % 999999) + 1);
		vals[BENCH_COL_CODE] = sz;
		snprintf(sz, sizeof(sz), "ITEM-%04d", r % 10000);
		vals[BENCH_COL_NAME] = sz;
		vals[BENCH_COL_TYPE] = "B";
		snprintf(sz, sizeof(sz), "%.2f", 1234.56 + (r % 100) * 0.01);
		vals[BENCH_COL_AMOUNT] = sz;
		snprintf(sz, sizeof(sz), "%.3f", 10.125 + (r % 50) * 0.001);
		vals[BENCH_COL_PRICE] = sz;
		snprintf(sz, sizeof(sz), "%d", 100 + r % 900);
		vals[BENCH_COL_QTY] = sz;
		snprintf(sz, sizeof(sz), "%.2f", 98765.43 - (r % 1000) * 0.1);
		vals[BENCH_COL_BALANCE] = sz;
		vals[BENCH_COL_ACCOUNT] = "A123456789012345";
		vals[BENCH_COL_BRANCH] = "888888";
		vals[BENCH_COL_OPERATOR] = "13800000000";
		vals[BENCH_COL_STATUS] = "0";
		vals[BENCH_COL_FLAG] = (r % 2) ? "T" : "F";
		snprintf(sz, sizeof(sz), "%d", r);
		vals[BENCH_COL_SEQ] = sz;
		vals[BENCH_COL_EXT1] = "";
		vals[BENCH_COL_NOTE] = "";

		if (db.appendRecord(&vals[0], BENCH_COL_COUNT) != 0) { db.close(); return false; }
	}
	*pOutMs = BenchNowMs() - t0;
	db.close();
	return true;
}

static bool ReadAll(const std::string& file, double* pOutMs)
{
	DBF db;
	if (db.open(file, false) != 0) return false;

	const int nRec = db.GetNumRecords();
	const int nField = db.GetNumFields();
	volatile size_t sink = 0;

	double t0 = BenchNowMs();
	for (int r = 0; r < nRec; ++r)
	{
		if (db.loadRec(r) != 0) { db.close(); return false; }
		for (int c = 0; c < nField; ++c)
		{
			std::string v = db.readField(c);
			sink += v.size();
		}
	}
	*pOutMs = BenchNowMs() - t0;
	db.close();
	(void)sink;
	return true;
}

// ---------------------------------------------------------------------------
// dbflib
// ---------------------------------------------------------------------------
#elif defined(USE_DBFLIB)

static const char* IMPL = "dbflib";

static bool WriteBatch(const std::string& dir, int N, double* pOutMs)
{
	(void)dir; (void)N; (void)pOutMs;
	return false;   // 无写入接口
}

static bool WritePerRow(const std::string& dir, int N, double* pOutMs)
{
	(void)dir; (void)N; (void)pOutMs;
	return false;   // 无写入接口
}

static bool ReadAll(const std::string& file, double* pOutMs)
{
	double t0 = BenchNowMs();
	DBaseFile f;
	try
	{
		f.openFile(file);
	}
	catch (std::exception&)
	{
		return false;
	}
	// openFile 已把全文件读进内存并逐字段分配，
	// 计时包含这次全量加载——这是它唯一的工作方式。
	*pOutMs = BenchNowMs() - t0;
	return true;
}

#endif

// ---------------------------------------------------------------------------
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

	// 读取
	{
		// DBFEngine 硬编码要求记录起始 = 32+32*nFields+264（只认 VFP 布局），
		// 读不了标准 dBASE III。这里让它读自己刚生成的 VFP 文件。
		std::string f;
#if defined(USE_DBFENGINE)
		f = dir + "/e_append.dbf";      // 上面 WritePerRow 产出的 VFP 文件
#else
		f = dir + "/read_data.dbf";     // 标准 dBASE III
#endif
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
