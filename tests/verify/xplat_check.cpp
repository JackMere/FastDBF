// 跨平台 DBF 一致性验证程序（放在 $TMPDIR，不进仓库）
// 用法:
//   check <outdir>          生成一组 DBF 并自检
//   check verify <dir>      只读校验该目录里（可能是另一平台生成的）DBF
//
// 覆盖: FB3 / VFP 两种版本、UTF-8 源字面量与 GBK 字面量等价性、字段截断、
//       mmap 只读、模板模式(InitFile + SaveTo)、批量写、Zap/Append、
//       数值格式化、字段名大小写。

#include "../../FDBF.h"

#include <string>
#include <vector>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>

static int g_nFail = 0;

static void Check(bool bCond, const std::string& strMsg)
{
	if (!bCond)
	{
		++g_nFail;
		std::cout << "FAIL: " << strMsg << "\n";
	}
}

// 十六进制转储，便于两个平台直接 diff
static void DumpHex(const std::string& strFile, const std::string& strTitle)
{
	FILE* pFile = fopen(strFile.c_str(), "rb");
	std::cout << "=== " << strTitle << " (" << strFile << ") ===\n";
	if (!pFile)
	{
		std::cout << "  <cannot open>\n";
		++g_nFail;
		return;
	}
	unsigned char buf[16];
	size_t n = 0;
	long lOffset = 0;
	while ((n = fread(buf, 1, sizeof(buf), pFile)) > 0)
	{
		printf("  %06lX: ", lOffset);
		for (size_t i = 0; i < 16; ++i)
		{
			if (i < n) printf("%02X ", buf[i]);
			else       printf("   ");
		}
		printf(" |");
		for (size_t i = 0; i < n; ++i)
		{
			unsigned char c = buf[i];
			printf("%c", (c >= 0x20 && c < 0x7F) ? (char)c : '.');
		}
		printf("|\n");
		lOffset += (long)n;
	}
	if (ferror(pFile))
	{
		std::cout << "  <read error>\n";
		++g_nFail;
	}
	fclose(pFile);
}

static TDbfField MakeField(const char* szName, unsigned char cType, unsigned char cLen, unsigned char cPrec = 0)
{
	TDbfField f;
	size_t nNameLen = strlen(szName);
	if (nNameLen > sizeof(f.szName) - 1)
	{
		nNameLen = sizeof(f.szName) - 1;
	}
	memcpy(f.szName, szName, nNameLen);
	f.cType = cType;
	f.cLength = cLen;
	f.cPrecisionLength = cPrec;
	return f;
}

// "测试中文数据" 的 GBK 字节（12 字节）
static const char* GBK_CSZWSJ = "\xB2\xE2\xCA\xD4\xD6\xD0\xCE\xC4\xCA\xFD\xBE\xDD";
// 同一内容的 UTF-8 字节（18 字节）
static const char* UTF8_CSZWSJ = "\xE6\xB5\x8B\xE8\xAF\x95\xE4\xB8\xAD\xE6\x96\x87\xE6\x95\xB0\xE6\x8D\xAE";

