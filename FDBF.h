/*
 * Copyright 2020 Arbboter email:arbboter@gmail.com
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 * http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

/* ===========================================================================
 * FDBF.h —— PDbf.h 与 pdbf_FZ.h 的合并版
 *
 * 合并原则
 *   1. 以 pdbf_FZ.h 的「功能」为主体：InitFile/SaveTo 内存模板模式、
 *      mmap 只读加速、WriteFieldBatch、DBF4 版本、TruncateCharsetSafe、
 *      按记录号直接写数值、动态精度格式化。
 *   2. 吸收 PDbf.h 的「健壮性」补丁：UTF-8 -> GBK 写盘转码、文件名大小写
 *      兼容解析、fopen 短重试 + LastError() 诊断、打开失败必 Close()、
 *      严格校验字段描述符。
 *   3. 修掉两份原文件各自的缺陷（详见各函数处 [FIX] 注释）。
 *
 * 跨平台文件一致性（Windows / WSL Linux 生成的文件逐字节相同）的保证点
 *   A. TDbfHeader / TDbfField 用 #pragma pack(1) 并 static_assert 尺寸；
 *   B. 写盘前把 TDbfField 的内存专用字段（nPosition/nWorkId/szReserved/
 *      cMdxFlag）清零，磁盘布局与标准 dBASE 字段描述符一致；
 *   C. 写字符串统一走 PDBF_Utf8ToGbk()：只要输入是合法 UTF-8 且含非 ASCII，
 *      就一定落成 GBK 字节。这样 MSVC（按本地代码页生成字面量）、
 *      MinGW/GCC（按 UTF-8 生成字面量）、运行时 UTF-8 数据三者写出的字节一致；
 *      已经是 GBK 的数据（非法 UTF-8）原样通过，不会二次转码；
 *   D. 数值格式化统一用 "%*.*f"（宽度=字段长度，精度=字段小数位），
 *      不使用平台相关的默认 "%f"；
 *   E. 创建/更新时间可显式注入（SetLastUpdate），避免"当前日期"造成的
 *      跨平台/跨天差异；
 *   F. mmap 仅用于只读加速，写路径一律 fwrite + fflush，不做 mmap 写，
 *      避免页缓存与 stdio 缓冲混用导致落盘不确定。
 *
 * 平台与编码要求
 *   - MSVC：源文件请存为 UTF-8 with BOM，或加编译选项 /utf-8。
 *   - GCC/Clang：源文件 UTF-8，默认即可。
 *   - POSIX 下需要 iconv（glibc 自带）；没有 iconv.h 时退化为不转码并定义
 *     PDBF_NO_ICONV。
 * =========================================================================== */
#ifndef __F_DBF_H__
#define __F_DBF_H__

#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include <string>
#include <cstring>
#include <vector>
#include <map>
#include <utility>
#include <algorithm>
#include <assert.h>
#include <time.h>
#include <ctype.h>
#include <errno.h>
#include <stdint.h>
#include <cmath>
#include <limits.h>
#include <thread>
#include <chrono>

#ifdef _WIN32
#include <io.h>
#include <windows.h>
#else
#include <unistd.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/mman.h>
#include <dirent.h>
#endif

#define MMax(a, b) ((a) > (b) ? (a) : (b))
#define MMin(a, b) ((a) < (b) ? (a) : (b))

// ---------------------------------------------------------------------------
// 平台适配
// ---------------------------------------------------------------------------
#ifdef _MSC_VER
	// MSVC 的 sprintf_s 是 Annex K 接口；这里统一成 vsnprintf 语义的封装
#	define PDBF_SAFE_VSNPRINTF(buf, n, fmt, ap) _vsnprintf_s(buf, n, _TRUNCATE, fmt, ap)
#else
#	define PDBF_SAFE_VSNPRINTF(buf, n, fmt, ap) vsnprintf(buf, n, fmt, ap)
#endif

// 统一的可变参数格式化（跨平台、带缓冲长度保护）
static inline int PDBF_Format(char* buf, size_t nBufSize, const char* fmt, ...)
{
	if (buf == NULL || nBufSize == 0)
	{
		return -1;
	}
	va_list ap;
	va_start(ap, fmt);
	int nRet = PDBF_SAFE_VSNPRINTF(buf, nBufSize, fmt, ap);
	va_end(ap);
	if (nRet >= 0)
	{
		buf[nBufSize - 1] = '\0';
	}
	return nRet;
}

// 统一的 fopen 包装：MSVC 走 fopen_s，其余走 fopen
static inline int PDBF_Fopen(FILE** ppFile, const char* szPath, const char* szMode)
{
	if (ppFile == NULL || szPath == NULL || szMode == NULL)
	{
		return EINVAL;
	}
	*ppFile = NULL;
#ifdef _MSC_VER
	return fopen_s(ppFile, szPath, szMode);
#else
	*ppFile = fopen(szPath, szMode);
	if (*ppFile != NULL)
	{
		return 0;
	}
	// fopen 失败时 errno 在某些实现里可能仍是 0，给一个明确的兜底值
	const int nErr = errno;
	return nErr != 0 ? nErr : ENOENT;
#endif
}

// 64 位文件定位 / 获取偏移（避免 2GB+ 大文件 long 溢出）
static inline int PDBF_Fseek64(FILE* fp, int64_t offset, int origin)
{
#ifdef _WIN32
	return _fseeki64(fp, offset, origin);
#else
	return fseeko(fp, (off_t)offset, origin);
#endif
}

static inline int64_t PDBF_Ftell64(FILE* fp)
{
#ifdef _WIN32
	return (int64_t)_ftelli64(fp);
#else
	return (int64_t)ftello(fp);
#endif
}

// 跨平台短暂休眠（毫秒）
static inline void PDBF_SleepMs(int nMs)
{
	std::this_thread::sleep_for(std::chrono::milliseconds(nMs));
}

// ---------------------------------------------------------------------------
// 编码：UTF-8 -> GBK（CP936）
// ---------------------------------------------------------------------------
// 源文件是 UTF-8 时，GCC/Clang 的窄字符串字面量是 UTF-8 字节，直接写进 DBF
// 会被下游按 GBK 读成乱码；MSVC 按本地代码页（中文 Windows 即 GBK）生成，
// 本来就合规。为让两个平台写出同样的字节，这里统一在写盘前转一次：
//   - 纯 ASCII / 空串         -> 原样
//   - 非法 UTF-8（视为已 GBK）-> 原样，不会二次转码
//   - 合法 UTF-8 且含非 ASCII  -> 转成 GBK
// 这样 "测试" 无论在哪个平台、以什么源文件编码出现，落盘都是 C2 B2 CA D4。
static inline bool PDBF_IsValidUtf8Str(const std::string& s)
{
	size_t i = 0;
	const size_t n = s.size();
	while (i < n)
	{
		unsigned char c = (unsigned char)s[i];
		if (c < 0x80)
		{
			++i;
			continue;
		}
		size_t nExtra = 0;
		if ((c & 0xE0) == 0xC0)
		{
			if (c < 0xC2) return false;
			nExtra = 1;
		}
		else if ((c & 0xF0) == 0xE0)
		{
			nExtra = 2;
		}
		else if ((c & 0xF8) == 0xF0)
		{
			if (c > 0xF4) return false;
			nExtra = 3;
		}
		else
		{
			return false;
		}
		if (i + nExtra >= n) return false;
		for (size_t k = 1; k <= nExtra; ++k)
		{
			if (((unsigned char)s[i + k] & 0xC0) != 0x80) return false;
		}
		i += nExtra + 1;
	}
	return true;
}

static inline bool PDBF_IsAllAscii(const std::string& s)
{
	for (size_t i = 0; i < s.size(); ++i)
	{
		if ((unsigned char)s[i] >= 0x80) return false;
	}
	return true;
}

#if defined(_WIN32)
// Windows：Win32 API。用 CP936 而不是 CP_ACP，保证系统区域非中文时也一致。
static inline std::string PDBF_Utf8ToGbk(const std::string& s)
{
	if (s.empty() || PDBF_IsAllAscii(s)) return s;
	if (!PDBF_IsValidUtf8Str(s)) return s;

	const int nIn = (int)s.size();
	int nWide = MultiByteToWideChar(CP_UTF8, 0, s.data(), nIn, NULL, 0);
	if (nWide <= 0) return s;
	std::wstring wbuf((size_t)nWide, L'\0');
	if (MultiByteToWideChar(CP_UTF8, 0, s.data(), nIn, &wbuf[0], nWide) != nWide) return s;

	int nOut = WideCharToMultiByte(936, 0, wbuf.data(), nWide, NULL, 0, NULL, NULL);
	if (nOut <= 0) return s;
	std::string out((size_t)nOut, '\0');
	if (WideCharToMultiByte(936, 0, wbuf.data(), nWide, &out[0], nOut, NULL, NULL) != nOut) return s;
	return out;
}
#else
#	if defined(__has_include)
#		if __has_include(<iconv.h>)
#			define PDBF_HAVE_ICONV 1
#			include <iconv.h>
#		endif
#	endif
#	if defined(PDBF_HAVE_ICONV)
static inline std::string PDBF_Utf8ToGbk(const std::string& s)
{
	if (s.empty() || PDBF_IsAllAscii(s)) return s;
	if (!PDBF_IsValidUtf8Str(s)) return s;

	iconv_t cd = iconv_open("GBK", "UTF-8");
	if (cd == (iconv_t)-1) return s;
	size_t nIn = s.size();
	size_t nOut = nIn * 4 + 16;
	std::string strOut(nOut, '\0');
	char* pIn = const_cast<char*>(s.data());
	char* pOut = &strOut[0];
	size_t nRet = iconv(cd, &pIn, &nIn, &pOut, &nOut);
	iconv_close(cd);
	if (nRet == (size_t)-1) return s;
	strOut.resize(strOut.size() - nOut);
	return strOut;
}
#	else
// 没有 iconv：不转码，并显式标记，调用方可据此告警
#		define PDBF_NO_ICONV 1
static inline std::string PDBF_Utf8ToGbk(const std::string& s) { return s; }
#	endif
#endif

// ---------------------------------------------------------------------------
// DBF 文件名大小写兼容解析
// ---------------------------------------------------------------------------
// 代码里 DBF 名大小写混用（"BJSDZ.DBF" / "bjsdz.dbf"），Windows 文件系统不区分
// 大小写一直掩盖着不一致；换到大小写敏感的文件系统（达梦/Linux 部署、大小写
// 敏感的挂载点）就会 fopen 失败。下面按「原样 -> 忽略大小写」匹配，返回盘上
// 真实存在的路径；都找不到则原样返回，交由调用方按原有失败逻辑处理。
static inline bool PDBF_IEqual(const std::string& a, const std::string& b)
{
	if (a.size() != b.size()) return false;
	for (size_t i = 0; i < a.size(); ++i)
	{
		if (tolower((unsigned char)a[i]) != tolower((unsigned char)b[i])) return false;
	}
	return true;
}

static inline std::string PDBF_DirOf(const std::string& path)
{
	size_t pos = path.find_last_of("/\\");
	if (pos == std::string::npos) return std::string();
	return path.substr(0, pos);
}

static inline std::string PDBF_BaseOf(const std::string& path)
{
	size_t pos = path.find_last_of("/\\");
	if (pos == std::string::npos) return path;
	return path.substr(pos + 1);
}

static inline std::string PDBF_FindCaseInsensitive(const std::string& dir, const std::string& name)
{
	if (dir.empty() || name.empty()) return std::string();
#ifdef _WIN32
	(void)dir;
	return name;
#else
	DIR* pDir = opendir(dir.c_str());
	if (pDir == NULL) return std::string();
	std::string found;
	struct dirent* pEnt = NULL;
	while ((pEnt = readdir(pDir)) != NULL)
	{
		if (PDBF_IEqual(pEnt->d_name, name))
		{
			found = pEnt->d_name;
			break;
		}
	}
	closedir(pDir);
	return found;
#endif
}

static inline std::string PDBF_ResolveCase(const std::string& strFile)
{
	std::string dir = PDBF_DirOf(strFile);
	std::string base = PDBF_BaseOf(strFile);
	std::string realBase = PDBF_FindCaseInsensitive(dir, base);
	if (realBase.empty())
	{
		return strFile;
	}
	if (dir.empty())
	{
		return realBase;
	}
	const char cSep = (strFile.find('\\') != std::string::npos && strFile.find('/') == std::string::npos) ? '\\' : '/';
	return dir + cSep + realBase;
}

// ---------------------------------------------------------------------------
// DBF 接口
// ---------------------------------------------------------------------------
class CIDbf
{
public:
	// 错误码
	enum ERetCode
	{
		DBF_SUCC,         // 成功
		DBF_ERROR,        // 错误
		DBF_FILE_ERROR,   // 文件错误
		DBF_PARA_ERROR,   // 参数错误
		DBF_CACHE_ERROR,  // 缓存错误
	};

