/* ===========================================================================
 * FDBFConcurrent.h —— 单例管理 + 高并发同文件 DBF 读写引擎
 *
 * 设计目标：
 *   1. 同一进程内针对同一物理 DBF 文件通过 CDbfManager 维护唯一共享实例
 *      （规范化路径去重 + 读写无缝升级 + 统一生命周期管理）。
 *   2. 多线程并发读写同一文件：
 *      - 读路径：读锁并发 + 4096 行分块内存缓存（可选 CACHE_DIRECT 直读），
 *        零拷贝视图 CDbfRowView / 零堆分配数值解析。
 *      - 写路径：锁外无锁格式化（CDbfRowBuilder / CDbfBatchBuilder），
 *        极短临界区入队，Leader-Follower 组提交（Group Commit）批量合并
 *        PWrite（支持 FLUSH_GROUP_COMMIT / FLUSH_GROUP_FSYNC / FLUSH_BUFFERED）。
 *   3. 与 FDBF.h（CPDbf）共享字段编码/格式化/解析逻辑，落盘字节 100% 一致。
 * =========================================================================== */
#ifndef __F_DBF_CONCURRENT_H__
#define __F_DBF_CONCURRENT_H__

#include "FDBF.h"

#include <atomic>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <unordered_map>

#ifndef _WIN32
#include <pthread.h>
#endif

// ---------------------------------------------------------------------------
// 跨平台读写锁（C++11 环境无 std::shared_mutex，使用系统原生原语）
// ---------------------------------------------------------------------------
class CDbfRWLock
{
public:
	CDbfRWLock()
	{
#ifdef _WIN32
		InitializeSRWLock(&m_lock);
#else
		pthread_rwlock_init(&m_lock, NULL);
#endif
	}
	~CDbfRWLock()
	{
#ifndef _WIN32
		pthread_rwlock_destroy(&m_lock);
#endif
	}

	inline void LockShared()
	{
#ifdef _WIN32
		AcquireSRWLockShared(&m_lock);
#else
		pthread_rwlock_rdlock(&m_lock);
#endif
	}

	inline void UnlockShared()
	{
#ifdef _WIN32
		ReleaseSRWLockShared(&m_lock);
#else
		pthread_rwlock_unlock(&m_lock);
#endif
	}

	inline void LockExclusive()
	{
#ifdef _WIN32
		AcquireSRWLockExclusive(&m_lock);
#else
		pthread_rwlock_wrlock(&m_lock);
#endif
	}

	inline void UnlockExclusive()
	{
#ifdef _WIN32
		ReleaseSRWLockExclusive(&m_lock);
#else
		pthread_rwlock_unlock(&m_lock);
#endif
	}

private:
	CDbfRWLock(const CDbfRWLock&) = delete;
	CDbfRWLock& operator=(const CDbfRWLock&) = delete;

#ifdef _WIN32
	SRWLOCK          m_lock;
#else
	pthread_rwlock_t m_lock;
#endif
};

class CDbfReadGuard
{
public:
	explicit CDbfReadGuard(CDbfRWLock& lock) : m_lock(lock) { m_lock.LockShared(); }
	~CDbfReadGuard() { m_lock.UnlockShared(); }
private:
	CDbfReadGuard(const CDbfReadGuard&) = delete;
	CDbfReadGuard& operator=(const CDbfReadGuard&) = delete;
	CDbfRWLock& m_lock;
};

class CDbfWriteGuard
{
public:
	explicit CDbfWriteGuard(CDbfRWLock& lock) : m_lock(lock) { m_lock.LockExclusive(); }
	~CDbfWriteGuard() { m_lock.UnlockExclusive(); }
private:
	CDbfWriteGuard(const CDbfWriteGuard&) = delete;
	CDbfWriteGuard& operator=(const CDbfWriteGuard&) = delete;
	CDbfRWLock& m_lock;
};

// ---------------------------------------------------------------------------
// 规范化路径（将同一物理文件的不同写法映射到相同单例 Key）
// ---------------------------------------------------------------------------
static inline std::string PDBF_CanonicalPath(const std::string& strPath)
{
	if (strPath.empty())
	{
		return strPath;
	}
#ifdef _WIN32
	char szStack[MAX_PATH];
	DWORD nNeed = GetFullPathNameA(strPath.c_str(), MAX_PATH, szStack, NULL);
	std::string strFull;
	if (nNeed > 0 && nNeed < MAX_PATH)
	{
		strFull.assign(szStack, nNeed);
	}
	else if (nNeed >= MAX_PATH)
	{
		std::vector<char> vecBuf((size_t)nNeed + 1, '\0');
		DWORD nGot = GetFullPathNameA(strPath.c_str(), nNeed + 1, &vecBuf[0], NULL);
		if (nGot > 0)
		{
			strFull.assign(&vecBuf[0], nGot);
		}
		else
		{
			strFull = strPath;
		}
	}
	else
	{
		strFull = strPath;
	}
	for (size_t i = 0; i < strFull.size(); ++i)
	{
		char c = strFull[i];
		if (c == '\\')
		{
			c = '/';
		}
		else if (c >= 'A' && c <= 'Z')
		{
			c = (char)(c + ('a' - 'A'));
		}
		strFull[i] = c;
	}
	// 保留盘符根目录 "c:/"，去掉其他末尾 '/'
	while (strFull.size() > 3 && strFull.back() == '/')
	{
		strFull.pop_back();
	}
	return strFull;
#else
	std::string strResolved = PDBF_ResolveCase(strPath);
	char* pReal = realpath(strResolved.c_str(), NULL);
	if (pReal != NULL)
	{
		std::string strOut(pReal);
		free(pReal);
		return strOut;
	}
	// 目标文件尚未创建时，规范化其父目录
	std::string strDir = PDBF_DirOf(strResolved);
	std::string strBase = PDBF_BaseOf(strResolved);
	std::string strDirQuery = strDir.empty() ? std::string(".") : strDir;
	char* pDirReal = realpath(strDirQuery.c_str(), NULL);
	if (pDirReal != NULL)
	{
		std::string strOut(pDirReal);
		free(pDirReal);
		if (strOut.empty() || strOut.back() != '/')
		{
			strOut.push_back('/');
		}
		strOut += strBase;
		return strOut;
	}
	return strResolved;
#endif
}

// ---------------------------------------------------------------------------
// 原始系统定位 I/O 封装（绕过 stdio 缓冲与单文件指针锁，支持无锁并发 PRead）
// ---------------------------------------------------------------------------
class CDbfOsFile
{
public:
	CDbfOsFile()
	{
#ifdef _WIN32
		m_hFile = INVALID_HANDLE_VALUE;
#else
		m_fd = -1;
#endif
	}
	~CDbfOsFile()
	{
		Close();
	}

	inline bool IsOpen() const
	{
#ifdef _WIN32
		return m_hFile != INVALID_HANDLE_VALUE;
#else
		return m_fd >= 0;
#endif
	}

	bool Open(const std::string& strPath, bool bReadOnly, bool bCreateTruncate, int& nOutErr)
	{
		Close();
		nOutErr = 0;
		const int MAX_TRY = 3;
		for (int i = 0; i < MAX_TRY; ++i)
		{
#ifdef _WIN32
			DWORD dwAccess = bReadOnly ? GENERIC_READ : (GENERIC_READ | GENERIC_WRITE);
			DWORD dwShare = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;
			DWORD dwDisp = bCreateTruncate ? CREATE_ALWAYS : OPEN_EXISTING;
			HANDLE h = CreateFileA(
				strPath.c_str(), dwAccess, dwShare, NULL, dwDisp,
				FILE_ATTRIBUTE_NORMAL, NULL);
			if (h != INVALID_HANDLE_VALUE)
			{
				m_hFile = h;
				return true;
			}
			nOutErr = (int)GetLastError();
#else
			int flags = bReadOnly
				? O_RDONLY
				: (bCreateTruncate ? (O_RDWR | O_CREAT | O_TRUNC) : O_RDWR);
			int fd = open(strPath.c_str(), flags, 0644);
			if (fd >= 0)
			{
				m_fd = fd;
				return true;
			}
			nOutErr = errno != 0 ? errno : ENOENT;
#endif
			if (i + 1 < MAX_TRY)
			{
				PDBF_SleepMs(20 * (i + 1));
			}
		}
		return false;
	}

	void Close()
	{
#ifdef _WIN32
		if (m_hFile != INVALID_HANDLE_VALUE)
		{
			CloseHandle(m_hFile);
			m_hFile = INVALID_HANDLE_VALUE;
		}
#else
		if (m_fd >= 0)
		{
			close(m_fd);
			m_fd = -1;
		}
#endif
	}

	bool PRead(void* pBuf, size_t nLen, uint64_t nOffset) const
	{
		if (!IsOpen()) return false;
		if (nLen == 0) return true;
		size_t nDone = 0;
		while (nDone < nLen)
		{
#ifdef _WIN32
			const size_t nMaxChunk = (size_t)0x7FFFFFFFUL;
			const size_t nRem = nLen - nDone;
			const DWORD dwReq = (DWORD)(nRem < nMaxChunk ? nRem : nMaxChunk);
			const uint64_t curOff = nOffset + nDone;
			OVERLAPPED ov;
			memset(&ov, 0, sizeof(ov));
			ov.Offset = (DWORD)(curOff & 0xFFFFFFFFULL);
			ov.OffsetHigh = (DWORD)(curOff >> 32);
			DWORD dwGot = 0;
			if (!ReadFile(m_hFile, (char*)pBuf + nDone, dwReq, &dwGot, &ov) || dwGot == 0)
			{
				return false;
			}
			nDone += (size_t)dwGot;
#else
			ssize_t nGot = pread(m_fd, (char*)pBuf + nDone, nLen - nDone, (off_t)(nOffset + nDone));
			if (nGot < 0)
			{
				if (errno == EINTR) continue;
				return false;
			}
			if (nGot == 0) return false;
			nDone += (size_t)nGot;
#endif
		}
		return true;
	}

	bool PWrite(const void* pBuf, size_t nLen, uint64_t nOffset)
	{
		if (!IsOpen()) return false;
		if (nLen == 0) return true;
		size_t nDone = 0;
		while (nDone < nLen)
		{
#ifdef _WIN32
			const size_t nMaxChunk = (size_t)0x7FFFFFFFUL;
			const size_t nRem = nLen - nDone;
			const DWORD dwReq = (DWORD)(nRem < nMaxChunk ? nRem : nMaxChunk);
			const uint64_t curOff = nOffset + nDone;
			OVERLAPPED ov;
			memset(&ov, 0, sizeof(ov));
			ov.Offset = (DWORD)(curOff & 0xFFFFFFFFULL);
			ov.OffsetHigh = (DWORD)(curOff >> 32);
			DWORD dwWritten = 0;
			if (!WriteFile(m_hFile, (const char*)pBuf + nDone, dwReq, &dwWritten, &ov) || dwWritten == 0)
			{
				return false;
			}
			nDone += (size_t)dwWritten;
#else
			ssize_t nWritten = pwrite(m_fd, (const char*)pBuf + nDone, nLen - nDone, (off_t)(nOffset + nDone));
			if (nWritten < 0)
			{
				if (errno == EINTR) continue;
				return false;
			}
			if (nWritten == 0) return false;
			nDone += (size_t)nWritten;
#endif
		}
		return true;
	}

	bool Sync()
	{
		if (!IsOpen()) return false;
#ifdef _WIN32
		return FlushFileBuffers(m_hFile) != FALSE;
#else
		return fsync(m_fd) == 0;
#endif
	}

	bool Truncate(uint64_t nSize)
	{
		if (!IsOpen()) return false;
#ifdef _WIN32
		LARGE_INTEGER li;
		li.QuadPart = (LONGLONG)nSize;
		if (!SetFilePointerEx(m_hFile, li, NULL, FILE_BEGIN))
		{
			return false;
		}
		return SetEndOfFile(m_hFile) != FALSE;
#else
		return ftruncate(m_fd, (off_t)nSize) == 0;
#endif
	}

	bool Size(uint64_t& nOutSize) const
	{
		if (!IsOpen()) return false;
#ifdef _WIN32
		LARGE_INTEGER li;
		if (!GetFileSizeEx(m_hFile, &li))
		{
			return false;
		}
		nOutSize = (uint64_t)li.QuadPart;
		return true;
#else
		struct stat st;
		if (fstat(m_fd, &st) != 0)
		{
			return false;
		}
		nOutSize = (uint64_t)st.st_size;
		return true;
#endif
	}

