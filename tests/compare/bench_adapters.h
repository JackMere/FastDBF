// 实现适配层：把 5 个不同 API 抹平成同一组操作
//
// 每个适配器提供一个 struct，包含：
//   static const char* Name()
//   static bool WriteBatch(dir, N, outMs)     一次批量写入 N 行
//   static bool WritePerRow(dir, N, outMs)    逐行写入 N 行
//   static bool ReadAll(file, outMs)          读全表全部字段
//
// 说明：
//   - CPDbf 系（FDBF/PDbf/FZ）是同一套 API，用一个模板适配。
//   - CDbfSharedFile 是独立 API，单独适配。
//   - 第三方库接口差异大，各自适配。

#ifndef BENCH_ADAPTERS_H
#define BENCH_ADAPTERS_H

#include <string>

// ---------------------------------------------------------------------------
// CPDbf 系通用适配（FDBF.h / PDbf.h / pdbf_FZ.h）
// ---------------------------------------------------------------------------
// 注意：这三份头文件都定义了 CPDbf，不能同时 include，
//      所以本模板只在一个编译单元里实例化，由 -DHDR 决定具体实现。
template <class TDbf>
struct TCpdbfAdapter
{
	static bool WriteBatch(const std::string& dir, int N, double* pOutMs)
	{
		std::string f = dir + "/w_batch.dbf";
		remove(f.c_str());
		TDbf d;
		if (d.Create(f, BenchFields()) != TDbf::DBF_SUCC) return false;

		double t0 = BenchNowMs();
		if (d.PrepareAppend((size_t)N) != TDbf::DBF_SUCC) { d.Close(); return false; }
		for (int r = 0; r < N; ++r) CpdbfWriteRow(d, r, r);
		if (d.WriteCommit() != TDbf::DBF_SUCC) { d.Close(); return false; }
		d.FileCommit();
		*pOutMs = BenchNowMs() - t0;
		d.Close();
		return true;
	}

	static bool WritePerRow(const std::string& dir, int N, double* pOutMs)
	{
		std::string f = dir + "/w_perrow.dbf";
		remove(f.c_str());
		TDbf d;
		if (d.Create(f, BenchFields()) != TDbf::DBF_SUCC) return false;

		double t0 = BenchNowMs();
		for (int r = 0; r < N; ++r)
		{
			if (d.PrepareAppend(1) != TDbf::DBF_SUCC) { d.Close(); return false; }
			CpdbfWriteRow(d, 0, r);
			if (d.WriteCommit() != TDbf::DBF_SUCC) { d.Close(); return false; }
		}
		d.FileCommit();
		*pOutMs = BenchNowMs() - t0;
		d.Close();
		return true;
	}

	static bool ReadAll(const std::string& file, double* pOutMs)
	{
		TDbf d;
		if (d.Open(file, true) != TDbf::DBF_SUCC) return false;

		const size_t nRec = d.GetRecNum();
		const size_t nField = d.GetFieldNum();
		const int BATCH = 10000;
		std::string s;
		volatile size_t sink = 0;

		double t0 = BenchNowMs();
		for (size_t base = 0; base < nRec; base += BATCH)
		{
			int cnt = (int)((nRec - base < (size_t)BATCH) ? (nRec - base) : (size_t)BATCH);
			if (d.Read((int)base, cnt) != TDbf::DBF_SUCC) { d.Close(); return false; }
			for (int i = 0; i < cnt; ++i)
			{
				d.ReadGo(i);
				for (size_t c = 0; c < nField; ++c)
				{
					d.ReadString(c, s);
					sink += s.size();
				}
			}
		}
		*pOutMs = BenchNowMs() - t0;
		d.Close();
		(void)sink;
		return true;
	}

	// 按列号写一行（供上面两个写函数使用）
	static void CpdbfWriteRow(TDbf& d, int iRow, int i)
	{
		char sz[64];
		d.WriteGo(iRow);
		snprintf(sz, sizeof(sz), "%d", i);
		d.WriteString(BENCH_COL_ID, sz);
		d.WriteString(BENCH_COL_BIZDATE, "20261204");
		d.WriteString(BENCH_COL_BIZTIME, "09300000");
		snprintf(sz, sizeof(sz), "C%06d", (i % 999999) + 1);
		d.WriteString(BENCH_COL_CODE, sz);
		snprintf(sz, sizeof(sz), "ITEM-%04d", i % 10000);
		d.WriteString(BENCH_COL_NAME, sz);
		d.WriteString(BENCH_COL_TYPE, "B");
		d.WriteDouble(BENCH_COL_AMOUNT, 1234.56 + (i % 100) * 0.01);
		d.WriteDouble(BENCH_COL_PRICE, 10.125 + (i % 50) * 0.001);
		d.WriteInt(BENCH_COL_QTY, 100 + i % 900);
		d.WriteDouble(BENCH_COL_BALANCE, 98765.43 - (i % 1000) * 0.1);
		d.WriteString(BENCH_COL_ACCOUNT, "A123456789012345");
		d.WriteString(BENCH_COL_BRANCH, "888888");
		d.WriteString(BENCH_COL_OPERATOR, "13800000000");
		d.WriteString(BENCH_COL_STATUS, "0");
		d.WriteString(BENCH_COL_FLAG, (i % 2) ? "T" : "F");
		snprintf(sz, sizeof(sz), "%d", i);
		d.WriteString(BENCH_COL_SEQ, sz);
		d.WriteString(BENCH_COL_EXT1, "");
		d.WriteString(BENCH_COL_NOTE, "");
	}
};

#endif // BENCH_ADAPTERS_H