// ---------------------------------------------------------------------------
// 场景 1：基础 DBF（FB3），中文按 UTF-8 字节写入，字段带截断
// ---------------------------------------------------------------------------
static void SceneBasic(const std::string& dir)
{
	std::vector<TDbfField> vecField;
	vecField.push_back(MakeField("CODE", 'C', 10));
	vecField.push_back(MakeField("NAME", 'C', 20));
	vecField.push_back(MakeField("AMOUNT", 'N', 14, 2));
	vecField.push_back(MakeField("CNT", 'N', 8, 0));
	vecField.push_back(MakeField("MEMO", 'C', 8));   // 故意很窄，测跨字符边界截断

	std::string strFile = dir + "/basic_fb3.dbf";
	CPDbf oDbf;
	oDbf.SetLastUpdate(26, 12, 4);   // 固定日期，保证跨平台一致
	Check(oDbf.Create(strFile, vecField, FV_FB3) == CIDbf::DBF_SUCC, "Create basic_fb3");

	Check(oDbf.PrepareAppend(3) == CIDbf::DBF_SUCC, "PrepareAppend basic_fb3");
	// 第 1 行
	oDbf.WriteGo(0);
	oDbf.WriteString("CODE", "A001");
	oDbf.WriteString("NAME", UTF8_CSZWSJ);
	oDbf.WriteDouble("AMOUNT", 1234.5);
	oDbf.WriteInt("CNT", 7);
	// "中文截断测试" 的 UTF-8
	oDbf.WriteString("MEMO", "\xE4\xB8\xAD\xE6\x96\x87\xE6\x88\xAA\xE6\x96\xAD\xE6\xB5\x8B\xE8\xAF\x95");
	// 第 2 行
	oDbf.WriteGo(1);
	oDbf.WriteString("CODE", "B002");
	// "混合 ABC 中文"
	oDbf.WriteString("NAME", "\xE6\xB7\xB7\xE5\x90\x88 ABC \xE4\xB8\xAD\xE6\x96\x87");
	oDbf.WriteDouble("AMOUNT", -0.25);
	oDbf.WriteInt("CNT", -3);
	// "测试中文"
	oDbf.WriteString("MEMO", "\xE6\xB5\x8B\xE8\xAF\x95\xE4\xB8\xAD\xE6\x96\x87");
	// 第 3 行：超长字段，测截断
	oDbf.WriteGo(2);
	oDbf.WriteString("CODE", "C003");
	// "一二三四五六七八九十一二三四五六"
	oDbf.WriteString("NAME", "\xE4\xB8\x80\xE4\xBA\x8C\xE4\xB8\x89\xE5\x9B\x9B\xE4\xBA\x94\xE5\x85\xAD\xE4\xB8\x83\xE5\x85\xAB\xE4\xB9\x9D\xE5\x8D\x81\xE4\xBA\x8C\xE4\xB8\x89\xE5\x9B\x9B\xE4\xBA\x94\xE5\x85\xAD");
	oDbf.WriteDouble("AMOUNT", 0.0);
	oDbf.WriteInt("CNT", 0);
	// "甲乙丙丁戊"
	oDbf.WriteString("MEMO", "\xE7\x94\xB2\xE4\xB9\x99\xE4\xB8\x99\xE4\xB8\x81\xE6\x88\x8A");
	Check(oDbf.WriteCommit() == CIDbf::DBF_SUCC, "WriteCommit basic_fb3");
	Check(oDbf.FileCommit() == CIDbf::DBF_SUCC, "FileCommit basic_fb3");
	oDbf.Close();

	DumpHex(strFile, "basic_fb3");

	// 回读校验：字符串应按 GBK 存盘
	CPDbf oRd;
	Check(oRd.Open(strFile, true) == CIDbf::DBF_SUCC, "Open basic_fb3");
	Check(oRd.GetRecNum() == 3, "GetRecNum basic_fb3");
	Check(oRd.GetFieldNum() == 5, "GetFieldNum basic_fb3");

	std::string s;
	Check(oRd.Read(0, 3) == CIDbf::DBF_SUCC, "Read basic_fb3");
	oRd.ReadGo(0);
	oRd.ReadString("NAME", s);
	std::cout << "  NAME[0] bytes = ";
	for (size_t i = 0; i < s.size(); ++i)
	{
		printf("%02X ", (unsigned char)s[i]);
	}
	printf("\n");
	Check(CIDbf::Trim(s) == std::string(GBK_CSZWSJ), "NAME[0] == GBK 测试中文数据");

	// MEMO[2] 必须是完整汉字边界截断
	oRd.ReadGo(2);
	oRd.ReadString("MEMO", s);
	std::cout << "  MEMO[2] bytes = ";
	for (size_t i = 0; i < s.size(); ++i)
	{
		printf("%02X ", (unsigned char)s[i]);
	}
	printf("\n");
	// "甲乙丙丁戊" GBK: BC D7 D2 D2 B1 FB B6 A1 CE EC
	// 8 字节字段 -> 只能放 4 个汉字: BC D7 D2 D2 B1 FB B6 A1
	Check(s.size() == 8, "MEMO 截断到 8 字节");
	Check(s == std::string("\xBC\xD7\xD2\xD2\xB1\xFB\xB6\xA1", 8), "MEMO 按字符边界截断为完整汉字");

	// 字段名大小写兜底
	Check(oRd.ReadString("name", s) == CIDbf::DBF_SUCC, "小写字段名可查");
	oRd.Close();
}