	void Swap(CDbfOsFile& other)
	{
#ifdef _WIN32
		HANDLE tmp = m_hFile;
		m_hFile = other.m_hFile;
		other.m_hFile = tmp;
#else
		int tmp = m_fd;
		m_fd = other.m_fd;
		other.m_fd = tmp;
#endif
	}

private:
	CDbfOsFile(const CDbfOsFile&) = delete;
	CDbfOsFile& operator=(const CDbfOsFile&) = delete;

#ifdef _WIN32
	HANDLE m_hFile;
#else
	int    m_fd;
#endif
};

// ---------------------------------------------------------------------------
// 不可变表结构描述符（多线程共享、零锁查询）
// ---------------------------------------------------------------------------
class CDbfSchema
{
public:
	CDbfSchema()
		: m_nRemarkLen(0)
		, m_nRecordOffset(0)
	{
	}

	CDbfSchema(const TDbfHeader& hdr, size_t nRemarkLen, const std::vector<TDbfField>& vecFields)
		: m_baseHeader(hdr)
		, m_nRemarkLen(nRemarkLen)
		, m_nRecordOffset((size_t)hdr.nHeaderLen + nRemarkLen)
		, m_vecFields(vecFields)
	{
		m_oFieldMap.Build(m_vecFields);
	}

	inline size_t FieldCount() const { return m_vecFields.size(); }
	inline size_t RecLen() const { return (size_t)m_baseHeader.nRecLen; }
	inline size_t HeaderLen() const { return (size_t)m_baseHeader.nHeaderLen; }
	inline size_t RemarkLen() const { return m_nRemarkLen; }
	inline size_t RecordOffset() const { return m_nRecordOffset; }
	inline const TDbfHeader& BaseHeader() const { return m_baseHeader; }
	inline const std::vector<TDbfField>& Fields() const { return m_vecFields; }
	inline const TDbfField& Field(size_t nCol) const { return m_vecFields[nCol]; }

	inline size_t GetFieldIndex(const std::string& strName) const
	{
		return m_oFieldMap.Find(strName, m_vecFields);
	}
	inline size_t GetFieldIndex(const char* pName, size_t nLen) const
	{
		return m_oFieldMap.Find(pName, nLen, m_vecFields);
	}

private:
	TDbfHeader             m_baseHeader;
	size_t                 m_nRemarkLen;
	size_t                 m_nRecordOffset;
	std::vector<TDbfField> m_vecFields;
	CDbfFieldMap           m_oFieldMap;
};

// ---------------------------------------------------------------------------
// 无锁单行构建器（各工作线程本地格式化，提交时仅做极短内存拷贝）
// ---------------------------------------------------------------------------
class CDbfRowBuilder
{
public:
	explicit CDbfRowBuilder(const std::shared_ptr<const CDbfSchema>& schema, bool bAutoCharset = true)
		: m_schema(schema)
		, m_bAutoCharset(bAutoCharset)
	{
		const size_t nRecLen = m_schema ? m_schema->RecLen() : 0;
		if (nRecLen > sizeof(m_inlineBuf))
		{
			m_heapBuf.resize(nRecLen, ' ');
		}
		Reset();
	}

	inline void SetAutoCharset(bool bEnable) { m_bAutoCharset = bEnable; }

	inline void Reset()
	{
		if (!m_schema) return;
		char* p = WritableData();
		if (p)
		{
			memset(p, ' ', m_schema->RecLen());
		}
	}

	inline void SetDeleted(bool bDeleted)
	{
		char* p = WritableData();
		if (p && m_schema && m_schema->RecLen() > 0)
		{
			p[0] = bDeleted ? '*' : ' ';
		}
	}

	inline int SetString(size_t nCol, const std::string& strVal)
	{
		return SetStringRaw(nCol, strVal.data(), strVal.size());
	}
	inline int SetString(size_t nCol, const char* szVal)
	{
		return SetStringRaw(nCol, szVal, szVal ? strlen(szVal) : 0);
	}
	inline int SetString(const std::string& strName, const std::string& strVal)
	{
		if (!m_schema) return CIDbf::DBF_PARA_ERROR;
		return SetString(m_schema->GetFieldIndex(strName), strVal);
	}

	inline int SetInt(size_t nCol, int nVal)
	{
		if (!m_schema || nCol >= m_schema->FieldCount()) return CIDbf::DBF_PARA_ERROR;
		const TDbfField& f = m_schema->Field(nCol);
		PDBF_FastIntToField(WritableData() + f.nPosition, f.cLength, (long long)nVal, ' ');
		return CIDbf::DBF_SUCC;
	}
	inline int SetInt(const std::string& strName, int nVal)
	{
		if (!m_schema) return CIDbf::DBF_PARA_ERROR;
		return SetInt(m_schema->GetFieldIndex(strName), nVal);
	}

	inline int SetLong(size_t nCol, long long nVal)
	{
		if (!m_schema || nCol >= m_schema->FieldCount()) return CIDbf::DBF_PARA_ERROR;
		const TDbfField& f = m_schema->Field(nCol);
		PDBF_FastIntToField(WritableData() + f.nPosition, f.cLength, nVal, ' ');
		return CIDbf::DBF_SUCC;
	}
	inline int SetLong(const std::string& strName, long long nVal)
	{
		if (!m_schema) return CIDbf::DBF_PARA_ERROR;
		return SetLong(m_schema->GetFieldIndex(strName), nVal);
	}

	inline int SetDouble(size_t nCol, double fVal)
	{
		if (!m_schema || nCol >= m_schema->FieldCount()) return CIDbf::DBF_PARA_ERROR;
		const TDbfField& f = m_schema->Field(nCol);
		PDBF_FastDoubleToField(WritableData() + f.nPosition, f.cLength, (int)f.cPrecisionLength, fVal, ' ');
		return CIDbf::DBF_SUCC;
	}
	inline int SetDouble(const std::string& strName, double fVal)
	{
		if (!m_schema) return CIDbf::DBF_PARA_ERROR;
		return SetDouble(m_schema->GetFieldIndex(strName), fVal);
	}

	inline const char* Data() const
	{
		if (!m_schema) return NULL;
		return m_heapBuf.empty() ? m_inlineBuf : &m_heapBuf[0];
	}
	inline size_t Size() const { return m_schema ? m_schema->RecLen() : 0; }
	inline const std::shared_ptr<const CDbfSchema>& Schema() const { return m_schema; }

private:
	inline int SetStringRaw(size_t nCol, const char* pData, size_t nLen)
	{
		if (!m_schema || nCol >= m_schema->FieldCount()) return CIDbf::DBF_PARA_ERROR;
		const TDbfField& f = m_schema->Field(nCol);
		PDBF_FillFieldRaw(WritableData() + f.nPosition, f.cLength, pData, nLen, ' ', m_bAutoCharset);
		return CIDbf::DBF_SUCC;
	}

	inline char* WritableData()
	{
		if (!m_schema) return NULL;
		return m_heapBuf.empty() ? m_inlineBuf : &m_heapBuf[0];
	}

	std::shared_ptr<const CDbfSchema> m_schema;
	char                              m_inlineBuf[512];
	std::vector<char>                 m_heapBuf;
	bool                              m_bAutoCharset;
};

// ---------------------------------------------------------------------------
// 无锁批量构建器（多行本地构建后一次性 AppendBatch）
// ---------------------------------------------------------------------------
class CDbfBatchBuilder
{
public:
	explicit CDbfBatchBuilder(
		const std::shared_ptr<const CDbfSchema>& schema,
		size_t nReserveRows = 0,
		bool bAutoCharset = true)
		: m_schema(schema)
		, m_nCapacity(0)
		, m_nCount(0)
		, m_nCurRow(0)
		, m_bAutoCharset(bAutoCharset)
	{
		if (nReserveRows > 0)
		{
			Reserve(nReserveRows);
		}
	}

	inline void SetAutoCharset(bool bEnable) { m_bAutoCharset = bEnable; }

	void Reserve(size_t nRows)
	{
		if (!m_schema || nRows <= m_nCapacity) return;
		const size_t recLen = m_schema->RecLen();
		m_buf.resize(nRows * recLen, ' ');
		m_nCapacity = nRows;
	}

	inline void Reset()
	{
		m_nCount = 0;
		m_nCurRow = 0;
	}

	inline bool Go(size_t iRow)
	{
		if (!m_schema) return false;
		const size_t recLen = m_schema->RecLen();
		if (iRow >= m_nCapacity)
		{
			size_t nNewCap = m_nCapacity ? m_nCapacity * 2 : 64;
			while (nNewCap <= iRow) nNewCap *= 2;
			m_buf.resize(nNewCap * recLen, ' ');
			m_nCapacity = nNewCap;
		}
		if (iRow >= m_nCount)
		{
			// 将跳过的/新进入的行区间清空为空格，保证 Reset() O(1) 且字段无脏字节
			memset(&m_buf[m_nCount * recLen], ' ', (iRow + 1 - m_nCount) * recLen);
			m_nCount = iRow + 1;
		}
		m_nCurRow = iRow;
		return true;
	}

	inline void SetDeleted(bool bDeleted)
	{
		char* p = CurRowPtr();
		if (p && m_schema && m_schema->RecLen() > 0)
		{
			p[0] = bDeleted ? '*' : ' ';
		}
	}

	inline int SetString(size_t nCol, const std::string& strVal)
	{
		return SetStringRaw(nCol, strVal.data(), strVal.size());
	}
	inline int SetString(size_t nCol, const char* szVal)
	{
		return SetStringRaw(nCol, szVal, szVal ? strlen(szVal) : 0);
	}
	inline int SetString(const std::string& strName, const std::string& strVal)
	{
		if (!m_schema) return CIDbf::DBF_PARA_ERROR;
		return SetString(m_schema->GetFieldIndex(strName), strVal);
	}

	inline int SetInt(size_t nCol, int nVal)
	{
		char* p = CurRowPtr();
		if (!p || !m_schema || nCol >= m_schema->FieldCount()) return CIDbf::DBF_PARA_ERROR;
		const TDbfField& f = m_schema->Field(nCol);
		PDBF_FastIntToField(p + f.nPosition, f.cLength, (long long)nVal, ' ');
		return CIDbf::DBF_SUCC;
	}
	inline int SetInt(const std::string& strName, int nVal)
	{
		if (!m_schema) return CIDbf::DBF_PARA_ERROR;
		return SetInt(m_schema->GetFieldIndex(strName), nVal);
	}

	inline int SetLong(size_t nCol, long long nVal)
	{
		char* p = CurRowPtr();
		if (!p || !m_schema || nCol >= m_schema->FieldCount()) return CIDbf::DBF_PARA_ERROR;
		const TDbfField& f = m_schema->Field(nCol);
		PDBF_FastIntToField(p + f.nPosition, f.cLength, nVal, ' ');
		return CIDbf::DBF_SUCC;
	}
	inline int SetLong(const std::string& strName, long long nVal)
	{
		if (!m_schema) return CIDbf::DBF_PARA_ERROR;
		return SetLong(m_schema->GetFieldIndex(strName), nVal);
	}

	inline int SetDouble(size_t nCol, double fVal)
	{
		char* p = CurRowPtr();
		if (!p || !m_schema || nCol >= m_schema->FieldCount()) return CIDbf::DBF_PARA_ERROR;
		const TDbfField& f = m_schema->Field(nCol);
		PDBF_FastDoubleToField(p + f.nPosition, f.cLength, (int)f.cPrecisionLength, fVal, ' ');
		return CIDbf::DBF_SUCC;
	}
	inline int SetDouble(const std::string& strName, double fVal)
	{
		if (!m_schema) return CIDbf::DBF_PARA_ERROR;
		return SetDouble(m_schema->GetFieldIndex(strName), fVal);
	}

	inline const char* Data() const { return m_buf.empty() ? NULL : &m_buf[0]; }
	inline size_t Count() const { return m_nCount; }
	inline size_t DataSize() const { return m_schema ? m_nCount * m_schema->RecLen() : 0; }
	inline const std::shared_ptr<const CDbfSchema>& Schema() const { return m_schema; }

private:
	inline int SetStringRaw(size_t nCol, const char* pData, size_t nLen)
	{
		char* p = CurRowPtr();
		if (!p || !m_schema || nCol >= m_schema->FieldCount()) return CIDbf::DBF_PARA_ERROR;
		const TDbfField& f = m_schema->Field(nCol);
		PDBF_FillFieldRaw(p + f.nPosition, f.cLength, pData, nLen, ' ', m_bAutoCharset);
		return CIDbf::DBF_SUCC;
	}