	// 判断文件是否打开
	virtual bool IsOpen() = 0;

	// 打开文件（bReadOnly=true 时以只读方式打开）
	virtual int Open(const std::string& strFile, bool bReadOnly = true) = 0;

	// 把模板 DBF 的整体内容载入内存（模板模式），随后可脱离文件读写
	// 非纯虚：老实现类无需改动即可继续编译
	virtual int InitFile(const std::string& /*strTemplateFile*/) { return DBF_PARA_ERROR; }

	// 把内存中的 DBF 内容写到目标路径
	virtual int SaveTo(const std::string& /*strTargetFile*/) { return DBF_PARA_ERROR; }

	// 关闭DBF文件
	virtual void Close() = 0;

	// 文件记录行
	virtual size_t GetRecNum() = 0;
	// 字段数
	virtual size_t GetFieldNum() = 0;

	// 直接操作文件，性能低，记录号首行为0
	virtual std::string ReadString(size_t nRecNo, const std::string& strName) = 0;
	virtual int WriteString(size_t nRecNo, const std::string& strName, const std::string& strValue) = 0;
	virtual int ReadField(size_t nRecNo, size_t nCol, std::string& strValue) = 0;
	virtual int Append(size_t nAppendNum) = 0;
	virtual int WriteField(size_t nRecNo, size_t nCol, const std::string& strValue) = 0;

	// 缓存处理，性能高
	// 读取记录行到缓存
	virtual int Read(int nRecNo, int nRecNum) = 0;
	// 设置读指针, 从0开始, 缓存记录行行数
	virtual int ReadGo(int nRec) = 0;
	// 读取字段
	virtual std::string ReadString(const std::string& strName) = 0;
	virtual double ReadDouble(const std::string& strName) = 0;
	virtual int ReadInt(const std::string& strName) = 0;
	virtual long ReadLong(const std::string& strName) = 0;
	virtual int ReadString(const std::string& strName, std::string& strValue) = 0;
	virtual int ReadDouble(const std::string& strName, double& fValue) = 0;
	virtual int ReadInt(const std::string& strName, int& nValue) = 0;
	virtual int ReadLong(const std::string& strName, long& nValue) = 0;
	virtual int ReadString(size_t nCol, std::string& strValue) = 0;
	virtual int ReadDouble(size_t nCol, double& fValue) = 0;
	virtual int ReadInt(size_t nCol, int& nValue) = 0;
	virtual int ReadLong(size_t nCol, long& nValue) = 0;

	// 写文件记录
	// 清空数据
	virtual int Zap() = 0;
	// 申请写入数据
	virtual int PrepareAppend(size_t nRecNum) = 0;
	// 提交写数据数据到文件
	virtual int WriteCommit() = 0;
	// 提交写入的数据到文件
	virtual int FileCommit() = 0;
	// 设置写指针, 从0开始, 缓存记录行行数
	virtual int WriteGo(int nRec) = 0;
	// 根据字段名写字段数据
	virtual int WriteString(const std::string& strName, const std::string& strValue) = 0;
	virtual int WriteDouble(const std::string& strName, double fValue) = 0;
	virtual int WriteInt(const std::string& strName, int nValue) = 0;
	virtual int WriteLong(const std::string& strName, long long nValue) = 0;
	// 根据索引写
	virtual int WriteString(size_t nCol, const std::string& strValue) = 0;
	virtual int WriteDouble(size_t nCol, double fValue) = 0;
	virtual int WriteInt(size_t nCol, int nValue) = 0;
	virtual int WriteLong(size_t nCol, long long nValue) = 0;

	// 字符串函数
	static std::string Ltrim(const std::string& s)
	{
		size_t nPos = 0;
		for (nPos = 0; nPos < s.size(); nPos++)
		{
			if (!isspace((unsigned char)s[nPos]))
			{
				break;
			}
		}
		return s.substr(nPos);
	}
	static std::string Rtrim(const std::string& s)
	{
		size_t nPos = 0;
		for (nPos = s.size(); nPos > 0; nPos--)
		{
			if (!isspace((unsigned char)s[nPos - 1]))
			{
				break;
			}
		}
		return s.substr(0, nPos);
	}
	static std::string Trim(const std::string& s)
	{
		return Ltrim(Rtrim(s));
	}

	// 按目标编码（GBK/GB18030）的字符边界安全截断
	// DBF 字段长度按字节计；中文占 2 字节（GB18030 四字节字符占 4 字节）。
	// 直接按字节截会切在双字节字符中间，落盘就是半个汉字，下游显示为乱码。
	static std::string TruncateCharsetSafe(const std::string& s, size_t nMaxBytes)
	{
		size_t nPos = 0;
		while (nPos < s.size())
		{
			const unsigned char c = static_cast<unsigned char>(s[nPos]);
			size_t nCharLen = 1;
			if (c >= 0x81 && c <= 0xFE)
			{
				const bool bHas2nd = (nPos + 1 < s.size());
				const unsigned char c2 = bHas2nd ? static_cast<unsigned char>(s[nPos + 1]) : 0;
				if (bHas2nd && c2 >= 0x30 && c2 <= 0x39)
				{
					// 四字节（GB18030）字符被截断时整体丢弃
					if (nPos + 3 >= s.size())
					{
						return s.substr(0, nPos);
					}
					nCharLen = 4;
				}
				else if (bHas2nd && c2 >= 0x40 && c2 <= 0xFE && c2 != 0x7F)
				{
					nCharLen = 2;
				}
				else
				{
					// 末尾缺字节或次字节非法，无法确定字符边界，丢弃剩余
					return s.substr(0, nPos);
				}
			}
			if (nPos + nCharLen > nMaxBytes)
			{
				return s.substr(0, nPos);
			}
			nPos += nCharLen;
		}
		return s;
	}

public:
	virtual ~CIDbf() {}
};

// ---------------------------------------------------------------------------
// DBF 文件类型
// ---------------------------------------------------------------------------
enum EFV
{
	FV_NS = 0x00,       // 不确定的文件类型
	FV_FB2 = 0x02,      // FoxBASE
	FV_FB3 = 0x03,      // FoxBASE + / Dbase III plus, no memo
	FV_VFP = 0x30,      // Visual FoxPro
	FV_VFPAI = 0x31,    // Visual FoxPro, autoincrement enabled
	FV_D4TABLE = 0x43,  // dBASE IV SQL table files, no memo
	FV_D4FILE = 0x63,   // dBASE IV SQL system files, no memo
	FV_MD3P = 0x83,     // FoxBASE + / dBASE III PLUS, with memo
	FV_MD4 = 0x8B,      // dBASE IV with memo
	FV_MD4TABLE = 0xCB, // dBASE IV SQL table files, with memo
	FV_MFP2 = 0xF5,     // FoxPro 2.x(or earlier) with memo
	FV_FP = 0xFB,       // FoxBASE

	// 兼容 pdbf_FZ.h 里引入的别名。
	// [FIX] 原 pdbf_FZ.h 把 FV_DBF4 定义成 0x30，与 FV_VFP 同值，
	//       导致 Create 里 "nVersion == FV_DBF4 || nVersion == FV_VFP" 是
	//       同一个条件、语义混乱。这里明确写成别名，不再制造第二个常量。
	FV_DBF4 = FV_VFP,        // dBASE IV / Visual FoxPro（无备注字段）
	FV_DBF4_MEMO = FV_VFPAI, // dBASE IV / Visual FoxPro（带备注字段）
};

// ---------------------------------------------------------------------------
// 头部备注区规则
// ---------------------------------------------------------------------------
// VFP/VFPAI 的 263 字节备注描述区已计入 nHeaderLen，记录起始偏移不再额外跨过；
// MD3P/MD4/MD4TABLE/MFP2 的 263 字节在 nHeaderLen 之外，需要额外跨过。
static inline size_t PDBF_HeaderPad(char cVer)
{
	if (cVer == FV_VFP || cVer == FV_VFPAI)
	{
		return 263;
	}
	return 0;
}

static inline size_t PDBF_RemarkSkip(char cVer)
{
	if (cVer == FV_MD3P || cVer == FV_MD4 || cVer == FV_MD4TABLE || cVer == FV_MFP2)
	{
		return 263;
	}
	return 0;
}

// ---------------------------------------------------------------------------
// DBF 头（32 字节）
// ---------------------------------------------------------------------------
#pragma pack(push, 1)
class TDbfHeader
{
public:
	char            cVer;           // 版本标志
	unsigned char   cYy;            // 最后更新年
	unsigned char   cMm;            // 最后更新月
	unsigned char   cDd;            // 最后更新日
	unsigned int    nRecNum;        // 文件包含的总记录数
	unsigned short  nHeaderLen;     // 文件头长度
	unsigned short  nRecLen;        // 记录长度
	char            szReserved[20]; // 保留

	TDbfHeader()
	{
		cVer = FV_NS;
		cYy = 0;
		cMm = 0;
		cDd = 0;
		nRecNum = 0;
		nHeaderLen = 0;
		nRecLen = 0;
		memset(szReserved, 0, sizeof(szReserved));
	}
};
#pragma pack(pop)
static_assert(sizeof(TDbfHeader) == 32, "TDbfHeader must be 32 bytes");

// ---------------------------------------------------------------------------
// 字段描述符（32 字节，标准 dBASE 布局）
// ---------------------------------------------------------------------------
// [FIX] nPosition 由 unsigned short 放宽为 unsigned int，避免记录长度
//       > 65535 的宽表偏移溢出。
// 注意：nPosition/nWorkId/szReserved/cMdxFlag 都是内存专用，写盘前清零，
//       保证两个平台生成的文件逐字节相同。
#pragma pack(push, 1)
class TDbfField
{
public:
	// 字段名
	char szName[11];
	// 字段类型，是ASCII码值
	// B-二进制 C-字符型 D-日期类型YYYYMMDD G-各种字符 N-数值型 L-逻辑型 M-备注
	unsigned char cType;
	// 字段数据地址（本程序在打开文件时填入该字段的实际偏移值；写盘时置 0）
	unsigned int nPosition;
	// 记录项长度，二进制型
	unsigned char cLength;
	// 记录项的精度，二进制型
	unsigned char cPrecisionLength;
	// 保留字节
	unsigned short nReserved1;
	// 工作区ID（写盘时置 0）
	unsigned int nWorkId;
	// 保留字节
	char szReserved[7];
	// MDX 标识
	char cMdxFlag;

	TDbfField()
	{
		memset(szName, 0, sizeof(szName));
		cType = 0;
		nPosition = 0;
		cLength = 0;
		cPrecisionLength = 0;
		nReserved1 = 0;
		nWorkId = 0;
		memset(szReserved, 0, sizeof(szReserved));
		cMdxFlag = 0;
	}
};
#pragma pack(pop)
static_assert(sizeof(TDbfField) == 32, "TDbfField must be 32 bytes");

// 写盘用的字段描述符副本：清掉所有内存专用字段
static inline TDbfField PDBF_MakeDiskField(const TDbfField& f)
{
	TDbfField d = f;
	d.nPosition = 0;
	d.nReserved1 = 0;
	d.nWorkId = 0;
	memset(d.szReserved, 0, sizeof(d.szReserved));
	d.cMdxFlag = 0;
	return d;
}

// ---------------------------------------------------------------------------
// 记录行缓存
// ---------------------------------------------------------------------------
class CRecordBuf
{
public:
	CRecordBuf(size_t nRecCapacity, size_t nRecLen)
	{
		m_nRecNum = 0;
		m_nRecCapacity = nRecCapacity;
		m_nRecLen = nRecLen;
		m_nCurRec = 0;
		size_t nSize = m_nRecCapacity * m_nRecLen;
		m_pBuf = nSize ? new char[nSize] : NULL;
		if (m_pBuf)
		{
			memset(m_pBuf, ' ', nSize);
		}
	}
	~CRecordBuf()
	{
		delete[] m_pBuf;
		m_pBuf = NULL;
	}

	// 返回记录数
	inline size_t Size() { return m_nRecNum; }

	// 数据区有效内存大小
	inline size_t DataSize() { return m_nRecNum * m_nRecLen; }

	// [FIX] 原实现的 Push 把数据 memcpy 到缓冲开头、且不推进 m_nRecNum，
	//       等于覆盖第一行。改为真正的尾部追加。
	inline bool Push(const char* pRec, size_t nNum)
	{
		if (pRec == NULL || nNum == 0 || m_pBuf == NULL)
		{
			return false;
		}
		if (nNum + m_nRecNum > m_nRecCapacity)
		{
			return false;
		}
		memcpy(m_pBuf + m_nRecNum * m_nRecLen, pRec, nNum * m_nRecLen);
		m_nRecNum += nNum;
		return true;
	}