// ---------------------------------------------------------------------------
// 场景 2：VFP 版本（nHeaderLen 含 263 字节备注区）
// ---------------------------------------------------------------------------
static void SceneVfp(const std::string& dir)
{
	std::vector<TDbfField> vecField;
	vecField.push_back(MakeField("ID", 'N', 6, 0));
	vecField.push_back(MakeField("TXT", 'C', 16));
	std::string strFile = dir + "/vfp_263.dbf";
	CPDbf oDbf;
	oDbf.SetLastUpdate(26, 12, 4);
	Check(oDbf.Create(strFile, vecField, FV_VFP) == CIDbf::DBF_SUCC, "Create vfp_263");
	Check(oDbf.PrepareAppend(2) == CIDbf::DBF_SUCC, "PrepareAppend vfp");
	oDbf.WriteGo(0);
	oDbf.WriteInt("ID", 1);
	// "第一行数据"
	oDbf.WriteString("TXT", "\xE7\xAC\xAC\xE4\xB8\x80\xE8\xA1\x8C\xE6\x95\xB0\xE6\x8D\xAE");
	oDbf.WriteGo(1);
	oDbf.WriteInt("ID", 2);
	oDbf.WriteString("TXT", "second line");
	Check(oDbf.WriteCommit() == CIDbf::DBF_SUCC, "WriteCommit vfp");
	Check(oDbf.FileCommit() == CIDbf::DBF_SUCC, "FileCommit vfp");
	oDbf.Close();
	DumpHex(strFile, "vfp_263");

	// 回读：记录起始偏移必须跳过 263 字节备注区且不重复跳过
	CPDbf oRd;
	Check(oRd.Open(strFile, true) == CIDbf::DBF_SUCC, "Open vfp_263");
	Check(oRd.GetRecNum() == 2, "GetRecNum vfp_263");
	Check(oRd.Read(0, 2) == CIDbf::DBF_SUCC, "Read vfp_263");
	oRd.ReadGo(0);
	Check(oRd.ReadInt("ID") == 1, "vfp ID[0]");
	oRd.ReadGo(1);
	Check(oRd.ReadInt("ID") == 2, "vfp ID[1]");
	oRd.Close();
}

// ---------------------------------------------------------------------------
// 场景 3：模板模式 + SaveTo
// ---------------------------------------------------------------------------
static void SceneTemplate(const std::string& dir)
{
	std::vector<TDbfField> vecField;
	vecField.push_back(MakeField("CODE", 'C', 8));
	vecField.push_back(MakeField("VAL", 'N', 10, 2));
	std::string strTpl = dir + "/tpl_src.dbf";
	CPDbf oTpl;
	oTpl.SetLastUpdate(26, 12, 4);
	Check(oTpl.Create(strTpl, vecField, FV_FB3) == CIDbf::DBF_SUCC, "Create tpl_src");
	Check(oTpl.PrepareAppend(2) == CIDbf::DBF_SUCC, "PrepareAppend tpl");
	oTpl.WriteGo(0);
	oTpl.WriteString("CODE", "AAAA");
	oTpl.WriteDouble("VAL", 1.5);
	oTpl.WriteGo(1);
	oTpl.WriteString("CODE", "BBBB");
	oTpl.WriteDouble("VAL", 2.5);
	oTpl.WriteCommit();
	oTpl.FileCommit();
	oTpl.Close();

	// 载入内存、改数据、SaveTo
	std::string strOut = dir + "/tpl_out.dbf";
	CPDbf oMem;
	oMem.SetLastUpdate(26, 12, 4);
	Check(oMem.InitFile(strTpl) == CIDbf::DBF_SUCC, "InitFile");
	Check(!oMem.IsOpen(), "InitFile 后文件已关闭");
	Check(oMem.WriteGo(0) == CIDbf::DBF_SUCC, "内存模式 WriteGo");
	Check(oMem.WriteString("CODE", "CCCC") == CIDbf::DBF_SUCC, "内存模式 WriteString");
	// 内存模式按记录号直接写（pdbf_FZ.h 新增接口）
	Check(oMem.WriteDouble(1, "VAL", 9.75) == CIDbf::DBF_SUCC, "内存模式 WriteDouble(nRecNo)");
	Check(oMem.SaveTo(strOut) == CIDbf::DBF_SUCC, "SaveTo");
	DumpHex(strOut, "tpl_out");

	CPDbf oRd;
	Check(oRd.Open(strOut, true) == CIDbf::DBF_SUCC, "Open tpl_out");
	Check(oRd.Read(0, 2) == CIDbf::DBF_SUCC, "Read tpl_out");
	oRd.ReadGo(0);
	std::string s;
	oRd.ReadString("CODE", s);
	Check(CIDbf::Trim(s) == "CCCC", "SaveTo 后 CODE[0]");
	double d = 0;
	oRd.ReadGo(1);
	oRd.ReadDouble("VAL", d);
	Check(d > 9.74 && d < 9.76, "SaveTo 后 VAL[1]");
	oRd.Close();
}