	inline char* CurRowPtr()
	{
		if (!m_schema || m_nCurRow >= m_nCount) return NULL;
		return &m_buf[m_nCurRow * m_schema->RecLen()];
	}

	std::shared_ptr<const CDbfSchema> m_schema;
	std::vector<char>                 m_buf;
	size_t                            m_nCapacity;
	size_t                            m_nCount;
	size_t                            m_nCurRow;
	bool                              m_bAutoCharset;
};

// ---------------------------------------------------------------------------
// 轻量零拷贝行视图（用于 CDbfBatchReader 遍历）
// ---------------------------------------------------------------------------
class CDbfRowView
{
public:
	CDbfRowView()
		: m_pRow(NULL)
		, m_nRecNo(0)
	{
	}
	CDbfRowView(const std::shared_ptr<const CDbfSchema>& schema, const char* pRow, size_t nRecNo)
		: m_schema(schema)
		, m_pRow(pRow)
		, m_nRecNo(nRecNo)
	{
	}

	inline bool Valid() const { return m_schema && m_pRow != NULL; }
	inline size_t RecNo() const { return m_nRecNo; }
	inline bool IsDeleted() const { return Valid() && m_schema->RecLen() > 0 && m_pRow[0] == '*'; }
	inline const char* RawData() const { return m_pRow; }
	inline size_t RawSize() const { return m_schema ? m_schema->RecLen() : 0; }

	inline int GetString(size_t nCol, std::string& strOut) const
	{
		if (!Valid() || nCol >= m_schema->FieldCount()) return CIDbf::DBF_PARA_ERROR;
		const TDbfField& f = m_schema->Field(nCol);
		strOut.assign(m_pRow + f.nPosition, f.cLength);
		return CIDbf::DBF_SUCC;
	}
	inline int GetString(const std::string& strName, std::string& strOut) const
	{
		if (!Valid()) return CIDbf::DBF_PARA_ERROR;
		return GetString(m_schema->GetFieldIndex(strName), strOut);
	}
	inline std::string GetString(size_t nCol) const
	{
		std::string s;
		GetString(nCol, s);
		return s;
	}
	inline std::string GetString(const std::string& strName) const
	{
		std::string s;
		GetString(strName, s);
		return s;
	}
	inline std::string GetStringTrimmed(size_t nCol) const
	{
		if (!Valid() || nCol >= m_schema->FieldCount()) return std::string();
		const TDbfField& f = m_schema->Field(nCol);
		const char* p = m_pRow + f.nPosition;
		size_t b = 0;
		size_t e = f.cLength;
		while (b < e && isspace((unsigned char)p[b])) ++b;
		while (e > b && isspace((unsigned char)p[e - 1])) --e;
		return std::string(p + b, e - b);
	}
	inline std::string GetStringTrimmed(const std::string& strName) const
	{
		if (!Valid()) return std::string();
		return GetStringTrimmed(m_schema->GetFieldIndex(strName));
	}

	inline int GetInt(size_t nCol, int& nOut) const
	{
		if (!Valid() || nCol >= m_schema->FieldCount()) return CIDbf::DBF_PARA_ERROR;
		const TDbfField& f = m_schema->Field(nCol);
		nOut = PDBF_FastParseInt(m_pRow + f.nPosition, f.cLength);
		return CIDbf::DBF_SUCC;
	}
	inline int GetInt(const std::string& strName, int& nOut) const
	{
		if (!Valid()) return CIDbf::DBF_PARA_ERROR;
		return GetInt(m_schema->GetFieldIndex(strName), nOut);
	}
	inline int GetInt(size_t nCol) const { int v = 0; GetInt(nCol, v); return v; }
	inline int GetInt(const std::string& strName) const { int v = 0; GetInt(strName, v); return v; }

	inline int GetLong(size_t nCol, long& nOut) const
	{
		if (!Valid() || nCol >= m_schema->FieldCount()) return CIDbf::DBF_PARA_ERROR;
		const TDbfField& f = m_schema->Field(nCol);
		nOut = PDBF_FastParseLong(m_pRow + f.nPosition, f.cLength);
		return CIDbf::DBF_SUCC;
	}
	inline int GetLong(const std::string& strName, long& nOut) const
	{
		if (!Valid()) return CIDbf::DBF_PARA_ERROR;
		return GetLong(m_schema->GetFieldIndex(strName), nOut);
	}
	inline long GetLong(size_t nCol) const { long v = 0; GetLong(nCol, v); return v; }
	inline long GetLong(const std::string& strName) const { long v = 0; GetLong(strName, v); return v; }

	inline int GetDouble(size_t nCol, double& fOut) const
	{
		if (!Valid() || nCol >= m_schema->FieldCount()) return CIDbf::DBF_PARA_ERROR;
		const TDbfField& f = m_schema->Field(nCol);
		fOut = PDBF_FastParseDouble(m_pRow + f.nPosition, f.cLength);
		return CIDbf::DBF_SUCC;
	}
	inline int GetDouble(const std::string& strName, double& fOut) const
	{
		if (!Valid()) return CIDbf::DBF_PARA_ERROR;
		return GetDouble(m_schema->GetFieldIndex(strName), fOut);
	}
	inline double GetDouble(size_t nCol) const { double v = 0.0; GetDouble(nCol, v); return v; }
	inline double GetDouble(const std::string& strName) const { double v = 0.0; GetDouble(strName, v); return v; }

private:
	std::shared_ptr<const CDbfSchema> m_schema;
	const char*                       m_pRow;
	size_t                            m_nRecNo;
};

// ---------------------------------------------------------------------------
// 单行快照读取器（值语义，带栈内联缓冲，与并发写完全隔离）
// ---------------------------------------------------------------------------
class CDbfRowReader
{
public:
	CDbfRowReader() : m_nRecNo(0) {}

	char* PrepareBuffer(const std::shared_ptr<const CDbfSchema>& schema, size_t nRecNo)
	{
		m_schema = schema;
		m_nRecNo = nRecNo;
		const size_t nRecLen = m_schema ? m_schema->RecLen() : 0;
		if (nRecLen > sizeof(m_inlineBuf))
		{
			m_heapBuf.resize(nRecLen);
			return &m_heapBuf[0];
		}
		m_heapBuf.clear();
		return m_inlineBuf;
	}

	inline CDbfRowView View() const
	{
		return CDbfRowView(m_schema, RawData(), m_nRecNo);
	}

	inline bool Valid() const { return m_schema != NULL; }
	inline size_t RecNo() const { return m_nRecNo; }
	inline bool IsDeleted() const { return View().IsDeleted(); }
	inline const char* RawData() const
	{
		if (!m_schema) return NULL;
		return m_heapBuf.empty() ? m_inlineBuf : &m_heapBuf[0];
	}
	inline size_t RawSize() const { return m_schema ? m_schema->RecLen() : 0; }
	inline const std::shared_ptr<const CDbfSchema>& Schema() const { return m_schema; }

	inline int GetString(size_t nCol, std::string& strOut) const { return View().GetString(nCol, strOut); }
	inline int GetString(const std::string& strName, std::string& strOut) const { return View().GetString(strName, strOut); }
	inline std::string GetString(size_t nCol) const { return View().GetString(nCol); }
	inline std::string GetString(const std::string& strName) const { return View().GetString(strName); }
	inline std::string GetStringTrimmed(size_t nCol) const { return View().GetStringTrimmed(nCol); }
	inline std::string GetStringTrimmed(const std::string& strName) const { return View().GetStringTrimmed(strName); }

	inline int GetInt(size_t nCol, int& nOut) const { return View().GetInt(nCol, nOut); }
	inline int GetInt(const std::string& strName, int& nOut) const { return View().GetInt(strName, nOut); }
	inline int GetInt(size_t nCol) const { return View().GetInt(nCol); }
	inline int GetInt(const std::string& strName) const { return View().GetInt(strName); }

	inline int GetLong(size_t nCol, long& nOut) const { return View().GetLong(nCol, nOut); }
	inline int GetLong(const std::string& strName, long& nOut) const { return View().GetLong(strName, nOut); }
	inline long GetLong(size_t nCol) const { return View().GetLong(nCol); }
	inline long GetLong(const std::string& strName) const { return View().GetLong(strName); }

	inline int GetDouble(size_t nCol, double& fOut) const { return View().GetDouble(nCol, fOut); }
	inline int GetDouble(const std::string& strName, double& fOut) const { return View().GetDouble(strName, fOut); }
	inline double GetDouble(size_t nCol) const { return View().GetDouble(nCol); }
	inline double GetDouble(const std::string& strName) const { return View().GetDouble(strName); }

private:
	std::shared_ptr<const CDbfSchema> m_schema;
	char                              m_inlineBuf[512];
	std::vector<char>                 m_heapBuf;
	size_t                            m_nRecNo;
};

// ---------------------------------------------------------------------------
// 批量快照读取器（一次锁拷贝一批记录，随后无锁遍历）
// ---------------------------------------------------------------------------
class CDbfBatchReader
{
public:
	CDbfBatchReader() : m_nStartRec(0), m_nCount(0) {}

	char* Prepare(const std::shared_ptr<const CDbfSchema>& schema, size_t nStartRec, size_t nCount)
	{
		m_schema = schema;
		m_nStartRec = nStartRec;
		m_nCount = nCount;
		const size_t totalBytes = (m_schema && nCount > 0) ? (nCount * m_schema->RecLen()) : 0;
		if (totalBytes > m_buf.size())
		{
			m_buf.resize(totalBytes);
		}
		return totalBytes > 0 ? &m_buf[0] : NULL;
	}

	inline void ResetCount(size_t nActualCount) { m_nCount = nActualCount; }
	inline size_t Count() const { return m_nCount; }
	inline size_t StartRec() const { return m_nStartRec; }
	inline const std::shared_ptr<const CDbfSchema>& Schema() const { return m_schema; }

	inline CDbfRowView Row(size_t i) const
	{
		if (!m_schema || i >= m_nCount)
		{
			return CDbfRowView();
		}
		return CDbfRowView(m_schema, &m_buf[i * m_schema->RecLen()], m_nStartRec + i);
	}

private:
	std::shared_ptr<const CDbfSchema> m_schema;
	std::vector<char>                 m_buf;
	size_t                            m_nStartRec;
	size_t                            m_nCount;
};

// ---------------------------------------------------------------------------
// 分块内存记录存储（每块 4096 行，追加不搬移已有内存块）
// ---------------------------------------------------------------------------
class CDbfChunkStore
{
public:
	static const size_t CHUNK_BITS = 12;
	static const size_t CHUNK_ROWS = (size_t)1 << CHUNK_BITS;
	static const size_t CHUNK_MASK = CHUNK_ROWS - 1;

	CDbfChunkStore() : m_nRecLen(0), m_nRecNum(0) {}

	void Init(size_t nRecLen)
	{
		Clear();
		m_nRecLen = nRecLen;
	}

	void Clear()
	{
		m_chunks.clear();
		m_nRecNum = 0;
	}

	inline size_t RecNum() const { return m_nRecNum; }
	inline size_t RecLen() const { return m_nRecLen; }
	inline size_t MemoryBytes() const { return m_chunks.size() * CHUNK_ROWS * m_nRecLen; }

	bool LoadFromOsFile(CDbfOsFile& file, uint64_t nRecordOffset, size_t nRecNum)
	{
		Clear();
		if (nRecNum == 0)
		{
			return true;
		}
		if (m_nRecLen == 0)
		{
			return false;
		}
		const size_t nChunks = (nRecNum + CHUNK_ROWS - 1) / CHUNK_ROWS;
		m_chunks.reserve(nChunks);
		for (size_t c = 0; c < nChunks; ++c)
		{
			std::unique_ptr<char[]> chunk(new char[CHUNK_ROWS * m_nRecLen]);
			size_t nRowsThis = CHUNK_ROWS;
			if (c + 1 == nChunks)
			{
				size_t rem = nRecNum - c * CHUNK_ROWS;
				nRowsThis = rem;
			}
			const uint64_t off = nRecordOffset + (uint64_t)(c * CHUNK_ROWS) * (uint64_t)m_nRecLen;
			if (!file.PRead(chunk.get(), nRowsThis * m_nRecLen, off))
			{
				Clear();
				return false;
			}
			m_chunks.push_back(std::move(chunk));
		}
		m_nRecNum = nRecNum;
		return true;
	}