	// 获取记录行
	char* At(size_t nIdx)
	{
		if (nIdx >= m_nRecNum || m_pBuf == NULL)
		{
			return NULL;
		}
		return &m_pBuf[nIdx * m_nRecLen];
	}

	// 修改对象大小
	void Resize(size_t nNum)
	{
		if (nNum < m_nRecCapacity)
		{
			m_nRecCapacity = nNum;
		}
		if (nNum < m_nRecNum)
		{
			m_nRecNum = nNum;
		}
		if (nNum > m_nRecCapacity)
		{
			char* pBuf = new char[nNum * m_nRecLen];
			memset(pBuf, 0, nNum * m_nRecLen);
			if (m_pBuf)
			{
				memcpy(pBuf, m_pBuf, m_nRecCapacity * m_nRecLen);
			}
			m_nRecCapacity = nNum;
			// [FIX] 原实现用 delete（而非 delete[]）释放 new char[]，未定义行为
			delete[] m_pBuf;
			m_pBuf = pBuf;
		}
	}

	// 是否为空
	bool IsEmpty() { return m_nRecNum == 0; }
	// 返回缓存容量
	size_t BufSize() { return m_nRecCapacity * m_nRecLen; }

	// 设置当前行，从0开始
	inline bool ReadGo(size_t nRec)
	{
		if (nRec >= m_nRecNum)
		{
			return false;
		}
		m_nCurRec = nRec;
		return true;
	}
	// 设置当前行，从0开始
	inline bool WriteGo(size_t nRec)
	{
		if (nRec >= m_nRecCapacity)
		{
			return false;
		}
		m_nCurRec = nRec;
		m_nRecNum = MMax(nRec + 1, m_nRecNum);
		return true;
	}
	inline void WriteReset()
	{
		m_nCurRec = 0;
		m_nRecNum = 0;
	}

	// 获取当前行数据
	char* GetCurRow()
	{
		if (m_pBuf == NULL)
		{
			return NULL;
		}
		return m_pBuf + m_nCurRec * m_nRecLen;
	}

	// 返回数据
	inline char* Data() { return m_pBuf; }
	inline size_t& RecNum() { return m_nRecNum; }
	inline size_t  RecLen() { return m_nRecLen; }
	inline size_t  CurRec() { return m_nCurRec; }

private:
	// 当前记录数
	size_t m_nRecNum;
	// 每条记录长度
	size_t m_nRecLen;
	// 可容纳记录数
	size_t m_nRecCapacity;
	// 数据
	char* m_pBuf;
	// 当前数据行
	size_t m_nCurRec;
};

// ---------------------------------------------------------------------------
// 高性能零分配字段映射表 & 格式化/解析辅助函数
// ---------------------------------------------------------------------------
class CDbfFieldMap
{
public:
	struct Slot
	{
		uint64_t hash;
		size_t   index;
	};

	void Clear()
	{
		m_slots.clear();
		m_mask = 0;
	}

	void Build(const std::vector<TDbfField>& vecField)
	{
		m_slots.clear();
		m_mask = 0;
		if (vecField.empty())
		{
			return;
		}
		size_t nNeed = vecField.size() * 4;
		size_t nCap = 32;
		while (nCap < nNeed)
		{
			nCap <<= 1;
		}
		Slot empty;
		empty.hash = 0;
		empty.index = (size_t)-1;
		m_slots.assign(nCap, empty);
		m_mask = nCap - 1;

		for (size_t i = 0; i < vecField.size(); ++i)
		{
			const char* pName = vecField[i].szName;
			size_t nLen = FieldNameLen(pName);
			uint64_t h = HashUpper(pName, nLen);
			size_t pos = (size_t)h & m_mask;
			while (m_slots[pos].index != (size_t)-1)
			{
				if (m_slots[pos].hash == h &&
					NameEqualsUpper(vecField[m_slots[pos].index].szName, pName, nLen))
				{
					// 保持 std::map::insert 语义：同名保留首个索引
					break;
				}
				pos = (pos + 1) & m_mask;
			}
			if (m_slots[pos].index == (size_t)-1)
			{
				m_slots[pos].hash = h;
				m_slots[pos].index = i;
			}
		}
	}

	inline size_t Find(const char* pName, size_t nLen, const std::vector<TDbfField>& vecField) const
	{
		if (m_slots.empty() || pName == NULL || nLen == 0 || nLen > sizeof(((TDbfField*)0)->szName))
		{
			return (size_t)-1;
		}
		uint64_t h = HashUpper(pName, nLen);
		size_t pos = (size_t)h & m_mask;
		while (m_slots[pos].index != (size_t)-1)
		{
			if (m_slots[pos].hash == h &&
				NameEqualsUpper(vecField[m_slots[pos].index].szName, pName, nLen))
			{
				return m_slots[pos].index;
			}
			pos = (pos + 1) & m_mask;
		}
		return (size_t)-1;
	}

	inline size_t Find(const std::string& strName, const std::vector<TDbfField>& vecField) const
	{
		return Find(strName.data(), strName.size(), vecField);
	}

private:
	static inline size_t FieldNameLen(const char* p)
	{
		size_t n = 0;
		const size_t nMax = sizeof(((TDbfField*)0)->szName);
		while (n < nMax && p[n] != '\0')
		{
			++n;
		}
		return n;
	}

	static inline unsigned char ToUpperAscii(unsigned char c)
	{
		return (c >= 'a' && c <= 'z') ? (unsigned char)(c - ('a' - 'A')) : c;
	}

	static inline uint64_t HashUpper(const char* p, size_t nLen)
	{
		uint64_t h = 14695981039346656037ULL;
		for (size_t i = 0; i < nLen; ++i)
		{
			h ^= (uint64_t)ToUpperAscii((unsigned char)p[i]);
			h *= 1099511628211ULL;
		}
		return h;
	}

	static inline bool NameEqualsUpper(const char* pFieldName, const char* pQuery, size_t nQueryLen)
	{
		const size_t nFieldLen = FieldNameLen(pFieldName);
		if (nFieldLen != nQueryLen)
		{
			return false;
		}
		for (size_t i = 0; i < nQueryLen; ++i)
		{
			if (ToUpperAscii((unsigned char)pFieldName[i]) != ToUpperAscii((unsigned char)pQuery[i]))
			{
				return false;
			}
		}
		return true;
	}

	std::vector<Slot> m_slots;
	size_t            m_mask;
};

static inline void PDBF_FillFieldRaw(
	char* pField, size_t nFieldLen,
	const char* pData, size_t nDataLen,
	char cBlank, bool bAutoCharset)
{
	if (pField == NULL || nFieldLen == 0)
	{
		return;
	}
	if (pData == NULL || nDataLen == 0)
	{
		memset(pField, cBlank, nFieldLen);
		return;
	}
	bool bAllAscii = true;
	for (size_t i = 0; i < nDataLen; ++i)
	{
		if ((unsigned char)pData[i] >= 0x80)
		{
			bAllAscii = false;
			break;
		}
	}
	if (bAllAscii)
	{
		size_t nCopy = nDataLen < nFieldLen ? nDataLen : nFieldLen;
		if (nCopy > 0)
		{
			memcpy(pField, pData, nCopy);
		}
		if (nCopy < nFieldLen)
		{
			memset(pField + nCopy, cBlank, nFieldLen - nCopy);
		}
		return;
	}

	std::string strVal(pData, nDataLen);
	std::string strBytes = bAutoCharset ? PDBF_Utf8ToGbk(strVal) : strVal;
	std::string strSafe = CIDbf::TruncateCharsetSafe(strBytes, nFieldLen);
	size_t nCopy = strSafe.size() < nFieldLen ? strSafe.size() : nFieldLen;
	if (nCopy > 0)
	{
		memcpy(pField, strSafe.data(), nCopy);
	}
	if (nCopy < nFieldLen)
	{
		memset(pField + nCopy, cBlank, nFieldLen - nCopy);
	}
}

static inline size_t PDBF_FastFormatUIntToBuf(char* pOut, uint64_t uv)
{
	static const char kDigits[201] =
		"0001020304050607080910111213141516171819"
		"2021222324252627282930313233343536373839"
		"4041424344454647484950515253545556575859"
		"6061626364656667686970717273747576777879"
		"8081828384858687888990919293949596979899";
	char rev[32];
	size_t n = 0;
	while (uv >= 100ULL)
	{
		const unsigned q = (unsigned)(uv % 100ULL);
		uv /= 100ULL;
		rev[n++] = kDigits[q * 2 + 1];
		rev[n++] = kDigits[q * 2];
	}
	if (uv >= 10ULL)
	{
		const unsigned q = (unsigned)uv;
		rev[n++] = kDigits[q * 2 + 1];
		rev[n++] = kDigits[q * 2];
	}
	else
	{
		rev[n++] = (char)('0' + (int)uv);
	}
	for (size_t i = 0; i < n; ++i)
	{
		pOut[i] = rev[n - 1 - i];
	}
	return n;
}

static inline size_t PDBF_FastFormatIntToBuf(char* pOut, long long val)
{
	size_t pos = 0;
	uint64_t uv = 0;
	if (val < 0)
	{
		pOut[pos++] = '-';
		uv = 0ULL - (uint64_t)val;
	}
	else
	{
		uv = (uint64_t)val;
	}
	pos += PDBF_FastFormatUIntToBuf(pOut + pos, uv);
	return pos;
}

static inline void PDBF_FastIntToField(char* pField, size_t nFieldLen, long long val, char cBlank)
{
	if (pField == NULL || nFieldLen == 0)
	{
		return;
	}
	char buf[32];
	size_t len = PDBF_FastFormatIntToBuf(buf, val);
	size_t nCopy = len < nFieldLen ? len : nFieldLen;
	if (nCopy > 0)
	{
		memcpy(pField, buf, nCopy);
	}
	if (nCopy < nFieldLen)
	{
		memset(pField + nCopy, cBlank, nFieldLen - nCopy);
	}
}

static inline void PDBF_FastDoubleToField(
	char* pField, size_t nFieldLen, int nPrec, double fValue, char cBlank)
{
	if (pField == NULL || nFieldLen == 0)
	{
		return;
	}
	if (nPrec >= 0 && nPrec <= 6 && std::isfinite(fValue))
	{
		static const double kPow10[7] = { 1.0, 1e1, 1e2, 1e3, 1e4, 1e5, 1e6 };
		const double absVal = std::fabs(fValue);
		const double scaled = absVal * kPow10[nPrec];
		if (scaled < 4.5e15)
		{
			const double fl = std::floor(scaled);
			const double frac = scaled - fl;
			if (frac < 0.499999 || frac > 0.500001)
			{
				const uint64_t iv = (uint64_t)fl + (frac > 0.500001 ? 1ULL : 0ULL);
				const bool bNeg = std::signbit(fValue) != 0;
				if (!(bNeg && iv == 0ULL))
				{
					char digits[32];
					const size_t nDig = PDBF_FastFormatUIntToBuf(digits, iv);
					char body[64];
					size_t bn = 0;
					if (bNeg)
					{
						body[bn++] = '-';
					}
					if (nPrec == 0)
					{
						memcpy(body + bn, digits, nDig);
						bn += nDig;
					}
					else
					{
						const int nIntPart = (int)nDig - nPrec;
						if (nIntPart <= 0)
						{
							body[bn++] = '0';
							body[bn++] = '.';
							for (int k = 0; k < -nIntPart; ++k)
							{
								body[bn++] = '0';
							}
							memcpy(body + bn, digits, nDig);
							bn += nDig;
						}
						else
						{
							memcpy(body + bn, digits, (size_t)nIntPart);
							bn += (size_t)nIntPart;
							body[bn++] = '.';
							memcpy(body + bn, digits + nIntPart, (size_t)nPrec);
							bn += (size_t)nPrec;
						}
					}
					if (bn <= nFieldLen)
					{
						const size_t pad = nFieldLen - bn;
						if (pad > 0)
						{
							memset(pField, cBlank, pad);
						}
						memcpy(pField + pad, body, bn);
					}
					else
					{
						memcpy(pField, body, nFieldLen);
					}
					return;
				}
			}
		}
	}
	char szBuf[512] = { 0 };
	PDBF_Format(szBuf, sizeof(szBuf), "%*.*f", (int)nFieldLen, nPrec, fValue);
	PDBF_FillFieldRaw(pField, nFieldLen, szBuf, strlen(szBuf), cBlank, false);
}

static inline long PDBF_FastParseLong(const char* p, size_t nLen)
{
	if (p == NULL || nLen == 0)
	{
		return 0L;
	}
	size_t i = 0;
	while (i < nLen)
	{
		unsigned char c = (unsigned char)p[i];
		if (c == ' ' || (c >= '\t' && c <= '\r'))
		{
			++i;
		}
		else
		{
			break;
		}
	}
	if (i >= nLen)
	{
		return 0L;
	}
	bool bNeg = false;
	if (p[i] == '-')
	{
		bNeg = true;
		++i;
	}
	else if (p[i] == '+')
	{
		++i;
	}
	unsigned long long acc = 0;
	while (i < nLen)
	{
		unsigned char c = (unsigned char)p[i];
		if (c < '0' || c > '9')
		{
			break;
		}
		acc = acc * 10ULL + (unsigned long long)(c - '0');
		++i;
	}
	return bNeg ? (long)(-(long long)acc) : (long)acc;
}

