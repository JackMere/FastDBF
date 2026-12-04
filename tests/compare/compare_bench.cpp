// 统一对比基准主程序
//
// 用法:
//   compare_bench <workdir> [rows]
//
// 本程序一次只对比一个实现——因为 CPDbf 系三份头文件都定义同名类，
// 无法放进同一编译单元。由 build_compare.sh 分别编译出：
//   cmp_fdbf / cmp_pdbf / cmp_fz / cmp_concurrent / cmp_dbfengine / cmp_dbflib
// 各自输出 CSV 行，再由汇总脚本合并。
//
// 输出格式（每行一条）:
//   RESULT,<实现>,<场景>,<行数>,<耗时ms>,<us/行>,<行/秒>

#include HDR
#include "bench_common.h"
#include "bench_fields.h"
#include "bench_adapters.h"

#include <cstdio>
#include <string>

#ifndef BENCH_IMPL_NAME
#  define BENCH_IMPL_NAME "unknown"
#endif

// 生成供读取测试用的文件
static bool GenerateReadFile(const std::string& file, int N)
{
	remove(file.c_str());
	CPDbf d;
	if (d.Create(file, BenchFields()) != CIDbf::DBF_SUCC) return false;
	if (d.PrepareAppend((size_t)N) != CIDbf::DBF_SUCC) { d.Close(); return false; }
	for (int r = 0; r < N; ++r) TCpdbfAdapter<CPDbf>::CpdbfWriteRow(d, r, r);
	if (d.WriteCommit() != CIDbf::DBF_SUCC) { d.Close(); return false; }
	d.FileCommit();
	d.Close();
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
	const char* impl = BENCH_IMPL_NAME;

	// ---- 写入：批量 ----
	{
		double best = 1e300;
		bool ok = true;
		for (int i = 0; i < ROUNDS && ok; ++i)
		{
			double ms = 0.0;
			if (!TCpdbfAdapter<CPDbf>::WriteBatch(dir, N, &ms)) { ok = false; break; }
			if (ms < best) best = ms;
		}
		BenchReport(impl, "write_batch", N, ok ? best : -1.0);
	}

	// ---- 写入：逐行 ----
	{
		double best = 1e300;
		bool ok = true;
		for (int i = 0; i < ROUNDS && ok; ++i)
		{
			double ms = 0.0;
			if (!TCpdbfAdapter<CPDbf>::WritePerRow(dir, N, &ms)) { ok = false; break; }
			if (ms < best) best = ms;
		}
		BenchReport(impl, "write_perrow", N, ok ? best : -1.0);
	}

	// ---- 读取 ----
	{
		std::string f = dir + "/read_data.dbf";
		if (!GenerateReadFile(f, N))
		{
			BenchReport(impl, "read_all", N, -1.0);
		}
		else
		{
			double best = 1e300;
			bool ok = true;
			for (int i = 0; i < ROUNDS && ok; ++i)
			{
				double ms = 0.0;
				if (!TCpdbfAdapter<CPDbf>::ReadAll(f, &ms)) { ok = false; break; }
				if (ms < best) best = ms;
			}
			BenchReport(impl, "read_all", N, ok ? best : -1.0);
		}
	}

	return 0;
}