	void AppendRaw(const char* pData, size_t nRows)
	{
		if (pData == NULL || nRows == 0 || m_nRecLen == 0)
		{
			return;
		}
		size_t nCopied = 0;
		while (nCopied < nRows)
		{
			const size_t cIdx = m_nRecNum >> CHUNK_BITS;
			const size_t rIdx = m_nRecNum & CHUNK_MASK;
			if (cIdx >= m_chunks.size())
			{
				std::unique_ptr<char[]> chunk(new char[CHUNK_ROWS * m_nRecLen]);
				m_chunks.push_back(std::move(chunk));
			}
			const size_t nAvail = CHUNK_ROWS - rIdx;
			const size_t nRem = nRows - nCopied;
			const size_t nTake = nRem < nAvail ? nRem : nAvail;
			memcpy(m_chunks[cIdx].get() + rIdx * m_nRecLen,
				pData + nCopied * m_nRecLen,
				nTake * m_nRecLen);
			m_nRecNum += nTake;
			nCopied += nTake;
		}
	}

	inline bool ReadRow(size_t nRecNo, char* pOut) const
	{
		if (nRecNo >= m_nRecNum || pOut == NULL) return false;
		const size_t cIdx = nRecNo >> CHUNK_BITS;
		const size_t rIdx = nRecNo & CHUNK_MASK;
		memcpy(pOut, m_chunks[cIdx].get() + rIdx * m_nRecLen, m_nRecLen);
		return true;
	}

	inline bool ReadBatch(size_t nStart, size_t nCount, char* pOut) const
	{
		if (nStart > m_nRecNum || nCount > m_nRecNum - nStart || pOut == NULL) return false;
		size_t nCopied = 0;
		size_t cur = nStart;
		while (nCopied < nCount)
		{
			const size_t cIdx = cur >> CHUNK_BITS;
			const size_t rIdx = cur & CHUNK_MASK;
			const size_t nAvail = CHUNK_ROWS - rIdx;
			const size_t nRem = nCount - nCopied;
			const size_t nTake = nRem < nAvail ? nRem : nAvail;
			memcpy(pOut + nCopied * m_nRecLen,
				m_chunks[cIdx].get() + rIdx * m_nRecLen,
				nTake * m_nRecLen);
			cur += nTake;
			nCopied += nTake;
		}
		return true;
	}

	inline bool ReadField(size_t nRecNo, size_t nFieldPos, size_t nFieldLen, char* pOut) const
	{
		if (nRecNo >= m_nRecNum || pOut == NULL) return false;
		const size_t cIdx = nRecNo >> CHUNK_BITS;
		const size_t rIdx = nRecNo & CHUNK_MASK;
		memcpy(pOut, m_chunks[cIdx].get() + rIdx * m_nRecLen + nFieldPos, nFieldLen);
		return true;
	}

	inline bool WriteRow(size_t nRecNo, const char* pData)
	{
		if (nRecNo >= m_nRecNum || pData == NULL) return false;
		const size_t cIdx = nRecNo >> CHUNK_BITS;
		const size_t rIdx = nRecNo & CHUNK_MASK;
		memcpy(m_chunks[cIdx].get() + rIdx * m_nRecLen, pData, m_nRecLen);
		return true;
	}

	inline bool WriteField(size_t nRecNo, size_t nFieldPos, const char* pData, size_t nFieldLen)
	{
		if (nRecNo >= m_nRecNum || pData == NULL) return false;
		const size_t cIdx = nRecNo >> CHUNK_BITS;
		const size_t rIdx = nRecNo & CHUNK_MASK;
		memcpy(m_chunks[cIdx].get() + rIdx * m_nRecLen + nFieldPos, pData, nFieldLen);
		return true;
	}

private:
	size_t                               m_nRecLen;
	size_t                               m_nRecNum;
	std::vector<std::unique_ptr<char[]>> m_chunks;
};

// ---------------------------------------------------------------------------
// 刷盘策略、缓存模式与统计结构
// ---------------------------------------------------------------------------
enum EDbfFlushMode
{
	FLUSH_GROUP_COMMIT = 0, // 默认：组提交到 OS 页缓存（跨进程立即可见、线程安全）
	FLUSH_GROUP_FSYNC  = 1, // 组提交 + 强持久化 fsync / FlushFileBuffers
	FLUSH_BUFFERED     = 2  // 异步/阈值批量刷盘（最高吞吐，显式 Flush/Sync/Close 落盘）
};

enum EDbfCacheMode
{
	CACHE_FULL   = 0, // 全量分块内存缓存（若超出 nMaxCacheBytes 自动降级 CACHE_DIRECT）
	CACHE_DIRECT = 1  // 直读磁盘（无锁并发 PRead）
};

struct SDbfOptions
{
	bool          bReadOnly;
	EDbfFlushMode eFlushMode;
	EDbfCacheMode eCacheMode;
	size_t        nMaxCacheBytes;
	size_t        nFlushThresholdBytes;
	size_t        nFlushThresholdOps;
	int           nFlushIntervalMs;
	bool          bAutoCharset;
	bool          bAutoDate;

	SDbfOptions()
		: bReadOnly(false)
		, eFlushMode(FLUSH_GROUP_COMMIT)
		, eCacheMode(CACHE_FULL)
		, nMaxCacheBytes((size_t)512 * 1024 * 1024)
		, nFlushThresholdBytes(256 * 1024)
		, nFlushThresholdOps(4096)
		, nFlushIntervalMs(0)
		, bAutoCharset(true)
		, bAutoDate(true)
	{
	}
};

struct SDbfStats
{
	uint64_t readOps;
	uint64_t readRows;
	uint64_t cacheHits;
	uint64_t diskReads;
	uint64_t appendOps;
	uint64_t appendRows;
	uint64_t updateOps;
	uint64_t flushCount;
	uint64_t groupCommitBatches;
	uint64_t flushedBytes;
	uint64_t fsyncCount;

	SDbfStats()
		: readOps(0)
		, readRows(0)
		, cacheHits(0)
		, diskReads(0)
		, appendOps(0)
		, appendRows(0)
		, updateOps(0)
		, flushCount(0)
		, groupCommitBatches(0)
		, flushedBytes(0)
		, fsyncCount(0)
	{
	}
};

// ---------------------------------------------------------------------------
// 共享文件引擎（单文件对应一个实例，支持多线程高并发读写 + Group Commit）
// ---------------------------------------------------------------------------
class CDbfSharedFile
{
public:
	CDbfSharedFile()
		: m_bOpen(false)
		, m_bUseCache(true)
		, m_bAutoCharset(true)
		, m_cYear(0)
		, m_cMonth(0)
		, m_cDay(0)
		, m_tLastDateSec((time_t)-1)
		, m_cCachedYear(0)
		, m_cCachedMonth(0)
		, m_cCachedDay(0)
		, m_pendingAppendBaseRec(0)
		, m_pendingOps(0)
		, m_bHeaderDirty(false)
		, m_enqueuedSeq(0)
		, m_enqueuedSeqAtomic(0)
		, m_bFlushing(false)
		, m_flushedSeq(0)
		, m_flushedSeqAtomic(0)
		, m_fsyncedSeq(0)
		, m_failedSeq(0)
		, m_lastFlushErr(CIDbf::DBF_SUCC)
		, m_bgStop(false)
		, m_statReadOps(0)
		, m_statReadRows(0)
		, m_statCacheHits(0)
		, m_statDiskReads(0)
		, m_statAppendOps(0)
		, m_statAppendRows(0)
		, m_statUpdateOps(0)
		, m_statFlushCount(0)
		, m_statGroupCommitBatches(0)
		, m_statFlushedBytes(0)
		, m_statFsyncCount(0)
	{
		RefreshCachedDate();
		m_cYear = m_cCachedYear;
		m_cMonth = m_cCachedMonth;
		m_cDay = m_cCachedDay;
	}

	~CDbfSharedFile()
	{
		Close();
	}

	inline bool IsOpen() const { return m_bOpen.load(std::memory_order_acquire); }
	inline bool IsReadOnly() const
	{
		CDbfReadGuard g(m_dataLock);
		return m_opts.bReadOnly;
	}
	inline const std::string& Path() const { return m_strFilePath; }
	inline std::string LastError() const
	{
		std::lock_guard<std::mutex> lk(m_errMutex);
		return m_strLastError;
	}

	inline std::shared_ptr<const CDbfSchema> Schema() const
	{
		CDbfReadGuard g(m_dataLock);
		return m_schema;
	}

	inline size_t GetRecNum() const
	{
		CDbfReadGuard g(m_dataLock);
		return (size_t)m_oHeader.nRecNum;
	}

	inline size_t GetFieldNum() const
	{
		CDbfReadGuard g(m_dataLock);
		return m_schema ? m_schema->FieldCount() : 0;
	}

	inline void SetAutoCharset(bool bEnable)
	{
		CDbfWriteGuard g(m_dataLock);
		m_opts.bAutoCharset = bEnable;
		m_bAutoCharset.store(bEnable, std::memory_order_release);
	}

	inline void SetAutoDate(bool bEnable)
	{
		CDbfWriteGuard g(m_dataLock);
		m_opts.bAutoDate = bEnable;
		if (bEnable)
		{
			RefreshCachedDate();
			m_cYear = m_cCachedYear;
			m_cMonth = m_cCachedMonth;
			m_cDay = m_cCachedDay;
		}
	}

	inline void SetLastUpdate(int nYear2, int nMonth, int nDay)
	{
		CDbfWriteGuard g(m_dataLock);
		m_opts.bAutoDate = false;
		m_cYear = (unsigned char)nYear2;
		m_cMonth = (unsigned char)nMonth;
		m_cDay = (unsigned char)nDay;
	}

	int Open(const std::string& strFile, const SDbfOptions& opts = SDbfOptions())
	{
		Close();

		std::string strRealFile = PDBF_ResolveCase(strFile);
		int nErr = 0;
		if (!m_osFile.Open(strRealFile, opts.bReadOnly, false, nErr))
		{
			SetLastError("Open failed, errno=" + std::to_string(nErr) + ", path=" + strRealFile);
			return CIDbf::DBF_FILE_ERROR;
		}

		TDbfHeader hdr;
		std::vector<TDbfField> vecFields;
		size_t nRemarkLen = 0;
		if (!ReadMetadataFromFile(m_osFile, hdr, vecFields, nRemarkLen))
		{
			m_osFile.Close();
			SetLastError("Read metadata failed, path=" + strRealFile);
			return CIDbf::DBF_FILE_ERROR;
		}

		std::shared_ptr<CDbfSchema> schema = std::make_shared<CDbfSchema>(hdr, nRemarkLen, vecFields);
		bool bUseCache = (opts.eCacheMode == CACHE_FULL);
		const size_t nDataBytes = (size_t)hdr.nRecNum * (size_t)hdr.nRecLen;
		if (bUseCache && opts.nMaxCacheBytes > 0 && nDataBytes > opts.nMaxCacheBytes)
		{
			bUseCache = false;
		}

		m_chunkStore.Init(schema->RecLen());
		if (bUseCache && hdr.nRecNum > 0)
		{
			if (!m_chunkStore.LoadFromOsFile(m_osFile, schema->RecordOffset(), hdr.nRecNum))
			{
				m_osFile.Close();
				m_chunkStore.Clear();
				SetLastError("LoadFromOsFile failed, path=" + strRealFile);
				return CIDbf::DBF_FILE_ERROR;
			}
		}

		{
			CDbfWriteGuard g(m_dataLock);
			m_opts = opts;
			m_bUseCache.store(bUseCache, std::memory_order_release);
			m_bAutoCharset.store(opts.bAutoCharset, std::memory_order_release);
			m_strFilePath = strRealFile;
			m_oHeader = hdr;
			m_schema = schema;
			m_pendingAppendBuf.clear();
			m_pendingAppendBaseRec = hdr.nRecNum;
			m_pendingPatches.clear();
			m_pendingOps = 0;
			m_bHeaderDirty = false;
			m_enqueuedSeq = 0;
			m_enqueuedSeqAtomic.store(0, std::memory_order_release);
		}
		{
			std::lock_guard<std::mutex> flk(m_flushMutex);
			m_bFlushing = false;
			m_flushedSeq = 0;
			m_flushedSeqAtomic.store(0, std::memory_order_release);
			m_fsyncedSeq = 0;
			m_failedSeq = 0;
			m_lastFlushErr = CIDbf::DBF_SUCC;
		}

		m_bOpen.store(true, std::memory_order_release);
		MaybeStartBgThread();
		return CIDbf::DBF_SUCC;
	}