static inline int PDBF_FastParseInt(const char* p, size_t nLen)
{
	return (int)PDBF_FastParseLong(p, nLen);
}

static inline double PDBF_FastParseDouble(const char* p, size_t nLen)
{
	if (p == NULL || nLen == 0)
	{
		return 0.0;
	}
	size_t i = 0;
	while (i < nLen)
	{
		unsigned char c = (unsigned char)p[i];
		if (c == ' ' || (c >= '\t' && c <= '\r'))
		{
			++i;
		}
		else
		{
			break;
		}
	}
	if (i >= nLen)
	{
		return 0.0;
	}
	bool bNeg = false;
	if (p[i] == '-')
	{
		bNeg = true;
		++i;
	}
	else if (p[i] == '+')
	{
		++i;
	}
	uint64_t mant = 0;
	int sigDigits = 0;
	int fracDigits = 0;
	bool bSawDot = false;
	bool bSawDigit = false;
	bool bNeedFallback = false;

	while (i < nLen)
	{
		unsigned char c = (unsigned char)p[i];
		if (c >= '0' && c <= '9')
		{
			bSawDigit = true;
			if (mant != 0 || c != '0')
			{
				++sigDigits;
				if (sigDigits > 18)
				{
					bNeedFallback = true;
					break;
				}
			}
			mant = mant * 10ULL + (uint64_t)(c - '0');
			if (bSawDot)
			{
				++fracDigits;
				if (fracDigits > 18)
				{
					bNeedFallback = true;
					break;
				}
			}
			++i;
		}
		else if (c == '.' && !bSawDot)
		{
			bSawDot = true;
			++i;
		}
		else if (c == 'e' || c == 'E')
		{
			bNeedFallback = true;
			break;
		}
		else
		{
			break;
		}
	}

	if (bNeedFallback)
	{
		char buf[256];
		size_t nCopy = nLen < sizeof(buf) - 1 ? nLen : sizeof(buf) - 1;
		memcpy(buf, p, nCopy);
		buf[nCopy] = '\0';
		return strtod(buf, NULL);
	}
	if (!bSawDigit)
	{
		return 0.0;
	}
	static const double kPow10[19] = {
		1e0,  1e1,  1e2,  1e3,  1e4,  1e5,  1e6,  1e7,  1e8,  1e9,
		1e10, 1e11, 1e12, 1e13, 1e14, 1e15, 1e16, 1e17, 1e18
	};
	double val = (fracDigits == 0) ? (double)mant : ((double)mant / kPow10[fracDigits]);
	return bNeg ? -val : val;
}

// ---------------------------------------------------------------------------
// CPDbf
// ---------------------------------------------------------------------------
class CPDbf : public CIDbf
{
public:
	CPDbf()
		: m_cBlank(' ')
	{
		m_pFile = NULL;
		m_nRemarkLen = 0;
		m_nCurRec = 0;
		m_pWriteBuf = NULL;
		m_pReadBuf = NULL;
		m_bReadOnly = true;
		m_bUseMMap = false;
		m_pMMapBase = NULL;
		m_nMMapSize = 0;
#ifdef _WIN32
		m_hFileMap = NULL;
		m_hFileMapView = NULL;
#else
		m_nFileDesc = -1;
		m_pMMapAddr = NULL;
#endif
		m_bAutoCharset = true;
		m_bAutoDate = true;
		m_tLastDateSec = (time_t)-1;
		m_cCachedYear = 0;
		m_cCachedMonth = 0;
		m_cCachedDay = 0;

		int nY = 0, nM = 0, nD = 0;
		GetCurDate(nY, nM, nD);
		m_cYear = (unsigned char)nY;
		m_cMonth = (unsigned char)nM;
		m_cDay = (unsigned char)nD;
	}
	~CPDbf()
	{
		Close();
	}

	// 判断文件是否打开
	inline bool IsOpen() { return m_pFile != NULL; }

	// 最近一次 Open / 操作失败的原因（供上层日志输出，便于现场定位）
	inline const std::string& LastError() const { return m_strLastError; }

	// 写字符串时是否自动把 UTF-8 转成 GBK（默认开启）
	// 关闭后按字节原样写入，仅当调用方已保证输入就是 GBK 时才应关闭。
	inline void SetAutoCharset(bool bEnable) { m_bAutoCharset = bEnable; }

	// 创建/追加时是否自动用当前日期填"最后更新"。
	// 关闭后使用 SetLastUpdate 设定的日期；跨平台对拍文件时需要关闭。
	inline void SetAutoDate(bool bEnable) { m_bAutoDate = bEnable; if (bEnable) { int y, m, d; GetCurDate(y, m, d); m_cYear = (unsigned char)y; m_cMonth = (unsigned char)m; m_cDay = (unsigned char)d; } }

	// 显式设置"最后更新"日期（年月日，2 位年）
	inline void SetLastUpdate(int nYear2, int nMonth, int nDay)
	{
		m_bAutoDate = false;
		m_cYear = (unsigned char)nYear2;
		m_cMonth = (unsigned char)nMonth;
		m_cDay = (unsigned char)nDay;
	}

	// 获取字段信息
	std::vector<TDbfField> GetField() { return m_vecField; }
	inline size_t GetFieldIndex(const std::string& strField) const
	{
		return m_oFieldMap.Find(strField, m_vecField);
	}
	inline size_t FindField(const char* szName, size_t nLen) const
	{
		return m_oFieldMap.Find(szName, nLen, m_vecField);
	}

	// 打开文件（只读 / 读写），不使用 mmap
	virtual int Open(const std::string& strFile, bool bReadOnly = true) override
	{
		return Open(strFile, bReadOnly, false);
	}

	// 打开文件（可选只读 mmap 加速）
	// 说明：mmap 仅在 bReadOnly=true 时启用。可写模式下写入路径统一走
	//       fwrite + fflush，避免页缓存与 stdio 缓冲混用导致落盘不确定。
	int Open(const std::string& strFile, bool bReadOnly, bool bUseMMap)
	{
		if (IsOpen())
		{
			return DBF_SUCC;
		}
		m_bReadOnly = bReadOnly;
		m_bUseMMap = bUseMMap && bReadOnly;
		m_strLastError.clear();

		// 大小写兼容
		std::string strRealFile = PDBF_ResolveCase(strFile);

		// 偶发 fopen 失败多由瞬时占用引起（杀毒扫描、索引服务、他人持有句柄），
		// 短重试即可恢复；仍失败才判定为真错误，并保留 errno 供上层打印。
		const int MAX_TRY = 3;
		int nErr = 0;
		for (int i = 0; i < MAX_TRY; ++i)
		{
			nErr = PDBF_Fopen(&m_pFile, strRealFile.c_str(), bReadOnly ? "rb" : "rb+");
			if (nErr == 0 && m_pFile != NULL)
			{
				break;
			}
			m_pFile = NULL;
			if (i + 1 < MAX_TRY)
			{
				PDBF_SleepMs(20 * (i + 1));
			}
		}
		if (m_pFile == NULL)
		{
			m_strLastError = "fopen failed, errno=" + std::to_string(nErr) + " (" +
				strerror(nErr) + "), path=" + strRealFile;
			return DBF_FILE_ERROR;
		}
		setvbuf(m_pFile, NULL, _IOFBF, 64 * 1024);

		// 读取文件头信息
		if (ReadHeader())
		{
			// 失败必须关闭句柄，否则 IsOpen() 会误报为已打开
			fclose(m_pFile);
			m_pFile = NULL;
			m_strLastError = "ReadHeader failed, path=" + strRealFile;
			return DBF_FILE_ERROR;
		}
		// 读取字段信息
		if (ReadField())
		{
			fclose(m_pFile);
			m_pFile = NULL;
			m_strLastError = "ReadField failed, path=" + strRealFile;
			return DBF_FILE_ERROR;
		}

		// 用实际文件大小反推备注区偏移：兼容两种布局
		PDBF_Fseek64(m_pFile, 0, SEEK_END);
		int64_t lFileSize = PDBF_Ftell64(m_pFile);
		PDBF_Fseek64(m_pFile, 0, SEEK_SET);
		size_t nExpected = (size_t)m_oHeader.nHeaderLen +
			(size_t)m_oHeader.nRecNum * m_oHeader.nRecLen + 1;
		if ((size_t)(lFileSize < 0 ? 0 : lFileSize) == nExpected)
		{
			m_nRemarkLen = 0;
		}
		else
		{
			m_nRemarkLen = PDBF_RemarkSkip(m_oHeader.cVer);
		}

		m_nCurRec = 0;
		m_strFilePath = strRealFile;

		if (m_bUseMMap)
		{
			if (InitMemoryMap() != DBF_SUCC)
			{
				m_bUseMMap = false;
			}
		}
		return DBF_SUCC;
	}

	// 把模板 DBF 内容载入内存（模板模式）
	// 载入后文件句柄关闭，IsOpen()==false；此后的读写都作用在内存缓冲上，
	// 直到 SaveTo 一次性落盘。
	virtual int InitFile(const std::string& strTemplateFile) override
	{
		if (IsOpen())
		{
			Close();
		}
		m_strLastError.clear();

		std::string strRealFile = PDBF_ResolveCase(strTemplateFile);
		int nErr = PDBF_Fopen(&m_pFile, strRealFile.c_str(), "rb");
		if (nErr != 0 || m_pFile == NULL)
		{
			m_strLastError = "InitFile fopen failed, errno=" + std::to_string(nErr) +
				", path=" + strRealFile;
			return DBF_FILE_ERROR;
		}
		if (ReadHeader())
		{
			fclose(m_pFile);
			m_pFile = NULL;
			m_strLastError = "InitFile ReadHeader failed, path=" + strRealFile;
			return DBF_FILE_ERROR;
		}
		if (ReadField())
		{
			fclose(m_pFile);
			m_pFile = NULL;
			m_strLastError = "InitFile ReadField failed, path=" + strRealFile;
			return DBF_FILE_ERROR;
		}

		// 模板同样要用实际文件大小反推备注区
		PDBF_Fseek64(m_pFile, 0, SEEK_END);
		int64_t lFileSize = PDBF_Ftell64(m_pFile);
		PDBF_Fseek64(m_pFile, 0, SEEK_SET);
		size_t nExpected = (size_t)m_oHeader.nHeaderLen +
			(size_t)m_oHeader.nRecNum * m_oHeader.nRecLen + 1;
		m_nRemarkLen = ((size_t)(lFileSize < 0 ? 0 : lFileSize) == nExpected)
			? 0 : PDBF_RemarkSkip(m_oHeader.cVer);

		size_t nDataOffset = RecordOffset();
		size_t nDataSize = (size_t)m_oHeader.nRecNum * m_oHeader.nRecLen;
		std::vector<char> vecTemplate(nDataSize);
		PDBF_Fseek64(m_pFile, (int64_t)nDataOffset, SEEK_SET);
		size_t nRead = nDataSize ? fread(&vecTemplate[0], 1, nDataSize, m_pFile) : 0;
		fclose(m_pFile);
		m_pFile = NULL;
		if (nRead != nDataSize)
		{
			m_strLastError = "InitFile read data failed, path=" + strRealFile;
			return DBF_FILE_ERROR;
		}

		delete m_pWriteBuf;
		m_pWriteBuf = new CRecordBuf(m_oHeader.nRecNum, m_oHeader.nRecLen);
		if (nDataSize)
		{
			memcpy(m_pWriteBuf->Data(), &vecTemplate[0], nDataSize);
		}
		m_pWriteBuf->RecNum() = m_oHeader.nRecNum;

		m_nCurRec = 0;
		m_strFilePath = strRealFile;
		m_bReadOnly = false;
		return DBF_SUCC;
	}