// ---------------------------------------------------------------------------
// 场景 4：mmap 只读 + 直接读字段 + Zap + Append
// ---------------------------------------------------------------------------
static void SceneMmapAppend(const std::string& dir)
{
	std::vector<TDbfField> vecField;
	vecField.push_back(MakeField("K", 'C', 12));
	std::string strFile = dir + "/mmap_append.dbf";
	CPDbf oDbf;
	oDbf.SetLastUpdate(26, 12, 4);
	Check(oDbf.Create(strFile, vecField, FV_FB3) == CIDbf::DBF_SUCC, "Create mmap_append");
	Check(oDbf.PrepareAppend(4) == CIDbf::DBF_SUCC, "PrepareAppend mmap");
	for (int i = 0; i < 4; ++i)
	{
		char sz[32];
		PDBF_Format(sz, sizeof(sz), "ROW%03d", i);
		oDbf.WriteGo(i);
		oDbf.WriteString("K", sz);
	}
	oDbf.WriteCommit();
	oDbf.FileCommit();
	oDbf.Close();

	// mmap 只读
	CPDbf oMap;
	Check(oMap.Open(strFile, true, true) == CIDbf::DBF_SUCC, "Open with mmap");
	Check(oMap.GetRecNum() == 4, "mmap GetRecNum");
	Check(oMap.Read(0, 4) == CIDbf::DBF_SUCC, "mmap Read");
	std::string s;
	for (int i = 0; i < 4; ++i)
	{
		oMap.ReadGo(i);
		char sz[32];
		PDBF_Format(sz, sizeof(sz), "ROW%03d", i);
		oMap.ReadString("K", s);
		Check(CIDbf::Trim(s) == sz, "mmap 读行");
	}
	oMap.Close();

	// 文件模式直接读字段（不经过 Read 缓存）
	CPDbf oDirect;
	Check(oDirect.Open(strFile, true) == CIDbf::DBF_SUCC, "Open direct");
	s = oDirect.ReadString(2, "K");
	Check(CIDbf::Trim(s) == "ROW002", "ReadString(nRecNo, name)");
	oDirect.Close();

	// Zap 后再 Append
	CPDbf oZap;
	Check(oZap.Open(strFile, false) == CIDbf::DBF_SUCC, "Open rw for Zap");
	Check(oZap.Zap() == CIDbf::DBF_SUCC, "Zap 返回成功");
	Check(oZap.GetRecNum() == 0, "Zap 后记录数 0");
	Check(oZap.Append(3) == CIDbf::DBF_SUCC, "Append(3)");
	Check(oZap.GetRecNum() == 3, "Append 后记录数 3");
	Check(oZap.FileCommit() == CIDbf::DBF_SUCC, "Append 后 FileCommit");
	oZap.Close();
	DumpHex(strFile, "mmap_append");
}

// ---------------------------------------------------------------------------
// 场景 5：GBK 直传（等价于 MSVC 按本地代码页生成的字面量）
//   与 UTF-8 输入写入的结果必须逐字节相同
// ---------------------------------------------------------------------------
static void SceneGbkLiteral(const std::string& dir)
{
	std::vector<TDbfField> vecField;
	vecField.push_back(MakeField("TXT", 'C', 20));

	const std::string strGbk(GBK_CSZWSJ, 12);
	const std::string strUtf8(UTF8_CSZWSJ, 18);
	Check(strGbk != strUtf8, "GBK 与 UTF-8 表示确实不同");

	const std::string strA = dir + "/charset_gbk.dbf";
	const std::string strB = dir + "/charset_utf8.dbf";
	for (int i = 0; i < 2; ++i)
	{
		CPDbf oDbf;
		oDbf.SetLastUpdate(26, 12, 4);
		Check(oDbf.Create(i == 0 ? strA : strB, vecField, FV_FB3) == CIDbf::DBF_SUCC, "Create charset");
		oDbf.PrepareAppend(1);
		oDbf.WriteGo(0);
		Check(oDbf.WriteString("TXT", i == 0 ? strGbk : strUtf8) == CIDbf::DBF_SUCC, "Write charset");
		oDbf.WriteCommit();
		oDbf.FileCommit();
		oDbf.Close();
	}

	FILE* pA = fopen(strA.c_str(), "rb");
	FILE* pB = fopen(strB.c_str(), "rb");
	Check(pA != NULL && pB != NULL, "打开 charset 文件");
	if (pA && pB)
	{
		std::string sA, sB;
		char buf[512];
		size_t n = 0;
		while ((n = fread(buf, 1, sizeof(buf), pA)) > 0) sA.append(buf, n);
		while ((n = fread(buf, 1, sizeof(buf), pB)) > 0) sB.append(buf, n);
		Check(sA == sB, "GBK 直传与 UTF-8 输入生成相同文件");
	}
	if (pA) fclose(pA);
	if (pB) fclose(pB);

	DumpHex(strA, "charset_gbk");
}