	int Create(
		const std::string& strFile,
		const std::vector<TDbfField>& vecField,
		unsigned char nVersion = FV_FB3,
		const SDbfOptions& opts = SDbfOptions())
	{
		Close();

		if (vecField.empty())
		{
			SetLastError("Create failed: empty field list");
			return CIDbf::DBF_PARA_ERROR;
		}

		SDbfOptions effectiveOpts = opts;
		effectiveOpts.bReadOnly = false;

		TDbfHeader oHeader;
		oHeader.cVer = (char)nVersion;
		if (effectiveOpts.bAutoDate)
		{
			RefreshCachedDate();
			m_cYear = m_cCachedYear;
			m_cMonth = m_cCachedMonth;
			m_cDay = m_cCachedDay;
		}
		oHeader.cYy = m_cYear;
		oHeader.cMm = m_cMonth;
		oHeader.cDd = m_cDay;
		oHeader.nRecNum = 0;
		oHeader.nHeaderLen = (unsigned short)(sizeof(TDbfHeader) + 32 * vecField.size() + 1
			+ PDBF_HeaderPad((char)nVersion));
		oHeader.nRecLen = 1;

		std::vector<TDbfField> vecNewField = vecField;
		for (size_t i = 0; i < vecNewField.size(); ++i)
		{
			for (size_t k = 0; k < sizeof(vecNewField[i].szName); ++k)
			{
				if (vecNewField[i].szName[k] == '\0') break;
				vecNewField[i].szName[k] = (char)toupper((unsigned char)vecNewField[i].szName[k]);
			}
			vecNewField[i].nPosition = oHeader.nRecLen;
			oHeader.nRecLen = (unsigned short)(oHeader.nRecLen + vecNewField[i].cLength);
		}

		std::string strRealFile = PDBF_ResolveCase(strFile);
		int nErr = 0;
		if (!m_osFile.Open(strRealFile, false, true, nErr))
		{
			SetLastError("Create open failed, errno=" + std::to_string(nErr) + ", path=" + strRealFile);
			return CIDbf::DBF_FILE_ERROR;
		}

		if (!WriteEmptyHeaderAndEof(m_osFile, oHeader, vecNewField))
		{
			m_osFile.Close();
			SetLastError("Create write header failed, path=" + strRealFile);
			return CIDbf::DBF_FILE_ERROR;
		}

		const size_t nRemarkLen = PDBF_RemarkSkip((char)nVersion);
		std::shared_ptr<CDbfSchema> schema = std::make_shared<CDbfSchema>(oHeader, nRemarkLen, vecNewField);
		m_chunkStore.Init(schema->RecLen());

		{
			CDbfWriteGuard g(m_dataLock);
			m_opts = effectiveOpts;
			m_bUseCache.store(effectiveOpts.eCacheMode == CACHE_FULL, std::memory_order_release);
			m_bAutoCharset.store(effectiveOpts.bAutoCharset, std::memory_order_release);
			m_strFilePath = strRealFile;
			m_oHeader = oHeader;
			m_schema = schema;
			m_pendingAppendBuf.clear();
			m_pendingAppendBaseRec = 0;
			m_pendingPatches.clear();
			m_pendingOps = 0;
			m_bHeaderDirty = false;
			m_enqueuedSeq = 0;
			m_enqueuedSeqAtomic.store(0, std::memory_order_release);
		}
		{
			std::lock_guard<std::mutex> flk(m_flushMutex);
			m_bFlushing = false;
			m_flushedSeq = 0;
			m_flushedSeqAtomic.store(0, std::memory_order_release);
			m_fsyncedSeq = 0;
			m_failedSeq = 0;
			m_lastFlushErr = CIDbf::DBF_SUCC;
		}

		m_bOpen.store(true, std::memory_order_release);
		MaybeStartBgThread();
		return CIDbf::DBF_SUCC;
	}

	int UpgradeToReadWrite(const SDbfOptions& newOpts)
	{
		if (!IsOpen())
		{
			return CIDbf::DBF_FILE_ERROR;
		}
		if (newOpts.bReadOnly)
		{
			return CIDbf::DBF_SUCC;
		}
		bool bNeedStartBg = false;
		{
			CDbfWriteGuard g(m_dataLock);
			if (m_opts.bReadOnly)
			{
				CDbfOsFile rwFile;
				int nErr = 0;
				if (!rwFile.Open(m_strFilePath, false, false, nErr))
				{
					SetLastError("UpgradeToReadWrite failed, errno=" + std::to_string(nErr) +
						", path=" + m_strFilePath);
					return CIDbf::DBF_FILE_ERROR;
				}
				m_osFile.Swap(rwFile);
				m_opts.bReadOnly = false;
			}
			m_opts.eFlushMode = newOpts.eFlushMode;
			m_opts.nFlushThresholdBytes = newOpts.nFlushThresholdBytes;
			m_opts.nFlushThresholdOps = newOpts.nFlushThresholdOps;
			m_opts.nFlushIntervalMs = newOpts.nFlushIntervalMs;
			bNeedStartBg = (m_opts.eFlushMode == FLUSH_BUFFERED && m_opts.nFlushIntervalMs > 0);
		}
		if (bNeedStartBg)
		{
			MaybeStartBgThread();
		}
		return CIDbf::DBF_SUCC;
	}

	void Close()
	{
		StopBgThread();
		if (m_bOpen.load(std::memory_order_acquire))
		{
			if (!IsReadOnly())
			{
				Flush();
			}
			m_bOpen.store(false, std::memory_order_release);
		}
		{
			CDbfWriteGuard g(m_dataLock);
			m_osFile.Close();
			m_chunkStore.Clear();
			m_pendingAppendBuf.clear();
			m_pendingPatches.clear();
			m_pendingOps = 0;
			m_bHeaderDirty = false;
			m_schema.reset();
		}
	}

	// -----------------------------------------------------------------------
	// 高并发读接口（共享读锁并发 / CACHE_FULL 内存命中 / CACHE_DIRECT 无锁 PRead）
	// -----------------------------------------------------------------------
	int ReadRow(size_t nRecNo, CDbfRowReader& outReader)
	{
		if (!IsOpen()) return CIDbf::DBF_FILE_ERROR;

		if (!m_bUseCache.load(std::memory_order_acquire))
		{
			if (m_enqueuedSeqAtomic.load(std::memory_order_acquire) >
				m_flushedSeqAtomic.load(std::memory_order_acquire))
			{
				Flush();
			}
		}

		CDbfReadGuard g(m_dataLock);
		if (!m_schema || nRecNo >= m_oHeader.nRecNum)
		{
			return CIDbf::DBF_PARA_ERROR;
		}
		char* pDst = outReader.PrepareBuffer(m_schema, nRecNo);
		if (pDst == NULL)
		{
			return CIDbf::DBF_ERROR;
		}
		if (m_bUseCache.load(std::memory_order_acquire))
		{
			if (!m_chunkStore.ReadRow(nRecNo, pDst))
			{
				return CIDbf::DBF_ERROR;
			}
			m_statCacheHits.fetch_add(1, std::memory_order_relaxed);
		}
		else
		{
			const uint64_t off = (uint64_t)m_schema->RecordOffset() +
				(uint64_t)nRecNo * (uint64_t)m_schema->RecLen();
			if (!m_osFile.PRead(pDst, m_schema->RecLen(), off))
			{
				return CIDbf::DBF_ERROR;
			}
			m_statDiskReads.fetch_add(1, std::memory_order_relaxed);
		}
		m_statReadOps.fetch_add(1, std::memory_order_relaxed);
		m_statReadRows.fetch_add(1, std::memory_order_relaxed);
		return CIDbf::DBF_SUCC;
	}

	int ReadBatch(size_t nStartRec, size_t nCount, CDbfBatchReader& outBatch)
	{
		if (!IsOpen()) return CIDbf::DBF_FILE_ERROR;
		if (nCount == 0)
		{
			outBatch.ResetCount(0);
			return CIDbf::DBF_SUCC;
		}

		if (!m_bUseCache.load(std::memory_order_acquire))
		{
			if (m_enqueuedSeqAtomic.load(std::memory_order_acquire) >
				m_flushedSeqAtomic.load(std::memory_order_acquire))
			{
				Flush();
			}
		}

		CDbfReadGuard g(m_dataLock);
		if (!m_schema || nStartRec >= m_oHeader.nRecNum)
		{
			return CIDbf::DBF_PARA_ERROR;
		}
		const size_t nAvail = (size_t)m_oHeader.nRecNum - nStartRec;
		const size_t nActual = nCount < nAvail ? nCount : nAvail;
		char* pDst = outBatch.Prepare(m_schema, nStartRec, nActual);
		if (pDst == NULL)
		{
			return CIDbf::DBF_ERROR;
		}
		if (m_bUseCache.load(std::memory_order_acquire))
		{
			if (!m_chunkStore.ReadBatch(nStartRec, nActual, pDst))
			{
				return CIDbf::DBF_ERROR;
			}
			m_statCacheHits.fetch_add(1, std::memory_order_relaxed);
		}
		else
		{
			const uint64_t off = (uint64_t)m_schema->RecordOffset() +
				(uint64_t)nStartRec * (uint64_t)m_schema->RecLen();
			if (!m_osFile.PRead(pDst, nActual * m_schema->RecLen(), off))
			{
				return CIDbf::DBF_ERROR;
			}
			m_statDiskReads.fetch_add(1, std::memory_order_relaxed);
		}
		m_statReadOps.fetch_add(1, std::memory_order_relaxed);
		m_statReadRows.fetch_add(nActual, std::memory_order_relaxed);
		return CIDbf::DBF_SUCC;
	}

	int ReadField(size_t nRecNo, size_t nCol, std::string& strOut)
	{
		if (!IsOpen()) return CIDbf::DBF_FILE_ERROR;
		if (!m_bUseCache.load(std::memory_order_acquire))
		{
			if (m_enqueuedSeqAtomic.load(std::memory_order_acquire) >
				m_flushedSeqAtomic.load(std::memory_order_acquire))
			{
				Flush();
			}
		}

		CDbfReadGuard g(m_dataLock);
		if (!m_schema || nRecNo >= m_oHeader.nRecNum || nCol >= m_schema->FieldCount())
		{
			return CIDbf::DBF_PARA_ERROR;
		}
		const TDbfField& f = m_schema->Field(nCol);
		char szField[256];
		if (m_bUseCache.load(std::memory_order_acquire))
		{
			if (!m_chunkStore.ReadField(nRecNo, f.nPosition, f.cLength, szField))
			{
				return CIDbf::DBF_ERROR;
			}
			m_statCacheHits.fetch_add(1, std::memory_order_relaxed);
		}
		else
		{
			const uint64_t off = (uint64_t)m_schema->RecordOffset() +
				(uint64_t)nRecNo * (uint64_t)m_schema->RecLen() + (uint64_t)f.nPosition;
			if (!m_osFile.PRead(szField, f.cLength, off))
			{
				return CIDbf::DBF_ERROR;
			}
			m_statDiskReads.fetch_add(1, std::memory_order_relaxed);
		}
		strOut.assign(szField, f.cLength);
		m_statReadOps.fetch_add(1, std::memory_order_relaxed);
		m_statReadRows.fetch_add(1, std::memory_order_relaxed);
		return CIDbf::DBF_SUCC;
	}

	int ReadField(size_t nRecNo, const std::string& strName, std::string& strOut)
	{
		std::shared_ptr<const CDbfSchema> schema = Schema();
		if (!schema) return CIDbf::DBF_FILE_ERROR;
		return ReadField(nRecNo, schema->GetFieldIndex(strName), strOut);
	}