	// 把内存中的 DBF 内容写到目标路径
	virtual int SaveTo(const std::string& strTargetFile) override
	{
		if (m_pWriteBuf == NULL || m_pWriteBuf->Data() == NULL)
		{
			return DBF_PARA_ERROR;
		}

		// 以内存缓冲为准同步头里的记录数
		m_oHeader.nRecNum = (unsigned int)m_pWriteBuf->Size();
		if (m_bAutoDate)
		{
			int y = 0, m = 0, d = 0;
			GetCurDate(y, m, d);
			m_cYear = (unsigned char)y;
			m_cMonth = (unsigned char)m;
			m_cDay = (unsigned char)d;
		}
		m_oHeader.cYy = m_cYear;
		m_oHeader.cMm = m_cMonth;
		m_oHeader.cDd = m_cDay;

		FILE* pTargetFile = NULL;
		if (NewFile(strTargetFile, m_oHeader, m_vecField, &pTargetFile))
		{
			return DBF_ERROR;
		}

		size_t nDataSize = m_pWriteBuf->Size() * m_pWriteBuf->RecLen();
		if (nDataSize)
		{
			PDBF_Fseek64(pTargetFile, (int64_t)RecordOffset(), SEEK_SET);
			size_t nWrite = fwrite(m_pWriteBuf->Data(), 1, nDataSize, pTargetFile);
			if (nWrite != nDataSize)
			{
				fclose(pTargetFile);
				return DBF_ERROR;
			}
		}

		// 文件结束标志
		const char cEndFlag = 0X1A;
		int64_t lEndOffset = (int64_t)(RecordOffset() + nDataSize);
		PDBF_Fseek64(pTargetFile, lEndOffset, SEEK_SET);
		if (fwrite(&cEndFlag, 1, 1, pTargetFile) != sizeof(cEndFlag))
		{
			fclose(pTargetFile);
			return DBF_ERROR;
		}
		fclose(pTargetFile);
		return DBF_SUCC;
	}

	// 关闭DBF文件
	void Close() override
	{
		CloseMemoryMap();
		if (m_pFile)
		{
			fflush(m_pFile);
			fclose(m_pFile);
			m_pFile = NULL;
		}
		delete m_pWriteBuf;
		m_pWriteBuf = NULL;
		delete m_pReadBuf;
		m_pReadBuf = NULL;
	}

	// 创建文件，字段值的名称、长度及类型是必填项
	virtual int Create(const std::string& strFile, const std::vector<TDbfField>& vecField)
	{
		return Create(strFile, vecField, FV_FB3);
	}

	// 创建文件并指定 DBF 版本（FV_FB3 / FV_VFP / FV_MD4 ...）
	virtual int Create(const std::string& strFile, const std::vector<TDbfField>& vecField, unsigned char nVersion)
	{
		TDbfHeader oHeader;
		std::vector<TDbfField> vecNewField = vecField;
		oHeader = TDbfHeader();
		oHeader.cVer = (char)nVersion;
		oHeader.cYy = m_cYear;
		oHeader.cMm = m_cMonth;
		oHeader.cDd = m_cDay;

		// 头 + 32*字段数 + 1(0x0D) + 版本相关的头部备注区
		oHeader.nHeaderLen = (unsigned short)(sizeof(TDbfHeader) + 32 * vecNewField.size() + 1
			+ PDBF_HeaderPad((char)nVersion));
		oHeader.nRecLen = 1;
		for (size_t i = 0; i < vecNewField.size(); i++)
		{
			// 字段名统一大写：ReadField() 打开文件后也会把字段名转成大写，
			// 这里同步处理，"新建写"与"打开写"的字段名行为才一致。
			for (size_t k = 0; k < sizeof(vecNewField[i].szName); ++k)
			{
				if (vecNewField[i].szName[k] == '\0') break;
				vecNewField[i].szName[k] = (char)toupper((unsigned char)vecNewField[i].szName[k]);
			}
			// 以计算的偏移值为准
			vecNewField[i].nPosition = oHeader.nRecLen;
			oHeader.nRecLen = (unsigned short)(oHeader.nRecLen + vecNewField[i].cLength);
		}

		// 新建文件
		Close();
		FILE* pFile = NULL;
		if (NewFile(strFile, oHeader, vecNewField, &pFile))
		{
			m_strLastError = "Create NewFile failed, path=" + strFile;
			return DBF_ERROR;
		}

		m_bReadOnly = false;
		m_oHeader = oHeader;
		m_vecField = vecNewField;
		m_oFieldMap.Build(m_vecField);
		m_pFile = pFile;
		m_nCurRec = 0;
		m_strFilePath = strFile;
		m_nRemarkLen = PDBF_RemarkSkip((char)nVersion);
		return DBF_SUCC;
	}

	// 追加另一个 DBF 的全部记录
	int Append(CPDbf& oDbf)
	{
		if (oDbf.m_oHeader.nHeaderLen != m_oHeader.nHeaderLen ||
			oDbf.m_oHeader.nRecLen != m_oHeader.nRecLen)
		{
			return DBF_PARA_ERROR;
		}
		if (oDbf.Read(0, (int)oDbf.GetRecNum()))
		{
			return DBF_ERROR;
		}
		if (Go((int)m_oHeader.nRecNum))
		{
			return DBF_ERROR;
		}
		CRecordBuf* pBuf = oDbf.m_pReadBuf;
		size_t nAppendSize = pBuf->Size() * pBuf->RecLen();
		size_t nWrite = _write(pBuf->Data(), 1, nAppendSize);
		if (nAppendSize != nWrite)
		{
			return DBF_ERROR;
		}

		m_oHeader.nRecNum += (unsigned int)pBuf->Size();
		m_oHeader.cYy = m_cYear;
		m_oHeader.cMm = m_cMonth;
		m_oHeader.cDd = m_cDay;
		if (WriteHeader())
		{
			return DBF_ERROR;
		}
		m_nCurRec = m_oHeader.nRecNum;
		return DBF_SUCC;
	}

	// 清空数据
	int Zap() override
	{
		if (!IsOpen() || m_bReadOnly)
		{
			return DBF_ERROR;
		}
		CloseMemoryMap();

		m_oHeader.cYy = m_cYear;
		m_oHeader.cMm = m_cMonth;
		m_oHeader.cDd = m_cDay;
		m_oHeader.nRecNum = 0;

		fclose(m_pFile);
		m_pFile = NULL;
		// [FIX] 原 PDbf.h 写成 if (!NewFile(...)) return DBF_ERROR;
		//       NewFile 成功返回 0，取反为真 -> Zap 永远报错（虽然文件已被清空）。
		if (NewFile(m_strFilePath, m_oHeader, m_vecField, &m_pFile))
		{
			m_strLastError = "Zap NewFile failed, path=" + m_strFilePath;
			return DBF_ERROR;
		}
		// 清掉旧缓存，避免 Zap 之后误读到清空前的残留数据
		delete m_pReadBuf;
		m_pReadBuf = NULL;
		delete m_pWriteBuf;
		m_pWriteBuf = NULL;
		m_nCurRec = 0;
		return DBF_SUCC;
	}

	// -----------------------------------------------------------------------
	// 直接操作文件（性能低，记录号首行为 0）
	// -----------------------------------------------------------------------
	virtual std::string ReadString(size_t nRecNo, const std::string& strName) override
	{
		std::string strValue;
		if (!IsOpen() || nRecNo >= m_oHeader.nRecNum)
		{
			return strValue;
		}
		size_t nSeq = FindField(strName);
		if (nSeq >= m_vecField.size())
		{
			return strValue;
		}
		ReadField(nRecNo, nSeq, strValue);
		return strValue;
	}

	virtual int WriteString(size_t nRecNo, const std::string& strName, const std::string& strValue) override
	{
		// 内存模式（InitFile 之后文件已关闭）同样允许按记录号写
		const bool bMemMode = (!IsOpen() && m_pWriteBuf != NULL);
		if ((!IsOpen() && !bMemMode) || nRecNo >= m_oHeader.nRecNum || m_bReadOnly)
		{
			return DBF_PARA_ERROR;
		}
		size_t nSeq = FindField(strName);
		if (nSeq >= m_vecField.size())
		{
			return DBF_PARA_ERROR;
		}
		return WriteField(nRecNo, nSeq, strValue);
	}

	virtual int ReadField(size_t nRecNo, size_t nCol, std::string& strValue) override
	{
		if (!IsOpen() || nRecNo >= m_oHeader.nRecNum || nCol >= m_vecField.size())
		{
			return DBF_PARA_ERROR;
		}
		TDbfField& oField = m_vecField[nCol];
		size_t nCurOffset = RecordOffset() + nRecNo * m_oHeader.nRecLen + oField.nPosition;
		// [FIX] 原 PDbf.h 用 new char[oField.nPosition]，而 nPosition 是"从 1 开始的
		//       偏移"，首字段 nPosition==1 却要读 cLength 字节 -> 堆越界。
		char szField[256];
		if (PDBF_Fseek64(m_pFile, (int64_t)nCurOffset, SEEK_SET) != 0)
		{
			return DBF_ERROR;
		}
		size_t nRead = fread(szField, 1, oField.cLength, m_pFile);
		if (nRead != oField.cLength)
		{
			return DBF_ERROR;
		}
		strValue.assign(szField, oField.cLength);
		return DBF_SUCC;
	}

	// 在文件后追加记录数，nAppendNum 指定新增的行数（空格填充）
	virtual int Append(size_t nAppendNum) override
	{
		if (!IsOpen() || m_bReadOnly)
		{
			return DBF_PARA_ERROR;
		}
		CloseMemoryMap();
		CRecordBuf oBuf(nAppendNum, m_oHeader.nRecLen);
		int64_t lCurOffset = (int64_t)(FileSize() - 1);
		PDBF_Fseek64(m_pFile, lCurOffset, SEEK_SET);
		size_t nWrite = fwrite(oBuf.Data(), 1, oBuf.BufSize(), m_pFile);
		if (nWrite != oBuf.BufSize())
		{
			return DBF_ERROR;
		}
		fflush(m_pFile);

		m_oHeader.nRecNum += (unsigned int)nAppendNum;
		if (m_bAutoDate)
		{
			int y = 0, m = 0, d = 0;
			GetCurDate(y, m, d);
			m_cYear = (unsigned char)y;
			m_cMonth = (unsigned char)m;
			m_cDay = (unsigned char)d;
		}
		m_oHeader.cYy = m_cYear;
		m_oHeader.cMm = m_cMonth;
		m_oHeader.cDd = m_cDay;
		if (WriteHeader() != DBF_SUCC)
		{
			return DBF_ERROR;
		}
		if (WriteEndFlag())
		{
			return DBF_ERROR;
		}
		return DBF_SUCC;
	}

	// 写字符串字段数据（按记录号 + 字段号）
	virtual int WriteField(size_t nRecNo, size_t nCol, const std::string& strValue) override
	{
		const bool bMemMode = (!IsOpen() && m_pWriteBuf != NULL);
		if ((!IsOpen() && !bMemMode) || nCol >= m_vecField.size())
		{
			return DBF_FILE_ERROR;
		}
		if (nRecNo >= m_oHeader.nRecNum)
		{
			return DBF_PARA_ERROR;
		}
		if (!bMemMode && m_bReadOnly)
		{
			return DBF_PARA_ERROR;
		}

		TDbfField& oField = m_vecField[nCol];

		if (bMemMode)
		{
			if (m_pWriteBuf->Data() == NULL || nRecNo >= m_pWriteBuf->Size())
			{
				return DBF_PARA_ERROR;
			}
			char* pField = m_pWriteBuf->Data() + nRecNo * m_oHeader.nRecLen + oField.nPosition;
			FillField(pField, oField.cLength, strValue, (char)oField.cType);
			return DBF_SUCC;
		}

		CloseMemoryMap();
		char szField[256];
		FillField(szField, oField.cLength, strValue, (char)oField.cType);
		int64_t lCurOffset = (int64_t)(RecordOffset() + nRecNo * m_oHeader.nRecLen + oField.nPosition);
		if (PDBF_Fseek64(m_pFile, lCurOffset, SEEK_SET) != 0)
		{
			return DBF_ERROR;
		}
		size_t nWrite = fwrite(szField, 1, oField.cLength, m_pFile);
		if (nWrite != oField.cLength)
		{
			return DBF_ERROR;
		}
		fflush(m_pFile);
		return DBF_SUCC;
	}

	// 按记录号 + 字段名写数值（pdbf_FZ.h 新增接口）
	virtual int WriteInt(size_t nRecNo, const std::string& strName, int nValue)
	{
		char szBuf[64] = { 0 };
		PDBF_Format(szBuf, sizeof(szBuf), "%d", nValue);
		return WriteString(nRecNo, strName, szBuf);
	}
	virtual int WriteLong(size_t nRecNo, const std::string& strName, long long nValue)
	{
		char szBuf[64] = { 0 };
		PDBF_Format(szBuf, sizeof(szBuf), "%lld", nValue);
		return WriteString(nRecNo, strName, szBuf);
	}
	virtual int WriteDouble(size_t nRecNo, const std::string& strName, double fValue)
	{
		if (nRecNo >= m_oHeader.nRecNum)
		{
			return DBF_PARA_ERROR;
		}
		size_t nSeq = FindField(strName);
		if (nSeq >= m_vecField.size())
		{
			return DBF_PARA_ERROR;
		}
		TDbfField& oField = m_vecField[nSeq];
		char szBuf[512] = { 0 };
		PDBF_Format(szBuf, sizeof(szBuf), "%*.*f",
			(int)oField.cLength, (int)oField.cPrecisionLength, fValue);
		return WriteString(nRecNo, strName, szBuf);
	}

