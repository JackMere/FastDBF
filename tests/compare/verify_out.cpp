// 各实现输出文件的一致性验证
//
// 用途：让每个实现把同一份数据写到独立文件名，供逐字节比对与语义解析。
//       由 build_compare.sh 用 -DHDR 分别编译，每个实现产出一个独立 .dbf。
//
// 用法: verify_out <outdir> [rows]
//
// 产物: <outdir>/<实现名>.dbf 与 <outdir>/<实现名>.txt（字段值转储）

#include HDR
#include "bench_common.h"
#include "bench_fields.h"

#include <cstdio>
#include <string>

#ifndef BENCH_IMPL_NAME
#  define BENCH_IMPL_NAME "unknown"
#endif

static void WriteRow(CPDbf& d, int iRow, int i)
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

// 把全部字段值转成文本，便于跨实现做语义比对
static bool DumpValues(const std::string& file, const std::string& outTxt)
{
	CPDbf d;
	if (d.Open(file, true) != CIDbf::DBF_SUCC) return false;

	FILE* fp = fopen(outTxt.c_str(), "wb");
	if (!fp) { d.Close(); return false; }

	const size_t nRec = d.GetRecNum();
	const size_t nField = d.GetFieldNum();
	if (d.Read(0, (int)nRec) != CIDbf::DBF_SUCC) { fclose(fp); d.Close(); return false; }

	std::string s;
	for (size_t r = 0; r < nRec; ++r)
	{
		d.ReadGo((int)r);
		for (size_t c = 0; c < nField; ++c)
		{
			d.ReadString(c, s);
			// 去掉尾部空格，避免定长填充干扰比对
			while (!s.empty() && s[s.size() - 1] == ' ') s.erase(s.size() - 1);
			fprintf(fp, "%zu,%zu,%s\n", r, c, s.c_str());
		}
	}
	fclose(fp);
	d.Close();
	return true;
}

int main(int argc, char** argv)
{
	if (argc < 2) { fprintf(stderr, "usage: %s <outdir> [rows]\n", argv[0]); return 2; }
	std::string dir = argv[1];
	int N = (argc > 2) ? atoi(argv[2]) : 1000;
	if (N < 1) N = 1;
	std::string impl = BENCH_IMPL_NAME;

	std::string file = dir + "/" + impl + ".dbf";
	std::string txt = dir + "/" + impl + ".txt";
	remove(file.c_str());
	remove(txt.c_str());

	// 小规模，便于人工核对与提交到仓库

	CPDbf d;
#ifdef BENCH_HAS_SETDATE
	// 固定"最后更新"日期，排除运行时日期造成的字节差异。
	// 只有合并版 FDBF.h 提供此接口；两份历史版本没有，
	// 它们会用当天日期，因此跨天运行时头部会不同（记录区不受影响）。
	d.SetLastUpdate(26, 12, 4);
#endif
	if (d.Create(file, BenchFields()) != CIDbf::DBF_SUCC)
	{
		fprintf(stderr, "create failed\n");
		return 1;
	}
	if (d.PrepareAppend((size_t)N) != CIDbf::DBF_SUCC)
	{
		fprintf(stderr, "prepare failed\n");
		d.Close();
		return 1;
	}
	for (int r = 0; r < N; ++r) WriteRow(d, r, r);
	if (d.WriteCommit() != CIDbf::DBF_SUCC || d.FileCommit() != CIDbf::DBF_SUCC)
	{
		fprintf(stderr, "commit failed\n");
		d.Close();
		return 1;
	}
	d.Close();

	if (!DumpValues(file, txt))
	{
		fprintf(stderr, "dump failed\n");
		return 1;
	}

	printf("OK,%s,%s\n", impl.c_str(), file.c_str());
	return 0;
}