	// -----------------------------------------------------------------------
	// 高并发写接口（锁外格式化 + 极短排他入队 + Leader-Follower 组提交）
	// -----------------------------------------------------------------------
	int AppendRow(const CDbfRowBuilder& row, size_t* pOutRecNo = NULL)
	{
		if (!IsOpen()) return CIDbf::DBF_FILE_ERROR;
		if (row.Data() == NULL || !row.Schema()) return CIDbf::DBF_PARA_ERROR;
		return AppendRaw(row.Data(), 1, row.Schema().get(), pOutRecNo);
	}

	int AppendBatch(const CDbfBatchBuilder& batch, size_t* pOutStartRecNo = NULL)
	{
		if (!IsOpen()) return CIDbf::DBF_FILE_ERROR;
		if (!batch.Schema()) return CIDbf::DBF_PARA_ERROR;
		if (batch.Count() == 0)
		{
			if (pOutStartRecNo) *pOutStartRecNo = GetRecNum();
			return CIDbf::DBF_SUCC;
		}
		return AppendRaw(batch.Data(), batch.Count(), batch.Schema().get(), pOutStartRecNo);
	}

	int UpdateField(size_t nRecNo, size_t nCol, const std::string& strVal)
	{
		std::shared_ptr<const CDbfSchema> schema = Schema();
		if (!schema) return CIDbf::DBF_FILE_ERROR;
		if (nCol >= schema->FieldCount()) return CIDbf::DBF_PARA_ERROR;
		const TDbfField& f = schema->Field(nCol);
		char szField[256];
		PDBF_FillFieldRaw(szField, f.cLength, strVal.data(), strVal.size(), ' ',
			m_bAutoCharset.load(std::memory_order_acquire));
		return ApplyFieldPatch(nRecNo, f.nPosition, szField, f.cLength);
	}

	int UpdateField(size_t nRecNo, const std::string& strName, const std::string& strVal)
	{
		std::shared_ptr<const CDbfSchema> schema = Schema();
		if (!schema) return CIDbf::DBF_FILE_ERROR;
		return UpdateField(nRecNo, schema->GetFieldIndex(strName), strVal);
	}

	int UpdateInt(size_t nRecNo, size_t nCol, int nVal)
	{
		std::shared_ptr<const CDbfSchema> schema = Schema();
		if (!schema) return CIDbf::DBF_FILE_ERROR;
		if (nCol >= schema->FieldCount()) return CIDbf::DBF_PARA_ERROR;
		const TDbfField& f = schema->Field(nCol);
		char szField[256];
		PDBF_FastIntToField(szField, f.cLength, (long long)nVal, ' ');
		return ApplyFieldPatch(nRecNo, f.nPosition, szField, f.cLength);
	}

	int UpdateLong(size_t nRecNo, size_t nCol, long long nVal)
	{
		std::shared_ptr<const CDbfSchema> schema = Schema();
		if (!schema) return CIDbf::DBF_FILE_ERROR;
		if (nCol >= schema->FieldCount()) return CIDbf::DBF_PARA_ERROR;
		const TDbfField& f = schema->Field(nCol);
		char szField[256];
		PDBF_FastIntToField(szField, f.cLength, nVal, ' ');
		return ApplyFieldPatch(nRecNo, f.nPosition, szField, f.cLength);
	}

	int UpdateDouble(size_t nRecNo, size_t nCol, double fVal)
	{
		std::shared_ptr<const CDbfSchema> schema = Schema();
		if (!schema) return CIDbf::DBF_FILE_ERROR;
		if (nCol >= schema->FieldCount()) return CIDbf::DBF_PARA_ERROR;
		const TDbfField& f = schema->Field(nCol);
		char szField[256];
		PDBF_FastDoubleToField(szField, f.cLength, (int)f.cPrecisionLength, fVal, ' ');
		return ApplyFieldPatch(nRecNo, f.nPosition, szField, f.cLength);
	}

	int UpdateRow(size_t nRecNo, const CDbfRowBuilder& row)
	{
		if (!IsOpen()) return CIDbf::DBF_FILE_ERROR;
		if (row.Data() == NULL || !row.Schema()) return CIDbf::DBF_PARA_ERROR;

		uint64_t targetSeq = 0;
		EDbfFlushMode mode = FLUSH_GROUP_COMMIT;
		bool bTriggerBufferedFlush = false;
		{
			CDbfWriteGuard g(m_dataLock);
			if (m_opts.bReadOnly) return CIDbf::DBF_PARA_ERROR;
			if (!m_schema || m_schema->RecLen() != row.Schema()->RecLen() || nRecNo >= m_oHeader.nRecNum)
			{
				return CIDbf::DBF_PARA_ERROR;
			}
			const size_t recLen = m_schema->RecLen();
			if (m_bUseCache)
			{
				m_chunkStore.WriteRow(nRecNo, row.Data());
			}
			if (nRecNo >= m_pendingAppendBaseRec)
			{
				const size_t bufIdx = nRecNo - m_pendingAppendBaseRec;
				memcpy(&m_pendingAppendBuf[bufIdx * recLen], row.Data(), recLen);
			}
			else
			{
				PendingPatch patch;
				patch.fileOffset = (uint64_t)m_schema->RecordOffset() + (uint64_t)nRecNo * (uint64_t)recLen;
				patch.len = recLen;
				if (recLen <= sizeof(patch.inlineData))
				{
					memcpy(patch.inlineData, row.Data(), recLen);
				}
				else
				{
					patch.heapData.assign(row.Data(), row.Data() + recLen);
				}
				m_pendingPatches.push_back(std::move(patch));
			}
			targetSeq = ++m_enqueuedSeq;
			m_enqueuedSeqAtomic.store(targetSeq, std::memory_order_release);
			++m_pendingOps;
			mode = m_opts.eFlushMode;
			bTriggerBufferedFlush = ShouldTriggerBufferedFlushLocked();
		}
		m_statUpdateOps.fetch_add(1, std::memory_order_relaxed);
		return FinishWriteOp(targetSeq, mode, bTriggerBufferedFlush);
	}

	// -----------------------------------------------------------------------
	// 刷盘、强持久化、清空与重载
	// -----------------------------------------------------------------------
	int Flush()
	{
		if (!IsOpen()) return CIDbf::DBF_FILE_ERROR;
		if (IsReadOnly()) return CIDbf::DBF_SUCC;
		const uint64_t targetSeq = m_enqueuedSeqAtomic.load(std::memory_order_acquire);
		return WaitForFlush(targetSeq, false);
	}

	int Sync()
	{
		if (!IsOpen()) return CIDbf::DBF_FILE_ERROR;
		if (IsReadOnly()) return CIDbf::DBF_SUCC;
		const uint64_t targetSeq = m_enqueuedSeqAtomic.load(std::memory_order_acquire);
		return WaitForFlush(targetSeq, true);
	}

	int Zap()
	{
		if (!IsOpen()) return CIDbf::DBF_FILE_ERROR;
		if (IsReadOnly()) return CIDbf::DBF_PARA_ERROR;

		// 使用 m_bFlushing 作为 I/O 串行闸门（绝不在持 m_flushMutex 时拿 m_dataLock）
		{
			std::unique_lock<std::mutex> flk(m_flushMutex);
			while (m_bFlushing)
			{
				m_flushCv.wait(flk);
			}
			m_bFlushing = true;
		}

		int ret = CIDbf::DBF_SUCC;
		uint64_t curSeq = 0;
		{
			CDbfWriteGuard g(m_dataLock);
			if (m_opts.bAutoDate)
			{
				RefreshCachedDate();
				m_cYear = m_cCachedYear;
				m_cMonth = m_cCachedMonth;
				m_cDay = m_cCachedDay;
			}
			m_oHeader.cYy = m_cYear;
			m_oHeader.cMm = m_cMonth;
			m_oHeader.cDd = m_cDay;
			m_oHeader.nRecNum = 0;

			m_pendingAppendBuf.clear();
			m_pendingAppendBaseRec = 0;
			m_pendingPatches.clear();
			m_pendingOps = 0;
			m_bHeaderDirty = false;
			m_chunkStore.Clear();

			const char cEof = 0x1A;
			const uint64_t recOff = (uint64_t)m_schema->RecordOffset();
			if (!m_osFile.PWrite(&m_oHeader, sizeof(TDbfHeader), 0) ||
				!m_osFile.PWrite(&cEof, 1, recOff) ||
				!m_osFile.Truncate(recOff + 1))
			{
				ret = CIDbf::DBF_ERROR;
			}
			curSeq = ++m_enqueuedSeq;
			m_enqueuedSeqAtomic.store(curSeq, std::memory_order_release);
		}

		{
			std::lock_guard<std::mutex> flk(m_flushMutex);
			if (ret == CIDbf::DBF_SUCC)
			{
				m_flushedSeq = curSeq;
				m_flushedSeqAtomic.store(curSeq, std::memory_order_release);
				m_lastFlushErr = CIDbf::DBF_SUCC;
			}
			else
			{
				m_lastFlushErr = ret;
				m_failedSeq = curSeq;
			}
			m_bFlushing = false;
		}
		m_flushCv.notify_all();
		return ret;
	}

	// 从磁盘重新加载（用于接收外部进程写入的最新数据）
	int Reload()
	{
		if (!IsOpen()) return CIDbf::DBF_FILE_ERROR;
		if (!IsReadOnly())
		{
			int rc = Flush();
			if (rc != CIDbf::DBF_SUCC) return rc;
		}

		{
			std::unique_lock<std::mutex> flk(m_flushMutex);
			while (m_bFlushing)
			{
				m_flushCv.wait(flk);
			}
			m_bFlushing = true;
		}

		int ret = CIDbf::DBF_SUCC;
		{
			CDbfWriteGuard g(m_dataLock);
			TDbfHeader hdr;
			std::vector<TDbfField> vecFields;
			size_t nRemarkLen = 0;
			if (!ReadMetadataFromFile(m_osFile, hdr, vecFields, nRemarkLen))
			{
				ret = CIDbf::DBF_FILE_ERROR;
			}
			else
			{
				std::shared_ptr<CDbfSchema> schema = std::make_shared<CDbfSchema>(hdr, nRemarkLen, vecFields);
				bool bUseCache = (m_opts.eCacheMode == CACHE_FULL);
				const size_t nDataBytes = (size_t)hdr.nRecNum * (size_t)hdr.nRecLen;
				if (bUseCache && m_opts.nMaxCacheBytes > 0 && nDataBytes > m_opts.nMaxCacheBytes)
				{
					bUseCache = false;
				}
				m_chunkStore.Init(schema->RecLen());
				if (bUseCache && hdr.nRecNum > 0)
				{
					if (!m_chunkStore.LoadFromOsFile(m_osFile, schema->RecordOffset(), hdr.nRecNum))
					{
						m_chunkStore.Clear();
						ret = CIDbf::DBF_FILE_ERROR;
					}
				}
				if (ret == CIDbf::DBF_SUCC)
				{
					m_bUseCache.store(bUseCache, std::memory_order_release);
					m_oHeader = hdr;
					m_schema = schema;
					m_pendingAppendBuf.clear();
					m_pendingAppendBaseRec = hdr.nRecNum;
					m_pendingPatches.clear();
					m_pendingOps = 0;
					m_bHeaderDirty = false;
				}
			}
		}

		{
			std::lock_guard<std::mutex> flk(m_flushMutex);
			m_bFlushing = false;
		}
		m_flushCv.notify_all();
		return ret;
	}

	SDbfStats GetStats() const
	{
		SDbfStats s;
		s.readOps = m_statReadOps.load(std::memory_order_relaxed);
		s.readRows = m_statReadRows.load(std::memory_order_relaxed);
		s.cacheHits = m_statCacheHits.load(std::memory_order_relaxed);
		s.diskReads = m_statDiskReads.load(std::memory_order_relaxed);
		s.appendOps = m_statAppendOps.load(std::memory_order_relaxed);
		s.appendRows = m_statAppendRows.load(std::memory_order_relaxed);
		s.updateOps = m_statUpdateOps.load(std::memory_order_relaxed);
		s.flushCount = m_statFlushCount.load(std::memory_order_relaxed);
		s.groupCommitBatches = m_statGroupCommitBatches.load(std::memory_order_relaxed);
		s.flushedBytes = m_statFlushedBytes.load(std::memory_order_relaxed);
		s.fsyncCount = m_statFsyncCount.load(std::memory_order_relaxed);
		return s;
	}