	// 批量写同一列的多个记录（一次 fflush），适合大批量刷同一字段
	int WriteFieldBatch(size_t nCol, const std::vector<std::pair<size_t, std::string> >& items)
	{
		if (!IsOpen())
		{
			return DBF_FILE_ERROR;
		}
		if (m_bReadOnly)
		{
			return DBF_PARA_ERROR;
		}
		if (items.empty())
		{
			return DBF_SUCC;
		}
		if (nCol >= m_vecField.size())
		{
			return DBF_PARA_ERROR;
		}
		CloseMemoryMap();

		TDbfField& oField = m_vecField[nCol];
		size_t nRecOffset = RecordOffset();
		char szField[256];
		for (size_t i = 0; i < items.size(); ++i)
		{
			size_t nRecNo = items[i].first;
			if (nRecNo >= m_oHeader.nRecNum)
			{
				return DBF_PARA_ERROR;
			}
			FillField(szField, oField.cLength, items[i].second, (char)oField.cType);
			int64_t lCurOffset = (int64_t)(nRecOffset + nRecNo * m_oHeader.nRecLen + oField.nPosition);
			if (PDBF_Fseek64(m_pFile, lCurOffset, SEEK_SET) != 0)
			{
				return DBF_ERROR;
			}
			if (fwrite(szField, 1, oField.cLength, m_pFile) != oField.cLength)
			{
				return DBF_ERROR;
			}
		}
		if (fflush(m_pFile) != 0)
		{
			return DBF_ERROR;
		}
		return DBF_SUCC;
	}

	// 文件记录行
	inline size_t GetRecNum() override { return m_oHeader.nRecNum; }
	// 字段数
	inline size_t GetFieldNum() override { return m_vecField.size(); }

	// -----------------------------------------------------------------------
	// 缓存读写（性能高）
	// -----------------------------------------------------------------------
	int Read(int nRecNo, int nRecNum) override
	{
		if (!IsOpen())
		{
			return DBF_FILE_ERROR;
		}
		if (nRecNum <= 0 || nRecNo < 0)
		{
			return DBF_PARA_ERROR;
		}
		// 检查跳转记录行
		if (!IsValidRecNo((unsigned int)(nRecNo + nRecNum)) || Go(nRecNo))
		{
			return DBF_PARA_ERROR;
		}
		size_t nSize = (size_t)nRecNum * m_oHeader.nRecLen;
		if (m_pReadBuf)
		{
			if (nSize > m_pReadBuf->BufSize())
			{
				delete m_pReadBuf;
				m_pReadBuf = NULL;
			}
		}
		if (!m_pReadBuf)
		{
			m_pReadBuf = new CRecordBuf((size_t)nRecNum, m_oHeader.nRecLen);
		}
		if (nSize > m_pReadBuf->BufSize())
		{
			return DBF_CACHE_ERROR;
		}
		size_t nRead = _read(m_pReadBuf->Data(), 1, nSize);
		if (nRead != nSize)
		{
			return DBF_ERROR;
		}
		m_pReadBuf->RecNum() = (size_t)nRecNum;
		return DBF_SUCC;
	}

	int ReadGo(int nRec) override
	{
		const bool bMemMode = (!IsOpen() && m_pWriteBuf != NULL);
		if (!IsOpen() && !bMemMode)
		{
			return DBF_FILE_ERROR;
		}
		if (bMemMode)
		{
			if (!m_pWriteBuf->ReadGo((size_t)nRec))
			{
				return DBF_PARA_ERROR;
			}
			return DBF_SUCC;
		}
		if (!m_pReadBuf)
		{
			return DBF_PARA_ERROR;
		}
		if (!m_pReadBuf->ReadGo((size_t)nRec))
		{
			return DBF_PARA_ERROR;
		}
		return DBF_SUCC;
	}

	// 读取字段,按字段名
	virtual std::string ReadString(const std::string& strName) override
	{
		std::string strValue;
		ReadString(strName, strValue);
		return strValue;
	}
	virtual double ReadDouble(const std::string& strName) override
	{
		double fValue = 0.0;
		ReadDouble(strName, fValue);
		return fValue;
	}
	virtual int ReadInt(const std::string& strName) override
	{
		int nValue = 0;
		ReadInt(strName, nValue);
		return nValue;
	}
	virtual long ReadLong(const std::string& strName) override
	{
		long nValue = 0;
		ReadLong(strName, nValue);
		return nValue;
	}

	int ReadString(const std::string& strName, std::string& strValue) override
	{
		const bool bMemMode = (!IsOpen() && m_pWriteBuf != NULL);
		if (!IsOpen() && !bMemMode)
		{
			return DBF_FILE_ERROR;
		}
		size_t nSeq = FindField(strName);
		if (nSeq >= m_vecField.size())
		{
			return DBF_PARA_ERROR;
		}
		return ReadString(nSeq, strValue);
	}
	int ReadDouble(const std::string& strName, double& fValue) override
	{
		const bool bMemMode = (!IsOpen() && m_pWriteBuf != NULL);
		if (!IsOpen() && !bMemMode)
		{
			return DBF_FILE_ERROR;
		}
		size_t nSeq = FindField(strName);
		if (nSeq >= m_vecField.size())
		{
			return DBF_PARA_ERROR;
		}
		return ReadDouble(nSeq, fValue);
	}
	int ReadInt(const std::string& strName, int& nValue) override
	{
		const bool bMemMode = (!IsOpen() && m_pWriteBuf != NULL);
		if (!IsOpen() && !bMemMode)
		{
			return DBF_FILE_ERROR;
		}
		size_t nSeq = FindField(strName);
		if (nSeq >= m_vecField.size())
		{
			return DBF_PARA_ERROR;
		}
		return ReadInt(nSeq, nValue);
	}
	int ReadLong(const std::string& strName, long& nValue) override
	{
		const bool bMemMode = (!IsOpen() && m_pWriteBuf != NULL);
		if (!IsOpen() && !bMemMode)
		{
			return DBF_FILE_ERROR;
		}
		size_t nSeq = FindField(strName);
		if (nSeq >= m_vecField.size())
		{
			return DBF_PARA_ERROR;
		}
		return ReadLong(nSeq, nValue);
	}

	// 读取字段，按字段号
	int ReadString(size_t nCol, std::string& strValue) override
	{
		const bool bMemMode = (!IsOpen() && m_pWriteBuf != NULL);
		if (!IsOpen() && !bMemMode)
		{
			return DBF_FILE_ERROR;
		}
		if (ReadField(nCol, strValue))
		{
			return DBF_ERROR;
		}
		return DBF_SUCC;
	}
	int ReadDouble(size_t nCol, double& fValue) override
	{
		const bool bMemMode = (!IsOpen() && m_pWriteBuf != NULL);
		if (!IsOpen() && !bMemMode)
		{
			return DBF_FILE_ERROR;
		}
		if (nCol >= m_vecField.size())
		{
			return DBF_ERROR;
		}
		const char* pRow = GetCurReadRowPtr(bMemMode);
		if (pRow == NULL)
		{
			return DBF_ERROR;
		}
		const TDbfField& oField = m_vecField[nCol];
		fValue = PDBF_FastParseDouble(pRow + oField.nPosition, oField.cLength);
		return DBF_SUCC;
	}
	int ReadInt(size_t nCol, int& nValue) override
	{
		const bool bMemMode = (!IsOpen() && m_pWriteBuf != NULL);
		if (!IsOpen() && !bMemMode)
		{
			return DBF_FILE_ERROR;
		}
		if (nCol >= m_vecField.size())
		{
			return DBF_ERROR;
		}
		const char* pRow = GetCurReadRowPtr(bMemMode);
		if (pRow == NULL)
		{
			return DBF_ERROR;
		}
		const TDbfField& oField = m_vecField[nCol];
		nValue = PDBF_FastParseInt(pRow + oField.nPosition, oField.cLength);
		return DBF_SUCC;
	}
	int ReadLong(size_t nCol, long& nValue) override
	{
		const bool bMemMode = (!IsOpen() && m_pWriteBuf != NULL);
		if (!IsOpen() && !bMemMode)
		{
			return DBF_FILE_ERROR;
		}
		if (nCol >= m_vecField.size())
		{
			return DBF_ERROR;
		}
		const char* pRow = GetCurReadRowPtr(bMemMode);
		if (pRow == NULL)
		{
			return DBF_ERROR;
		}
		const TDbfField& oField = m_vecField[nCol];
		nValue = PDBF_FastParseLong(pRow + oField.nPosition, oField.cLength);
		return DBF_SUCC;
	}

	// -----------------------------------------------------------------------
	// 写缓存
	// -----------------------------------------------------------------------
	int PrepareAppend(size_t nRecNum) override
	{
		const bool bMemMode = (!IsOpen() && m_pWriteBuf != NULL);
		if (!IsOpen() && !bMemMode)
		{
			return DBF_FILE_ERROR;
		}
		if (nRecNum == 0)
		{
			return DBF_PARA_ERROR;
		}
		size_t nSize = nRecNum * m_oHeader.nRecLen;
		if (m_pWriteBuf)
		{
			if (nSize > m_pWriteBuf->BufSize())
			{
				delete m_pWriteBuf;
				m_pWriteBuf = NULL;
			}
		}
		if (!m_pWriteBuf)
		{
			m_pWriteBuf = new CRecordBuf(nRecNum, m_oHeader.nRecLen);
		}
		m_pWriteBuf->WriteReset();
		return DBF_SUCC;
	}

	// 提交写缓存到文件
	int WriteCommit() override
	{
		if (!IsOpen())
		{
			return DBF_FILE_ERROR;
		}
		if (m_bReadOnly)
		{
			return DBF_PARA_ERROR;
		}
		if (!m_pWriteBuf)
		{
			return DBF_PARA_ERROR;
		}
		if (m_pWriteBuf->IsEmpty())
		{
			return DBF_SUCC;
		}

		CloseMemoryMap();
		if (Go((int)m_oHeader.nRecNum))
		{
			return DBF_ERROR;
		}
		size_t nAppendSize = m_pWriteBuf->Size() * m_pWriteBuf->RecLen();
		size_t nWrite = _write(m_pWriteBuf->Data(), 1, nAppendSize);
		if (nAppendSize != nWrite)
		{
			return DBF_ERROR;
		}

		m_oHeader.nRecNum += (unsigned int)m_pWriteBuf->Size();
		if (m_bAutoDate)
		{
			int y = 0, m = 0, d = 0;
			GetCurDate(y, m, d);
			m_cYear = (unsigned char)y;
			m_cMonth = (unsigned char)m;
			m_cDay = (unsigned char)d;
		}
		m_oHeader.cYy = m_cYear;
		m_oHeader.cMm = m_cMonth;
		m_oHeader.cDd = m_cDay;
		if (WriteHeader())
		{
			return DBF_ERROR;
		}
		// 刷新 C 标准库缓冲，确保后续 Close/断电场景已落盘
		if (m_pFile)
		{
			fflush(m_pFile);
		}
		m_nCurRec = m_oHeader.nRecNum;
		return DBF_SUCC;
	}

	// 提交写入的数据到文件（写结束标志）
	int FileCommit() override
	{
		if (!IsOpen() || m_bReadOnly)
		{
			return DBF_PARA_ERROR;
		}
		if (WriteEndFlag())
		{
			return DBF_ERROR;
		}
		if (m_pFile)
		{
			fflush(m_pFile);
		}
		return DBF_SUCC;
	}

	// 设置写指针, 从0开始
	int WriteGo(int nRec) override
	{
		const bool bMemMode = (!IsOpen() && m_pWriteBuf != NULL);
		if (!IsOpen() && !bMemMode)
		{
			return DBF_FILE_ERROR;
		}
		if (!m_pWriteBuf)
		{
			return DBF_PARA_ERROR;
		}
		if (!m_pWriteBuf->WriteGo((size_t)nRec))
		{
			return DBF_PARA_ERROR;
		}
		return DBF_SUCC;
	}