// ---------------------------------------------------------------------------
// 场景 6：校验一个目录里的 DBF（可来自另一平台）
// ---------------------------------------------------------------------------
static void SceneVerifyDir(const std::string& dir)
{
	struct Expect { const char* file; size_t recs; size_t fields; };
	const Expect arr[] = {
		{ "/basic_fb3.dbf",    3, 5 },
		{ "/vfp_263.dbf",      2, 2 },
		{ "/tpl_src.dbf",      2, 2 },
		{ "/tpl_out.dbf",      2, 2 },
		{ "/mmap_append.dbf",  3, 1 },
		{ "/charset_gbk.dbf",  1, 1 },
		{ "/charset_utf8.dbf", 1, 1 },
	};
	for (size_t i = 0; i < sizeof(arr) / sizeof(arr[0]); ++i)
	{
		std::string strFile = dir + arr[i].file;
		CPDbf oDbf;
		Check(oDbf.Open(strFile, true) == CIDbf::DBF_SUCC, std::string("交叉读取 Open ") + arr[i].file);
		if (!oDbf.IsOpen())
		{
			continue;
		}
		Check(oDbf.GetRecNum() == arr[i].recs, std::string("交叉读取记录数 ") + arr[i].file);
		Check(oDbf.GetFieldNum() == arr[i].fields, std::string("交叉读取字段数 ") + arr[i].file);
		if (arr[i].recs > 0)
		{
			Check(oDbf.Read(0, (int)arr[i].recs) == CIDbf::DBF_SUCC,
				std::string("交叉读取 Read ") + arr[i].file);
		}
		oDbf.Close();
	}

	// 内容级校验：basic_fb3 第 0 行 NAME 必须是 GBK 的"测试中文数据"
	CPDbf oRd;
	if (oRd.Open(dir + "/basic_fb3.dbf", true) == CIDbf::DBF_SUCC)
	{
		oRd.Read(0, 3);
		oRd.ReadGo(0);
		std::string s;
		oRd.ReadString("NAME", s);
		Check(CIDbf::Trim(s) == std::string(GBK_CSZWSJ), "交叉读取 NAME == GBK 测试中文数据");
		oRd.Close();
	}
	else
	{
		Check(false, "交叉读取 basic_fb3 Open");
	}

	// mmap 路径交叉验证
	CPDbf oMap;
	if (oMap.Open(dir + "/basic_fb3.dbf", true, true) == CIDbf::DBF_SUCC)
	{
		oMap.Read(0, 3);
		oMap.ReadGo(1);
		std::string s2;
		oMap.ReadString("CODE", s2);
		Check(CIDbf::Trim(s2) == "B002", "交叉读取(mmapped) CODE[1]");
		oMap.Close();
	}
	else
	{
		Check(false, "交叉读取 mmap Open");
	}
}

int main(int argc, char** argv)
{
	// check verify <dir>
	if (argc > 2 && std::string(argv[1]) == "verify")
	{
		std::cout << "verify dir: " << argv[2] << "\n";
		SceneVerifyDir(argv[2]);
		std::cout << (g_nFail == 0 ? "ALL CHECKS PASSED\n" : "SOME CHECKS FAILED\n");
		return g_nFail == 0 ? 0 : 1;
	}

	std::string dir = (argc > 1) ? argv[1] : ".";
	std::cout << "output dir: " << dir << "\n";

	SceneBasic(dir);
	SceneVfp(dir);
	SceneTemplate(dir);
	SceneMmapAppend(dir);
	SceneGbkLiteral(dir);

	std::cout << (g_nFail == 0 ? "ALL CHECKS PASSED\n" : "SOME CHECKS FAILED\n");
	return g_nFail == 0 ? 0 : 1;
}