	void ResetStats()
	{
		m_statReadOps.store(0, std::memory_order_relaxed);
		m_statReadRows.store(0, std::memory_order_relaxed);
		m_statCacheHits.store(0, std::memory_order_relaxed);
		m_statDiskReads.store(0, std::memory_order_relaxed);
		m_statAppendOps.store(0, std::memory_order_relaxed);
		m_statAppendRows.store(0, std::memory_order_relaxed);
		m_statUpdateOps.store(0, std::memory_order_relaxed);
		m_statFlushCount.store(0, std::memory_order_relaxed);
		m_statGroupCommitBatches.store(0, std::memory_order_relaxed);
		m_statFlushedBytes.store(0, std::memory_order_relaxed);
		m_statFsyncCount.store(0, std::memory_order_relaxed);
	}

private:
	struct PendingPatch
	{
		uint64_t          fileOffset;
		size_t            len;
		char              inlineData[256];
		std::vector<char> heapData;

		inline const char* Ptr() const
		{
			return heapData.empty() ? inlineData : &heapData[0];
		}
	};

	CDbfSharedFile(const CDbfSharedFile&) = delete;
	CDbfSharedFile& operator=(const CDbfSharedFile&) = delete;

	void SetLastError(const std::string& strErr)
	{
		std::lock_guard<std::mutex> lk(m_errMutex);
		m_strLastError = strErr;
	}

	void RefreshCachedDate()
	{
		time_t t = time(NULL);
		if (t == m_tLastDateSec)
		{
			return;
		}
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

	static bool ReadMetadataFromFile(
		CDbfOsFile& file,
		TDbfHeader& outHdr,
		std::vector<TDbfField>& outFields,
		size_t& outRemarkLen)
	{
		char szHeader[sizeof(TDbfHeader)];
		if (!file.PRead(szHeader, sizeof(szHeader), 0))
		{
			return false;
		}
		memcpy(&outHdr, szHeader, sizeof(TDbfHeader));
		if (outHdr.nHeaderLen < sizeof(TDbfHeader) + 1 || outHdr.nRecLen == 0)
		{
			return false;
		}
		const int nFieldAreaLen = (int)outHdr.nHeaderLen - (int)sizeof(TDbfHeader);
		if (nFieldAreaLen <= 0)
		{
			return false;
		}
		std::vector<char> vecArea((size_t)nFieldAreaLen + 1, 0);
		if (!file.PRead(&vecArea[0], (size_t)nFieldAreaLen, sizeof(TDbfHeader)))
		{
			return false;
		}

		outFields.clear();
		TDbfField oField;
		const char* pCur = &vecArea[0];
		const char* pEnd = pCur + nFieldAreaLen;
		int nOffset = 1;
		while (pCur + (int)sizeof(TDbfField) <= pEnd)
		{
			if ((unsigned char)*pCur == 0x0D) break;
			if (*pCur == '\0') break;
			memcpy(&oField, pCur, sizeof(oField));
			pCur += sizeof(oField);
			if (oField.szName[0] == '\0') break;
			oField.nPosition = (unsigned int)nOffset;
			nOffset += oField.cLength;
			for (size_t i = 0; i < sizeof(oField.szName); ++i)
			{
				if (oField.szName[i] == '\0') break;
				oField.szName[i] = (char)toupper((unsigned char)oField.szName[i]);
			}
			outFields.push_back(oField);
		}
		if (outFields.empty() || pCur >= pEnd || (unsigned char)*pCur != 0x0D)
		{
			return false;
		}

		uint64_t uFileSize = 0;
		if (!file.Size(uFileSize))
		{
			return false;
		}
		const uint64_t uExpected = (uint64_t)outHdr.nHeaderLen +
			(uint64_t)outHdr.nRecNum * (uint64_t)outHdr.nRecLen + 1ULL;
		outRemarkLen = (uFileSize == uExpected) ? 0 : PDBF_RemarkSkip(outHdr.cVer);
		return true;
	}

	static bool WriteEmptyHeaderAndEof(
		CDbfOsFile& file,
		const TDbfHeader& hdr,
		const std::vector<TDbfField>& vecField)
	{
		const size_t nPad = PDBF_HeaderPad(hdr.cVer) + PDBF_RemarkSkip(hdr.cVer);
		const size_t nTotal = sizeof(TDbfHeader) + vecField.size() * sizeof(TDbfField) + 1 + nPad + 1;
		std::vector<char> buf(nTotal, 0);
		size_t pos = 0;
		memcpy(&buf[pos], &hdr, sizeof(TDbfHeader));
		pos += sizeof(TDbfHeader);
		for (size_t i = 0; i < vecField.size(); ++i)
		{
			TDbfField oDisk = PDBF_MakeDiskField(vecField[i]);
			memcpy(&buf[pos], &oDisk, sizeof(TDbfField));
			pos += sizeof(TDbfField);
		}
		buf[pos++] = 0x0D;
		pos += nPad;
		buf[pos++] = 0x1A;
		return file.PWrite(&buf[0], buf.size(), 0);
	}

	int AppendRaw(const char* pData, size_t nRows, const CDbfSchema* pCallerSchema, size_t* pOutStartRec)
	{
		if (pData == NULL || nRows == 0 || pCallerSchema == NULL)
		{
			return CIDbf::DBF_PARA_ERROR;
		}

		uint64_t targetSeq = 0;
		EDbfFlushMode mode = FLUSH_GROUP_COMMIT;
		bool bTriggerBufferedFlush = false;
		size_t startRec = 0;
		{
			CDbfWriteGuard g(m_dataLock);
			if (m_opts.bReadOnly) return CIDbf::DBF_PARA_ERROR;
			if (!m_schema || m_schema->RecLen() != pCallerSchema->RecLen())
			{
				return CIDbf::DBF_PARA_ERROR;
			}
			const size_t recLen = m_schema->RecLen();
			startRec = (size_t)m_oHeader.nRecNum;
			if (m_bUseCache)
			{
				m_chunkStore.AppendRaw(pData, nRows);
			}
			const size_t oldSz = m_pendingAppendBuf.size();
			m_pendingAppendBuf.resize(oldSz + nRows * recLen);
			memcpy(&m_pendingAppendBuf[oldSz], pData, nRows * recLen);

			m_oHeader.nRecNum += (unsigned int)nRows;
			if (m_opts.bAutoDate)
			{
				RefreshCachedDate();
				m_cYear = m_cCachedYear;
				m_cMonth = m_cCachedMonth;
				m_cDay = m_cCachedDay;
			}
			m_oHeader.cYy = m_cYear;
			m_oHeader.cMm = m_cMonth;
			m_oHeader.cDd = m_cDay;
			m_bHeaderDirty = true;

			targetSeq = ++m_enqueuedSeq;
			m_enqueuedSeqAtomic.store(targetSeq, std::memory_order_release);
			++m_pendingOps;
			mode = m_opts.eFlushMode;
			bTriggerBufferedFlush = ShouldTriggerBufferedFlushLocked();
		}
		if (pOutStartRec) *pOutStartRec = startRec;
		m_statAppendOps.fetch_add(1, std::memory_order_relaxed);
		m_statAppendRows.fetch_add(nRows, std::memory_order_relaxed);
		return FinishWriteOp(targetSeq, mode, bTriggerBufferedFlush);
	}

	int ApplyFieldPatch(size_t nRecNo, size_t nFieldPos, const char* pFieldData, size_t nFieldLen)
	{
		if (!IsOpen()) return CIDbf::DBF_FILE_ERROR;

		uint64_t targetSeq = 0;
		EDbfFlushMode mode = FLUSH_GROUP_COMMIT;
		bool bTriggerBufferedFlush = false;
		{
			CDbfWriteGuard g(m_dataLock);
			if (m_opts.bReadOnly) return CIDbf::DBF_PARA_ERROR;
			if (!m_schema || nRecNo >= m_oHeader.nRecNum)
			{
				return CIDbf::DBF_PARA_ERROR;
			}
			const size_t recLen = m_schema->RecLen();
			if (m_bUseCache)
			{
				m_chunkStore.WriteField(nRecNo, nFieldPos, pFieldData, nFieldLen);
			}
			if (nRecNo >= m_pendingAppendBaseRec)
			{
				const size_t bufIdx = nRecNo - m_pendingAppendBaseRec;
				memcpy(&m_pendingAppendBuf[bufIdx * recLen + nFieldPos], pFieldData, nFieldLen);
			}
			else
			{
				PendingPatch patch;
				patch.fileOffset = (uint64_t)m_schema->RecordOffset() +
					(uint64_t)nRecNo * (uint64_t)recLen + (uint64_t)nFieldPos;
				patch.len = nFieldLen;
				if (nFieldLen <= sizeof(patch.inlineData))
				{
					memcpy(patch.inlineData, pFieldData, nFieldLen);
				}
				else
				{
					patch.heapData.assign(pFieldData, pFieldData + nFieldLen);
				}
				m_pendingPatches.push_back(std::move(patch));
			}
			targetSeq = ++m_enqueuedSeq;
			m_enqueuedSeqAtomic.store(targetSeq, std::memory_order_release);
			++m_pendingOps;
			mode = m_opts.eFlushMode;
			bTriggerBufferedFlush = ShouldTriggerBufferedFlushLocked();
		}
		m_statUpdateOps.fetch_add(1, std::memory_order_relaxed);
		return FinishWriteOp(targetSeq, mode, bTriggerBufferedFlush);
	}

	inline bool ShouldTriggerBufferedFlushLocked() const
	{
		if (m_opts.eFlushMode != FLUSH_BUFFERED)
		{
			return false;
		}
		if (m_opts.nFlushThresholdBytes > 0 && m_pendingAppendBuf.size() >= m_opts.nFlushThresholdBytes)
		{
			return true;
		}
		if (m_opts.nFlushThresholdOps > 0 && m_pendingOps >= m_opts.nFlushThresholdOps)
		{
			return true;
		}
		return false;
	}

	inline int FinishWriteOp(uint64_t targetSeq, EDbfFlushMode mode, bool bTriggerBufferedFlush)
	{
		if (mode == FLUSH_GROUP_COMMIT)
		{
			return WaitForFlush(targetSeq, false);
		}
		if (mode == FLUSH_GROUP_FSYNC)
		{
			return WaitForFlush(targetSeq, true);
		}
		if (bTriggerBufferedFlush)
		{
			return WaitForFlush(targetSeq, false);
		}
		return CIDbf::DBF_SUCC;
	}

	int DrainAndFlushToDisk(bool bFsync, uint64_t& outDrainedSeq)
	{
		std::vector<char> localAppendBuf;
		std::vector<PendingPatch> localPatches;
		size_t localBaseRec = 0;
		TDbfHeader localHeader;
		bool localHeaderDirty = false;
		size_t localRecordOffset = 0;
		size_t localRecLen = 0;
		size_t localOps = 0;

		{
			CDbfWriteGuard g(m_dataLock);
			outDrainedSeq = m_enqueuedSeq;
			if (!m_schema)
			{
				return CIDbf::DBF_FILE_ERROR;
			}
			localAppendBuf.swap(m_pendingAppendBuf);
			localPatches.swap(m_pendingPatches);
			localBaseRec = m_pendingAppendBaseRec;
			m_pendingAppendBaseRec = m_oHeader.nRecNum;
			localHeader = m_oHeader;
			localHeaderDirty = m_bHeaderDirty;
			m_bHeaderDirty = false;
			localOps = m_pendingOps;
			m_pendingOps = 0;
			localRecordOffset = m_schema->RecordOffset();
			localRecLen = m_schema->RecLen();
		}

		uint64_t bytesWritten = 0;
		if (!localAppendBuf.empty())
		{
			// 末尾附带 0x1A 文件结束标志，一次 PWrite 完成数据 + EOF
			localAppendBuf.push_back(0x1A);
			const uint64_t writeOff = (uint64_t)localRecordOffset +
				(uint64_t)localBaseRec * (uint64_t)localRecLen;
			if (!m_osFile.PWrite(&localAppendBuf[0], localAppendBuf.size(), writeOff))
			{
				SetLastError("Flush PWrite append failed, path=" + m_strFilePath);
				return CIDbf::DBF_ERROR;
			}
			bytesWritten += (uint64_t)localAppendBuf.size();
		}

		for (size_t i = 0; i < localPatches.size(); ++i)
		{
			const PendingPatch& p = localPatches[i];
			if (!m_osFile.PWrite(p.Ptr(), p.len, p.fileOffset))
			{
				SetLastError("Flush PWrite patch failed, path=" + m_strFilePath);
				return CIDbf::DBF_ERROR;
			}
			bytesWritten += (uint64_t)p.len;
		}

		if (localHeaderDirty)
		{
			if (!m_osFile.PWrite(&localHeader, sizeof(TDbfHeader), 0))
			{
				SetLastError("Flush PWrite header failed, path=" + m_strFilePath);
				return CIDbf::DBF_ERROR;
			}
			bytesWritten += (uint64_t)sizeof(TDbfHeader);
		}

		if (bFsync)
		{
			if (!m_osFile.Sync())
			{
				SetLastError("Flush Sync failed, path=" + m_strFilePath);
				return CIDbf::DBF_ERROR;
			}
			m_statFsyncCount.fetch_add(1, std::memory_order_relaxed);
		}

		if (bytesWritten > 0 || bFsync)
		{
			m_statFlushCount.fetch_add(1, std::memory_order_relaxed);
			m_statFlushedBytes.fetch_add(bytesWritten, std::memory_order_relaxed);
			if (localOps > 0)
			{
				m_statGroupCommitBatches.fetch_add(1, std::memory_order_relaxed);
			}
		}
		return CIDbf::DBF_SUCC;
	}

	int WaitForFlush(uint64_t targetSeq, bool bFsync)
	{
		std::unique_lock<std::mutex> lk(m_flushMutex);
		for (;;)
		{
			const bool bDone = bFsync ? (m_fsyncedSeq >= targetSeq) : (m_flushedSeq >= targetSeq);
			if (bDone)
			{
				return CIDbf::DBF_SUCC;
			}
			if (!m_bFlushing && m_lastFlushErr != CIDbf::DBF_SUCC && m_failedSeq >= targetSeq)
			{
				return m_lastFlushErr;
			}
			if (!m_bFlushing)
			{
				m_bFlushing = true;
				lk.unlock();

				uint64_t drainedSeq = 0;
				const int err = DrainAndFlushToDisk(bFsync, drainedSeq);

				lk.lock();
				if (err == CIDbf::DBF_SUCC)
				{
					m_lastFlushErr = CIDbf::DBF_SUCC;
					if (drainedSeq > m_flushedSeq)
					{
						m_flushedSeq = drainedSeq;
						m_flushedSeqAtomic.store(m_flushedSeq, std::memory_order_release);
					}
					if (bFsync && m_flushedSeq > m_fsyncedSeq)
					{
						m_fsyncedSeq = m_flushedSeq;
					}
				}
				else
				{
					m_lastFlushErr = err;
					if (drainedSeq > m_failedSeq)
					{
						m_failedSeq = drainedSeq;
					}
				}
				m_bFlushing = false;
				m_flushCv.notify_all();
				if (err != CIDbf::DBF_SUCC)
				{
					return err;
				}
				continue;
			}
			m_flushCv.wait(lk);
		}
	}

	void MaybeStartBgThread()
	{
		if (m_opts.bReadOnly || m_opts.eFlushMode != FLUSH_BUFFERED || m_opts.nFlushIntervalMs <= 0)
		{
			return;
		}
		if (m_bgThread.joinable())
		{
			return;
		}
		{
			std::lock_guard<std::mutex> lk(m_bgMutex);
			m_bgStop = false;
		}
		const int nIntervalMs = m_opts.nFlushIntervalMs;
		m_bgThread = std::thread([this, nIntervalMs]() {
			std::unique_lock<std::mutex> lk(m_bgMutex);
			while (!m_bgStop)
			{
				m_bgCv.wait_for(lk, std::chrono::milliseconds(nIntervalMs));
				if (m_bgStop) break;
				lk.unlock();
				if (m_enqueuedSeqAtomic.load(std::memory_order_acquire) >
					m_flushedSeqAtomic.load(std::memory_order_acquire))
				{
					Flush();
				}
				lk.lock();
			}
		});
	}

	void StopBgThread()
	{
		if (m_bgThread.joinable())
		{
			{
				std::lock_guard<std::mutex> lk(m_bgMutex);
				m_bgStop = true;
			}
			m_bgCv.notify_all();
			m_bgThread.join();
		}
	}

private:
	mutable CDbfRWLock                m_dataLock;
	std::atomic<bool>                 m_bOpen;
	SDbfOptions                       m_opts;
	std::atomic<bool>                 m_bUseCache;
	std::atomic<bool>                 m_bAutoCharset;
	std::string                       m_strFilePath;
	CDbfOsFile                        m_osFile;
	TDbfHeader                        m_oHeader;
	std::shared_ptr<const CDbfSchema> m_schema;
	CDbfChunkStore                    m_chunkStore;

	unsigned char                     m_cYear;
	unsigned char                     m_cMonth;
	unsigned char                     m_cDay;
	time_t                            m_tLastDateSec;
	unsigned char                     m_cCachedYear;
	unsigned char                     m_cCachedMonth;
	unsigned char                     m_cCachedDay;

	// 写缓冲与组提交队列（由 m_dataLock 保护）
	std::vector<char>                 m_pendingAppendBuf;
	size_t                            m_pendingAppendBaseRec;
	std::vector<PendingPatch>         m_pendingPatches;
	size_t                            m_pendingOps;
	bool                              m_bHeaderDirty;
	uint64_t                          m_enqueuedSeq;
	std::atomic<uint64_t>             m_enqueuedSeqAtomic;

	// Leader-Follower 刷盘协调（绝不在持 m_flushMutex 时获取 m_dataLock）
	std::mutex                        m_flushMutex;
	std::condition_variable           m_flushCv;
	bool                              m_bFlushing;
	uint64_t                          m_flushedSeq;
	std::atomic<uint64_t>             m_flushedSeqAtomic;
	uint64_t                          m_fsyncedSeq;
	uint64_t                          m_failedSeq;
	int                               m_lastFlushErr;

	// 可选后台定时刷盘线程
	std::mutex                        m_bgMutex;
	std::condition_variable           m_bgCv;
	bool                              m_bgStop;
	std::thread                       m_bgThread;

	mutable std::mutex                m_errMutex;
	std::string                       m_strLastError;

	// 统计计数器
	std::atomic<uint64_t>             m_statReadOps;
	std::atomic<uint64_t>             m_statReadRows;
	std::atomic<uint64_t>             m_statCacheHits;
	std::atomic<uint64_t>             m_statDiskReads;
	std::atomic<uint64_t>             m_statAppendOps;
	std::atomic<uint64_t>             m_statAppendRows;
	std::atomic<uint64_t>             m_statUpdateOps;
	std::atomic<uint64_t>             m_statFlushCount;
	std::atomic<uint64_t>             m_statGroupCommitBatches;
	std::atomic<uint64_t>             m_statFlushedBytes;
	std::atomic<uint64_t>             m_statFsyncCount;
};

// ---------------------------------------------------------------------------
// 进程级单文件单例注册管理器（同一规范化路径严格对应唯一 CDbfSharedFile 实例）
// ---------------------------------------------------------------------------
class CDbfManager
{
public:
	static CDbfManager& Instance()
	{
		static CDbfManager s_instance;
		return s_instance;
	}