	// 根据字段名写
	int WriteString(const std::string& strName, const std::string& strValue) override
	{
		const bool bMemMode = (!IsOpen() && m_pWriteBuf != NULL);
		if (!IsOpen() && !bMemMode)
		{
			return DBF_FILE_ERROR;
		}
		size_t nSeq = FindField(strName);
		if (nSeq >= m_vecField.size())
		{
			return DBF_PARA_ERROR;
		}
		return WriteString(nSeq, strValue);
	}
	int WriteDouble(const std::string& strName, double fValue) override
	{
		const bool bMemMode = (!IsOpen() && m_pWriteBuf != NULL);
		if (!IsOpen() && !bMemMode)
		{
			return DBF_FILE_ERROR;
		}
		size_t nSeq = FindField(strName);
		if (nSeq >= m_vecField.size())
		{
			return DBF_PARA_ERROR;
		}
		return WriteDouble(nSeq, fValue);
	}
	int WriteInt(const std::string& strName, int nValue) override
	{
		const bool bMemMode = (!IsOpen() && m_pWriteBuf != NULL);
		if (!IsOpen() && !bMemMode)
		{
			return DBF_FILE_ERROR;
		}
		size_t nSeq = FindField(strName);
		if (nSeq >= m_vecField.size())
		{
			return DBF_PARA_ERROR;
		}
		return WriteInt(nSeq, nValue);
	}
	int WriteLong(const std::string& strName, long long nValue) override
	{
		const bool bMemMode = (!IsOpen() && m_pWriteBuf != NULL);
		if (!IsOpen() && !bMemMode)
		{
			return DBF_FILE_ERROR;
		}
		size_t nSeq = FindField(strName);
		if (nSeq >= m_vecField.size())
		{
			return DBF_PARA_ERROR;
		}
		return WriteLong(nSeq, nValue);
	}

	// 根据索引写
	int WriteString(size_t nCol, const std::string& strValue) override
	{
		if (!IsOpen() && m_pWriteBuf == NULL)
		{
			return DBF_FILE_ERROR;
		}
		if (nCol >= m_vecField.size())
		{
			return DBF_PARA_ERROR;
		}
		// 说明：WriteString(nCol) 的语义是「写写缓存的当前行」（配合
		//       PrepareAppend + WriteGo 的 append 流程），与
		//       WriteField(nRecNo, nCol) 直接落盘到指定行是两条不同路径。
		if (m_bReadOnly)
		{
			return DBF_PARA_ERROR;
		}
		if (m_pWriteBuf == NULL)
		{
			return DBF_PARA_ERROR;
		}
		char* pField = m_pWriteBuf->GetCurRow();
		if (pField == NULL)
		{
			return DBF_ERROR;
		}
		TDbfField& oField = m_vecField[nCol];
		FillField(pField + oField.nPosition, oField.cLength, strValue, (char)oField.cType);
		return DBF_SUCC;
	}

	int WriteDouble(size_t nCol, double fValue) override
	{
		if (!IsOpen() && m_pWriteBuf == NULL)
		{
			return DBF_FILE_ERROR;
		}
		if (nCol >= m_vecField.size())
		{
			return DBF_PARA_ERROR;
		}
		if (m_bReadOnly || m_pWriteBuf == NULL)
		{
			return DBF_PARA_ERROR;
		}
		char* pRow = m_pWriteBuf->GetCurRow();
		if (pRow == NULL)
		{
			return DBF_ERROR;
		}
		const TDbfField& oField = m_vecField[nCol];
		PDBF_FastDoubleToField(pRow + oField.nPosition, oField.cLength,
			(int)oField.cPrecisionLength, fValue, m_cBlank);
		return DBF_SUCC;
	}

	int WriteInt(size_t nCol, int nValue) override
	{
		if (!IsOpen() && m_pWriteBuf == NULL)
		{
			return DBF_FILE_ERROR;
		}
		if (nCol >= m_vecField.size())
		{
			return DBF_PARA_ERROR;
		}
		if (m_bReadOnly || m_pWriteBuf == NULL)
		{
			return DBF_PARA_ERROR;
		}
		char* pRow = m_pWriteBuf->GetCurRow();
		if (pRow == NULL)
		{
			return DBF_ERROR;
		}
		const TDbfField& oField = m_vecField[nCol];
		PDBF_FastIntToField(pRow + oField.nPosition, oField.cLength, (long long)nValue, m_cBlank);
		return DBF_SUCC;
	}

	int WriteLong(size_t nCol, long long nValue) override
	{
		if (!IsOpen() && m_pWriteBuf == NULL)
		{
			return DBF_FILE_ERROR;
		}
		if (nCol >= m_vecField.size())
		{
			return DBF_PARA_ERROR;
		}
		if (m_bReadOnly || m_pWriteBuf == NULL)
		{
			return DBF_PARA_ERROR;
		}
		char* pRow = m_pWriteBuf->GetCurRow();
		if (pRow == NULL)
		{
			return DBF_ERROR;
		}
		const TDbfField& oField = m_vecField[nCol];
		PDBF_FastIntToField(pRow + oField.nPosition, oField.cLength, nValue, m_cBlank);
		return DBF_SUCC;
	}

protected:
	// 跳转到指定行，从0开始
	int Go(int nRec)
	{
		if (!IsOpen())
		{
			return DBF_FILE_ERROR;
		}
		if (nRec < 0 || !IsValidRecNo((unsigned int)nRec))
		{
			return DBF_PARA_ERROR;
		}
		m_nCurRec = (size_t)nRec;
		return DBF_SUCC;
	}

	// 把字符串按 DBF 字段规则填充：先补空格，再按字符边界截断后写入。
	//
	// [设计选择] 数值（N/F）超出字段宽度时**截断**，不按 xBase 惯例填 '*'。
	//   原因：与 PDbf.h / pdbf_FZ.h 的既有行为保持一致，下游读库程序依赖它。
	//   风险：数值溢出会产出 "10000."、"92233720" 这类语义错误的文本——
	//        它们看起来像合法数值，但值已经错了。若将来要区分"溢出"与
	//        "真实数值"，应改为填 '*'（xBase 惯例），并同步通知下游。
	//   正常路径不会溢出：WriteDouble 用 "%*.*f" 且宽度=字段长度，
	//   输出长度恰好等于字段长度；只有数值本身放不下时才会走到截断。
	void FillField(char* pField, size_t nFieldLen, const std::string& strValue, char /*cType*/)
	{
		PDBF_FillFieldRaw(pField, nFieldLen, strValue.data(), strValue.size(), m_cBlank, m_bAutoCharset);
	}

	inline const char* GetCurReadRowPtr(bool bMemMode) const
	{
		if (bMemMode)
		{
			if (m_pWriteBuf == NULL || m_pWriteBuf->IsEmpty())
			{
				return NULL;
			}
			return m_pWriteBuf->GetCurRow();
		}
		if (!m_pReadBuf || m_pReadBuf->IsEmpty())
		{
			return NULL;
		}
		return m_pReadBuf->GetCurRow();
	}

	// 读取数据原始字段（缓存模式）
	int ReadField(const std::string& strName, std::string& strValue)
	{
		const bool bMemMode = (!IsOpen() && m_pWriteBuf != NULL);
		if (bMemMode)
		{
			if (m_pWriteBuf == NULL || m_pWriteBuf->IsEmpty())
			{
				return DBF_ERROR;
			}
		}
		else
		{
			if (!m_pReadBuf || m_pReadBuf->IsEmpty())
			{
				return DBF_ERROR;
			}
		}
		size_t nField = FindField(strName);
		return ReadField(nField, strValue);
	}

	int ReadField(size_t nField, std::string& strValue)
	{
		if (nField >= m_vecField.size())
		{
			return DBF_PARA_ERROR;
		}
		const bool bMemMode = (!IsOpen() && m_pWriteBuf != NULL);
		char* pField = NULL;
		if (bMemMode)
		{
			if (m_pWriteBuf == NULL || m_pWriteBuf->IsEmpty())
			{
				return DBF_ERROR;
			}
			pField = m_pWriteBuf->GetCurRow();
		}
		else
		{
			if (!m_pReadBuf || m_pReadBuf->IsEmpty())
			{
				return DBF_ERROR;
			}
			pField = m_pReadBuf->GetCurRow();
		}
		if (pField == NULL)
		{
			return DBF_ERROR;
		}
		strValue.assign(pField + m_vecField[nField].nPosition, m_vecField[nField].cLength);
		return DBF_SUCC;
	}

	// 判断行号是否合法，包括已写入的文件行数+缓存行数
	bool IsValidRecNo(unsigned int nNum)
	{
		size_t nRec = nNum;
		size_t nWrite = m_pWriteBuf ? m_pWriteBuf->RecNum() : 0;
		if (nRec > (size_t)m_oHeader.nRecNum + nWrite)
		{
			return false;
		}
		return true;
	}

	// 数据记录起始偏移值
	size_t RecordOffset() const
	{
		return (size_t)m_oHeader.nHeaderLen + m_nRemarkLen;
	}

	// 返回文件大小
	size_t FileSize() const
	{
		// 文件头 + 记录数据 + 文件尾巴
		return RecordOffset() + (size_t)m_oHeader.nRecNum * m_oHeader.nRecLen + 1;
	}

private:
	// 读取文件头信息
	int ReadHeader()
	{
		if (!IsOpen()) return DBF_FILE_ERROR;
		char szHeader[sizeof(TDbfHeader)] = { 0 };
		if (PDBF_Fseek64(m_pFile, 0, SEEK_SET) != 0) return DBF_FILE_ERROR;
		size_t nRead = fread(szHeader, 1, sizeof(szHeader), m_pFile);
		if (nRead != sizeof(szHeader)) return DBF_FILE_ERROR;
		memcpy(&m_oHeader, szHeader, sizeof(szHeader));
		if (m_oHeader.nHeaderLen < sizeof(TDbfHeader) + 1) return DBF_FILE_ERROR;
		if (m_oHeader.nRecLen == 0) return DBF_FILE_ERROR;
		return DBF_SUCC;
	}

	// 读取字段信息
	int ReadField()
	{
		if (!IsOpen()) return DBF_FILE_ERROR;

		// 字段区长度 = nHeaderLen - 32，其中含结束标志 0x0D 与可能的头部备注区。
		// [FIX] 原 PDbf.h 要求 (nHeaderLen-32)%32==1，遇到带 263 字节头部备注的
		//       文件（VFP）直接判错；改为逐个描述符解析、遇 0x0D 停止。
		int nFieldAreaLen = (int)m_oHeader.nHeaderLen - (int)sizeof(TDbfHeader);
		if (nFieldAreaLen <= 0) return DBF_FILE_ERROR;

		std::vector<char> vecArea((size_t)nFieldAreaLen + 1, 0);
		if (PDBF_Fseek64(m_pFile, (int64_t)sizeof(TDbfHeader), SEEK_SET) != 0) return DBF_FILE_ERROR;
		size_t nRead = fread(&vecArea[0], 1, (size_t)nFieldAreaLen, m_pFile);
		if ((int)nRead != nFieldAreaLen) return DBF_FILE_ERROR;

		TDbfField oField;
		const char* pCur = &vecArea[0];
		const char* pEnd = pCur + nFieldAreaLen;
		int nOffset = 1;
		m_vecField.clear();
		m_oFieldMap.Clear();
		while (pCur + (int)sizeof(TDbfField) <= pEnd)
		{
			// 0x0D = 字段描述符区结束
			if ((unsigned char)*pCur == 0x0D) break;
			// 名字首字节为 0 视为无效/填充
			if (*pCur == '\0') break;

			memcpy(&oField, pCur, sizeof(oField));
			pCur += sizeof(oField);
			if (oField.szName[0] == '\0') break;

			oField.nPosition = (unsigned int)nOffset;
			nOffset += oField.cLength;

			// 字段名统一大写，保证 FindField 的大小写行为稳定
			for (size_t i = 0; i < sizeof(oField.szName); ++i)
			{
				if (oField.szName[i] == '\0') break;
				oField.szName[i] = (char)toupper((unsigned char)oField.szName[i]);
			}

			m_vecField.push_back(oField);
		}
		if (m_vecField.empty())
		{
			return DBF_FILE_ERROR;
		}
		// 校验结束标志
		if (pCur >= pEnd || (unsigned char)*pCur != 0x0D)
		{
			return DBF_FILE_ERROR;
		}
		m_oFieldMap.Build(m_vecField);
		return DBF_SUCC;
	}

	// 获取当前日期（按秒缓存，避免高频 WriteCommit 重复调用 localtime_s）
	void GetCurDate(int& nYear, int& nMon, int& nDay)
	{
		time_t t = time(NULL);
		if (t != m_tLastDateSec)
		{
			struct tm tmTime;
			memset(&tmTime, 0, sizeof(tmTime));
#ifdef _WIN32
			localtime_s(&tmTime, &t);
#else
			struct tm* pTm = localtime(&t);
			if (pTm) tmTime = *pTm;
#endif
			m_tLastDateSec = t;
			m_cCachedYear = (unsigned char)((tmTime.tm_year + 1900) % 100);
			m_cCachedMonth = (unsigned char)(tmTime.tm_mon + 1);
			m_cCachedDay = (unsigned char)tmTime.tm_mday;
		}
		nYear = (int)m_cCachedYear;
		nMon = (int)m_cCachedMonth;
		nDay = (int)m_cCachedDay;
	}

