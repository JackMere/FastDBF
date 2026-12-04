// 字段定义构造：只在 CPDbf 系（有 TDbfField）的编译单元里 include
#ifndef BENCH_FIELDS_H
#define BENCH_FIELDS_H

#include "bench_common.h"

static inline TDbfField BenchMakeField(const char* n, unsigned char t,
                                       unsigned char l, unsigned char p = 0)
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

static inline std::vector<TDbfField> BenchFields()
{
	std::vector<TDbfField> v;
	for (int i = 0; i < BENCH_COL_COUNT; ++i)
	{
		v.push_back(BenchMakeField(BenchFieldName(i),
			(unsigned char)BenchFieldType(i),
			(unsigned char)BenchFieldLen(i),
			(unsigned char)BenchFieldDec(i)));
	}
	return v;
}

#endif