	std::shared_ptr<CDbfSharedFile> Open(
		const std::string& strPath,
		const SDbfOptions& opts = SDbfOptions())
	{
		const std::string strKey = PDBF_CanonicalPath(strPath);
		std::lock_guard<std::mutex> lk(m_registryMutex);

		auto it = m_files.find(strKey);
		if (it != m_files.end())
		{
			std::shared_ptr<CDbfSharedFile> existing = it->second;
			if (existing && existing->IsOpen())
			{
				if (!opts.bReadOnly && existing->IsReadOnly())
				{
					if (existing->UpgradeToReadWrite(opts) != CIDbf::DBF_SUCC)
					{
						m_strLastError = existing->LastError();
						return std::shared_ptr<CDbfSharedFile>();
					}
				}
				return existing;
			}
			m_files.erase(it);
		}

		std::shared_ptr<CDbfSharedFile> file = std::make_shared<CDbfSharedFile>();
		if (file->Open(strPath, opts) != CIDbf::DBF_SUCC)
		{
			m_strLastError = file->LastError();
			return std::shared_ptr<CDbfSharedFile>();
		}
		m_files[strKey] = file;
		return file;
	}

	std::shared_ptr<CDbfSharedFile> Create(
		const std::string& strPath,
		const std::vector<TDbfField>& vecFields,
		unsigned char nVersion = FV_FB3,
		const SDbfOptions& opts = SDbfOptions())
	{
		const std::string strKey = PDBF_CanonicalPath(strPath);
		std::shared_ptr<CDbfSharedFile> oldFile;
		{
			std::lock_guard<std::mutex> lk(m_registryMutex);
			auto it = m_files.find(strKey);
			if (it != m_files.end())
			{
				oldFile = it->second;
				m_files.erase(it);
			}
		}
		if (oldFile)
		{
			oldFile->Close();
			oldFile.reset();
		}

		std::shared_ptr<CDbfSharedFile> file = std::make_shared<CDbfSharedFile>();
		if (file->Create(strPath, vecFields, nVersion, opts) != CIDbf::DBF_SUCC)
		{
			m_strLastError = file->LastError();
			return std::shared_ptr<CDbfSharedFile>();
		}

		std::lock_guard<std::mutex> lk(m_registryMutex);
		m_files[strKey] = file;
		return file;
	}

	std::shared_ptr<CDbfSharedFile> Get(const std::string& strPath)
	{
		const std::string strKey = PDBF_CanonicalPath(strPath);
		std::lock_guard<std::mutex> lk(m_registryMutex);
		auto it = m_files.find(strKey);
		if (it != m_files.end() && it->second && it->second->IsOpen())
		{
			return it->second;
		}
		return std::shared_ptr<CDbfSharedFile>();
	}

	int Flush(const std::string& strPath)
	{
		std::shared_ptr<CDbfSharedFile> f = Get(strPath);
		return f ? f->Flush() : CIDbf::DBF_FILE_ERROR;
	}

	void FlushAll()
	{
		std::vector<std::shared_ptr<CDbfSharedFile> > list = SnapshotHandles();
		for (size_t i = 0; i < list.size(); ++i)
		{
			if (list[i]) list[i]->Flush();
		}
	}

	void SyncAll()
	{
		std::vector<std::shared_ptr<CDbfSharedFile> > list = SnapshotHandles();
		for (size_t i = 0; i < list.size(); ++i)
		{
			if (list[i]) list[i]->Sync();
		}
	}

	void Close(const std::string& strPath)
	{
		const std::string strKey = PDBF_CanonicalPath(strPath);
		std::shared_ptr<CDbfSharedFile> target;
		{
			std::lock_guard<std::mutex> lk(m_registryMutex);
			auto it = m_files.find(strKey);
			if (it != m_files.end())
			{
				target = it->second;
				m_files.erase(it);
			}
		}
		if (target)
		{
			target->Close();
		}
	}

	void CloseAll()
	{
		std::vector<std::shared_ptr<CDbfSharedFile> > list;
		{
			std::lock_guard<std::mutex> lk(m_registryMutex);
			list.reserve(m_files.size());
			for (auto it = m_files.begin(); it != m_files.end(); ++it)
			{
				list.push_back(it->second);
			}
			m_files.clear();
		}
		for (size_t i = 0; i < list.size(); ++i)
		{
			if (list[i]) list[i]->Close();
		}
	}

	size_t OpenCount()
	{
		std::lock_guard<std::mutex> lk(m_registryMutex);
		return m_files.size();
	}

	std::string LastError()
	{
		std::lock_guard<std::mutex> lk(m_registryMutex);
		return m_strLastError;
	}

private:
	CDbfManager() {}
	~CDbfManager() { CloseAll(); }
	CDbfManager(const CDbfManager&) = delete;
	CDbfManager& operator=(const CDbfManager&) = delete;

	std::vector<std::shared_ptr<CDbfSharedFile> > SnapshotHandles()
	{
		std::lock_guard<std::mutex> lk(m_registryMutex);
		std::vector<std::shared_ptr<CDbfSharedFile> > list;
		list.reserve(m_files.size());
		for (auto it = m_files.begin(); it != m_files.end(); ++it)
		{
			list.push_back(it->second);
		}
		return list;
	}

	std::mutex                                                      m_registryMutex;
	std::unordered_map<std::string, std::shared_ptr<CDbfSharedFile> > m_files;
	std::string                                                     m_strLastError;
};

#endif // __F_DBF_CONCURRENT_H__