	// -----------------------------------------------------------------------
	// 内存映射（只读加速）
	// -----------------------------------------------------------------------
	int InitMemoryMap()
	{
		if (!IsOpen()) return DBF_FILE_ERROR;
		CloseMemoryMap();

		if (PDBF_Fseek64(m_pFile, 0, SEEK_END) != 0) return DBF_FILE_ERROR;
		int64_t lSize = PDBF_Ftell64(m_pFile);
		PDBF_Fseek64(m_pFile, 0, SEEK_SET);
		if (lSize <= 0) return DBF_FILE_ERROR;
		m_nMMapSize = (size_t)lSize;

#ifdef _WIN32
		intptr_t hOsFile = _get_osfhandle(_fileno(m_pFile));
		if (hOsFile == -1) return DBF_FILE_ERROR;
		m_hFileMap = CreateFileMapping((HANDLE)hOsFile, NULL, PAGE_READONLY, 0, 0, NULL);
		if (m_hFileMap == NULL) return DBF_FILE_ERROR;
		m_pMMapBase = (char*)MapViewOfFile(m_hFileMap, FILE_MAP_READ, 0, 0, 0);
		m_hFileMapView = (HANDLE)m_pMMapBase;
		if (m_pMMapBase == NULL)
		{
			CloseHandle(m_hFileMap);
			m_hFileMap = NULL;
			return DBF_FILE_ERROR;
		}
#else
		m_nFileDesc = fileno(m_pFile);
		if (m_nFileDesc < 0) return DBF_FILE_ERROR;
		void* pMap = mmap(NULL, m_nMMapSize, PROT_READ, MAP_SHARED, m_nFileDesc, 0);
		if (pMap == MAP_FAILED)
		{
			m_pMMapBase = NULL;
			return DBF_FILE_ERROR;
		}
		m_pMMapBase = (char*)pMap;
		m_pMMapAddr = pMap;
#endif
		return DBF_SUCC;
	}

	void CloseMemoryMap()
	{
		if (m_pMMapBase == NULL)
		{
			m_bUseMMap = false;
			m_nMMapSize = 0;
			return;
		}
#ifdef _WIN32
		UnmapViewOfFile(m_pMMapBase);
		if (m_hFileMap)
		{
			CloseHandle(m_hFileMap);
			m_hFileMap = NULL;
		}
		m_hFileMapView = NULL;
#else
		munmap(m_pMMapAddr ? m_pMMapAddr : (void*)m_pMMapBase, m_nMMapSize);
		m_pMMapAddr = NULL;
#endif
		m_pMMapBase = NULL;
		m_nMMapSize = 0;
		m_bUseMMap = false;
	}

	// 创建文件并写入头/字段/结束标志/头部备注区
	int NewFile(const std::string& strFile, const TDbfHeader& oHeader,
		const std::vector<TDbfField>& vecField, FILE** ppFile) const
	{
		*ppFile = NULL;
		std::string strRealFile = PDBF_ResolveCase(strFile);
		int nErr = PDBF_Fopen(ppFile, strRealFile.c_str(), "wb");
		if (nErr != 0 || *ppFile == NULL)
		{
			return DBF_FILE_ERROR;
		}
		FILE* pFile = *ppFile;
		setvbuf(pFile, NULL, _IOFBF, 64 * 1024);

		// 写头
		if (fwrite(&oHeader, 1, sizeof(oHeader), pFile) != sizeof(oHeader))
		{
			fclose(pFile);
			return DBF_FILE_ERROR;
		}
		// 写字段（内存专用字段清零，保证跨平台字节一致）
		for (size_t i = 0; i < vecField.size(); i++)
		{
			TDbfField oDisk = PDBF_MakeDiskField(vecField[i]);
			if (fwrite(&oDisk, 1, sizeof(oDisk), pFile) != sizeof(oDisk))
			{
				fclose(pFile);
				return DBF_FILE_ERROR;
			}
		}
		// 字段区结束标志
		const char cHeadEndFlag = 0X0D;
		if (fwrite(&cHeadEndFlag, 1, sizeof(cHeadEndFlag), pFile) != sizeof(cHeadEndFlag))
		{
			fclose(pFile);
			return DBF_FILE_ERROR;
		}
		// 头部备注区：VFP 系的 263 字节已计入 nHeaderLen，这里补齐；
		// MD3P 系在 nHeaderLen 之外，需要额外写入。
		size_t nPad = PDBF_HeaderPad(oHeader.cVer) + PDBF_RemarkSkip(oHeader.cVer);
		if (nPad)
		{
			std::vector<char> vecPad(nPad, 0);
			if (fwrite(&vecPad[0], 1, nPad, pFile) != nPad)
			{
				fclose(pFile);
				return DBF_FILE_ERROR;
			}
		}
		fflush(pFile);
		// 文件结束标志 0x1A 由调用方（WriteEndFlag / SaveTo）按记录数写入
		return DBF_SUCC;
	}

	// 读取记录行函数，不允许跨文件数据与缓存数据读取
	virtual size_t _read(void* ptr, size_t size, size_t nmemb)
	{
		if (!IsOpen()) return DBF_FILE_ERROR;
		size_t total_size = size * nmemb;

		if (m_nCurRec < m_oHeader.nRecNum)
		{
			size_t nCurOffset = m_nCurRec * m_oHeader.nRecLen + RecordOffset();
			if (m_bUseMMap && m_pMMapBase)
			{
				if (nCurOffset + total_size <= m_nMMapSize)
				{
					memcpy(ptr, m_pMMapBase + nCurOffset, total_size);
					return nmemb;
				}
			}
			if (PDBF_Fseek64(m_pFile, (int64_t)nCurOffset, SEEK_SET) != 0)
			{
				return DBF_ERROR;
			}
			return fread(ptr, size, nmemb, m_pFile);
		}
		else if (m_pWriteBuf)
		{
			char* pData = m_pWriteBuf->Data() + (m_nCurRec - m_oHeader.nRecNum) * m_oHeader.nRecLen;
			memcpy(ptr, pData, total_size);
			return nmemb;
		}
		return DBF_PARA_ERROR;
	}

	// 写入记录行函数，不允许跨文件数据与缓存数据操作
	virtual size_t _write(void* ptr, size_t size, size_t nmemb)
	{
		if (!IsOpen()) return DBF_FILE_ERROR;
		if (m_bReadOnly) return DBF_PARA_ERROR;
		size_t total_size = size * nmemb;

		if (m_nCurRec <= m_oHeader.nRecNum)
		{
			size_t nCurOffset = m_nCurRec * m_oHeader.nRecLen + RecordOffset();
			if (PDBF_Fseek64((FILE*)m_pFile, (int64_t)nCurOffset, SEEK_SET) != 0)
			{
				return DBF_ERROR;
			}
			return fwrite(ptr, size, nmemb, m_pFile);
		}
		else if (m_pWriteBuf)
		{
			char* pData = m_pWriteBuf->Data() + (m_nCurRec - m_oHeader.nRecNum) * m_oHeader.nRecLen;
			memcpy(pData, ptr, total_size);
			return nmemb;
		}
		return DBF_PARA_ERROR;
	}

	// 写入文件结束标志
	size_t WriteEndFlag()
	{
		if (!IsOpen()) return DBF_FILE_ERROR;
		if (m_bReadOnly) return DBF_PARA_ERROR;
		const char cEndFlag = 0X1A;
		size_t nOffset = FileSize() - 1;
		if (PDBF_Fseek64(m_pFile, (int64_t)nOffset, SEEK_SET) != 0)
		{
			return DBF_ERROR;
		}
		if (fwrite(&cEndFlag, 1, 1, m_pFile) != sizeof(cEndFlag))
		{
			return DBF_ERROR;
		}
		return DBF_SUCC;
	}

	// 查找字段位置
	virtual size_t FindField(const std::string& strField)
	{
		return m_oFieldMap.Find(strField, m_vecField);
	}

	// 写头数据到文件
	int WriteHeader()
	{
		if (!IsOpen()) return DBF_FILE_ERROR;
		if (PDBF_Fseek64(m_pFile, 0, SEEK_SET) != 0) return DBF_ERROR;
		if (fwrite(&m_oHeader, 1, sizeof(m_oHeader), m_pFile) != sizeof(m_oHeader))
		{
			return DBF_ERROR;
		}
		return DBF_SUCC;
	}

private:
	// 当前年月日
	unsigned char m_cYear;
	unsigned char m_cMonth;
	unsigned char m_cDay;
	time_t        m_tLastDateSec;
	unsigned char m_cCachedYear;
	unsigned char m_cCachedMonth;
	unsigned char m_cCachedDay;

	// 文件对象
	FILE* m_pFile;
	// 文件路径
	std::string m_strFilePath;
	// 最近一次失败原因
	std::string m_strLastError;
	// 是否只读
	bool m_bReadOnly;
	// 文件头信息
	TDbfHeader m_oHeader;
	// 文件字段信息
	std::vector<TDbfField> m_vecField;
	// 字段名 -> 索引（开放寻址哈希表）
	CDbfFieldMap m_oFieldMap;
	// 备注信息长度（记录起始偏移需要额外跨过的字节数）
	size_t m_nRemarkLen;
	// 当前行数
	size_t m_nCurRec;
	// 空白字符
	const char m_cBlank;
	// 写字符串时是否自动 UTF-8 -> GBK
	bool m_bAutoCharset;
	// 是否自动使用当前日期
	bool m_bAutoDate;

	// 文件写记录行缓存（未保存到文件的数据）
	CRecordBuf* m_pWriteBuf;
	// 文件读记录行缓存（仅用于读）
	CRecordBuf* m_pReadBuf;

	// 内存映射
#ifdef _WIN32
	HANDLE m_hFileMap;
	HANDLE m_hFileMapView;
#else
	int m_nFileDesc;
	void* m_pMMapAddr;
#endif
	bool m_bUseMMap;
	char* m_pMMapBase;
	size_t m_nMMapSize;
};

// ---------------------------------------------------------------------------
// 两个 DBF 文件字段级比对
// ---------------------------------------------------------------------------
class CCMPDbf
{
public:
	CCMPDbf()
	{
		m_nMaxRowDiffs = 128;
		m_nMaxDiffs = 256;
		m_nCurDiffs = 0;
		m_nCurRowDiffs = 0;
	}
public:
	// 比较的字段
	std::vector<std::string> m_vecField;
	// 行最大差异值
	size_t m_nMaxRowDiffs;
	// 差异最大值
	size_t m_nMaxDiffs;
	// 当前已发现的行差异
	size_t m_nCurRowDiffs;
	// 当前已发现的差异
	size_t m_nCurDiffs;

	// 比较两个 DBF 文件，无差异返回 true
	bool Cmp(const std::string& strFile1, const std::string& strFile2)
	{
		CPDbf oDbf1;
		CPDbf oDbf2;

		oDbf1.Open(strFile1, true);
		if (!oDbf1.IsOpen())
		{
			return false;
		}
		oDbf2.Open(strFile2, true);
		if (!oDbf2.IsOpen())
		{
			oDbf1.Close();
			return false;
		}

		size_t nRecNum1 = oDbf1.GetRecNum();
		// [FIX] 原两版都写成 oDbf1.GetRecNum()，导致行数差异永远比不出来
		size_t nRecNum2 = oDbf2.GetRecNum();
		size_t nRecNum = MMin(nRecNum1, nRecNum2);
		size_t nReadNum = 10000;
		m_nCurDiffs = 0;
		m_nCurRowDiffs = 0;

		std::string strBuf1;
		std::string strBuf2;
		for (size_t i = 0; i < nRecNum; i += nReadNum)
		{
			size_t nThisRead = MMin(nReadNum, nRecNum - i);
			if (oDbf1.Read((int)i, (int)nThisRead) || oDbf2.Read((int)i, (int)nThisRead))
			{
				oDbf1.Close();
				oDbf2.Close();
				return false;
			}
			for (size_t j = 0; j < nThisRead; j++)
			{
				bool bEq = true;
				// 注意：Read 之后缓存里是当前批次，ReadGo 的行号是
				// 相对批次的（0-based），不能用全局行号。
				oDbf1.ReadGo((int)j);
				oDbf2.ReadGo((int)j);
				for (size_t k = 0; k < m_vecField.size(); k++)
				{
					strBuf1.clear();
					strBuf2.clear();
					oDbf1.ReadString(m_vecField[k], strBuf1);
					oDbf2.ReadString(m_vecField[k], strBuf2);
					if (CIDbf::Trim(strBuf1) != CIDbf::Trim(strBuf2))
					{
						m_nCurDiffs++;
						bEq = false;
					}
				}
				if (!bEq)
				{
					m_nCurRowDiffs++;
				}
			}
		}

		if (nRecNum1 != nRecNum2)
		{
			size_t nLineDiff = (MMax(nRecNum1, nRecNum2) - MMin(nRecNum1, nRecNum2));
			m_nCurRowDiffs += nLineDiff;
			m_nCurDiffs += (m_vecField.size() * nLineDiff);
		}
		oDbf1.Close();
		oDbf2.Close();

		return (m_nCurDiffs == 0 && m_nCurRowDiffs == 0);
	}
};

#endif // __F_DBF_H__
