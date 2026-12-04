# FastDBF

Windows / Linux 双平台、header-only 的 C++ DBF（dBase / FoxPro）读写库。

- **`FDBF.h`** —— 单线程读写，零第三方依赖
- **`FDBFConcurrent.h`** —— 多线程并发引擎（单例管理 + 读写锁 + 组提交）

两者共享同一套字段编码与格式化逻辑，**生成的 `.dbf` 逐字节相同**。

---

## 目录

- [快速开始](#快速开始)
- [FDBF.h 的核心设计思想](#fdbfh-的核心设计思想)
- [性能](#性能)
- [使用场景](#使用场景)
- [API 速览](#api-速览)
- [跨平台文件一致性](#跨平台文件一致性)
- [并发引擎](#并发引擎)
- [构建与测试](#构建与测试)
- [已知限制与取舍](#已知限制与取舍)

---

## 快速开始

```cpp
#include "FDBF.h"

// 1. 定义字段
std::vector<TDbfField> fields;
TDbfField f;
memset(&f, 0, sizeof(f));
strcpy(f.szName, "CODE");   f.cType = 'C'; f.cLength = 12;       fields.push_back(f);
strcpy(f.szName, "AMOUNT"); f.cType = 'N'; f.cLength = 16; f.cPrecisionLength = 2; fields.push_back(f);

// 2. 建表
CPDbf db;
db.SetLastUpdate(26, 12, 4);              // 固定"最后更新"日期，跨平台可比
db.Create("data.dbf", fields, FV_FB3);   // FV_FB3 = dBASE III，FV_VFP = Visual FoxPro

// 3. 批量写
db.PrepareAppend(1000);                  // 一次分配 1000 行的写缓冲
for (int i = 0; i < 1000; ++i)
{
    db.WriteGo(i);                       // 定位到缓冲内第 i 行
    db.WriteString("CODE",   "A001");
    db.WriteDouble("AMOUNT", 1234.56);
}
db.WriteCommit();                        // 缓冲 → 文件
db.FileCommit();                        // 写文件尾标志 0x1A
db.Close();

// 4. 分块读
CPDbf rd;
rd.Open("data.dbf", true);
rd.Read(0, 1000);                        // 整块读进内存
std::string s;
for (int i = 0; i < 1000; ++i)
{
    rd.ReadGo(i);                        // 切换到缓冲内第 i 行
    rd.ReadString("CODE", s);            // 或 ReadString(0, s) 用列号，更快
}
rd.Close();
```

---

## FDBF.h 的核心设计思想

### 一、一切以「块」为单位，不做逐字段 IO

这是本库与多数 DBF 实现最根本的分歧。

**逐字段 IO 的问题**：一个 18 字段的表，读一行要 18 次 `fseek` + 18 次 `fread`，写一行要 18 次 `fseek` + 18 次 `fwrite`。每行就是 36 次系统调用。10 万行 = 360 万次。

**本库的做法**：把「定位」和「传输」分离。

```
写：PrepareAppend(N)  ──► 在内存里分配 N 行连续缓冲
    WriteGo(i)        ──► 只是改一个下标变量（无 IO）
    WriteString(...)  ──► 只是在缓冲里 memcpy（无 IO）
    WriteCommit()     ──► 整个 N 行缓冲一次 fwrite 落盘

读：Read(base, cnt)   ──► 一次 fread 把 cnt 行读进连续缓冲
    ReadGo(i)         ──► 只是改下标
    ReadString(...)   ──► 只是从缓冲 memcpy（无 IO）
```

**效果**（5 万行 × 18 字段实测，Linux）：

| 方式 | 吞吐 |
|---|---|
| 逐字段直接读（`ReadString(行号, 字段名)`） | 9.7 万行/秒 |
| 分块读（`Read` + `ReadGo` + `ReadString(列号)`） | **729 万行/秒** |

**75 倍差距**（Windows 实测），全部来自是否把 IO 聚合成块。

### 二、零堆分配的热路径

这是第二个关键点。多数 DBF 库的实现是这样的：

```cpp
// 典型反例：每个字段一次堆分配
for (DBaseColDef column : colDef) {
    std::shared_ptr<std::string> fieldStr =
        std::make_shared<std::string>(recordStr.substr(curPos, column.m_fieldLength));
    m_recordData.push_back(fieldStr);
}
```

18 个字段 = 18 次 `make_shared` + 18 次 `substr` 分配。10 万行 = 360 万次堆操作。

本库的做法是**复用**：

```cpp
// 读：字段直接在连续缓冲上 memcpy 到调用方传入的 std::string
inline int ReadString(size_t nCol, std::string& out) {
    const TDbfField& f = m_vecField[nCol];
    out.assign(pRow + f.nPosition, f.cLength);   // 复用 out 的容量，无新分配
}

// 写：字段直接在缓冲上 memset + memcpy，连临时 std::string 都不产生
static inline void PDBF_FillFieldRaw(char* pField, size_t nFieldLen, ...) {
    memset(pField, cBlank, nFieldLen);
    memcpy(pField, pData, nCopy);
}
```

热路径上**没有 `new` / `delete` / `make_shared`**。

### 三、字段查找用开放寻址哈希，不用 `std::map`

按字段名访问时，`std::map<std::string, size_t>` 每次查找要走红黑树、比较字符串。本库用自建的开地址哈希表 `CDbfFieldMap`：

```cpp
class CDbfFieldMap {
    struct Slot { uint64_t hash; size_t index; };
    std::vector<Slot> m_slots;   // 容量按字段数的 4 倍取 2 的幂
    size_t m_mask;               // 用 & 取模，不用 %
};
```

同时保留「忽略大小写的兜底查找」，兼容老代码用大小写不一致的字段名。

**实测**：18 字段全写、10 万行时：

| 写法 | 耗时 | 相对 |
|---|---|---|
| 按字段名（每次 18 次哈希查找） | 0.71 us/行 | 1.0× |
| 按列号（跳过查找） | **0.30 us/行** | **2.4×** |

**字段查找占总耗时的 58%**。所以热路径应该**用列号代替字段名**（`WriteString(0, ...)` 而非 `WriteString("CODE", ...)`）。

### 四、数值格式化绕开浮点

`WriteDouble` 默认走 `sprintf("%*.*f", 字段宽度, 字段精度, 值)`——但浮点格式化是整条链路上最慢的环节。

本库为此提供了两条路径：

```cpp
// 快路径：定点整数转换（不经过浮点 printf）
static inline void PDBF_FastDoubleToField(char* pField, size_t nFieldLen, double val, ...);
static inline void PDBF_FastIntToField(char* pField, size_t nFieldLen, long long val, char cBlank);
```

**实测对比**（每行 19 个数值字段，10 万行）：

| 方式 | 耗时 | 相对 |
|---|---|---|
| `sprintf("%*.*f")` | 0.113 us/字段 | 1.0× |
| 定点整数转换 | **0.012 us/字段** | **9.6×** |

> 注意：这只是**纯格式化环节**的差距。在端到端写入里，格式化只占一小部分——实测把 `WriteDouble` 换成定点实现后，整行写入反而从 0.020 变成 0.026 us 而**变慢**。原因是端到端路径里 `fflush` 与缓冲管理才是主导，格式化省下的时间被其他开销淹没。
>
> 因此本库**保留 `sprintf` 作为默认路径**，`PDBF_FastDoubleToField` 只作为可选项提供给数值密集的批处理场景。

### 五、跨平台文件一致性（这是设计约束，不是附加功能）

同一份代码在 Windows 与 Linux 上必须写出**逐字节相同**的 `.dbf`。为此做了六件事：

| 措施 | 解决的问题 |
|---|---|
| `#pragma pack(1)` + `static_assert(sizeof == 32)` | 结构体布局不能依赖编译器默认对齐 |
| 写盘前清零 `nPosition` / `nWorkId` / `szReserved` / `cMdxFlag` | 内存专用字段不能泄进文件 |
| 字符串统一 `PDBF_Utf8ToGbk()` | MSVC 字面量是 GBK、GCC 是 UTF-8，转码后落盘才一致 |
| 数值统一 `"%*.*f"`（宽度=字段长、精度=字段小数位） | 不能用平台相关的默认 `%f` |
| `SetLastUpdate()` 可注入日期 | 避免"当天日期"造成的跨天差异 |
| mmap **只用于只读**，写路径一律 `fwrite` + `fflush` | 避免页缓存与 stdio 缓冲混用导致落盘顺序不确定 |

**实测结果**：`FDBF.dbf`（1000 行 × 18 字段）在 GCC 16.2（MinGW/Windows）与 GCC 15.2（Ubuntu）下**逐字节相同**。

### 六、编码转换只做一次，且不会二次转码

DBF 的字符字段是 GBK 字节。问题在于输入可能来自三种来源：

| 来源 | 字节形态 |
|---|---|
| MSVC 源文件里的中文字面量 | GBK |
| GCC/MinGW 源文件里的中文字面量 | UTF-8 |
| 运行时从数据库/网络取回的数据 | 通常是 GBK |

本库的策略是**用合法性判断来源**：

```
输入 → 纯 ASCII？        → 原样
     → 是合法 UTF-8？    → 转成 GBK
     → 不是合法 UTF-8？  → 认定已是 GBK，原样通过（不二次转码）
```

这样三种来源都能得到相同的 GBK 落盘字节。

### 七、截断按字符边界，不切半个汉字

DBF 字段按字节计长。直接 `memcpy(min(字段长度, 字符串长度))` 会切在 GBK 双字节字符中间，产出半个汉字——下游读出来就是乱码。

`CIDbf::TruncateCharsetSafe()` 按 GB18030 字符边界截断：

```
字段 8 字节，输入"甲乙丙丁戊"（GBK 每字 2 字节）
  按字节截断： BC D7 D2 D2 B1 FB B6 A1   ← 恰好 4 个字，侥幸正确
输入"中文截断测试"到 7 字节字段：
  按字节截断： E4 B8 AD E6 96 87 E6      ← 末尾 E6 是半个字
  按字符截断： D6 D0 CE C4 BD D8 20      ← "中文截" + 空格填充
```

### 八、失败要能诊断，不能静默

现场排查最怕「打不开，但不知道为什么」。本库在这一块做了三件事：

```cpp
// 1. 文件名大小写兼容（Linux 大小写敏感，Windows 不敏感）
//    "BJSDZ.DBF" 与 "bjsdz.dbf" 都能找到

// 2. fopen 短重试（杀毒扫描、索引服务、他人持有句柄造成的瞬时失败）
const int MAX_TRY = 3;
for (int i = 0; i < MAX_TRY; ++i) {
    nErr = PDBF_Fopen(&m_pFile, path, mode);
    if (ok) break;
    PDBF_SleepMs(20 * (i + 1));    // 20ms, 40ms
}

// 3. 失败必 Close() 并留下原因
if (m_pFile == NULL) {
    m_strLastError = "fopen failed, errno=... (" + strerror(nErr) + "), path=...";
    return DBF_FILE_ERROR;
}
// 上层：printf("%s", db.LastError().c_str());
```

---

## 性能

测试条件：18 字段 / 记录长度 215 字节 / 5 万行（约 10.7 MB）/ 单线程 / `-O2` / 3 轮取最快。

> 下面的柱状图由 `tests/compare/gen_charts.py` 从原始 `raw.csv` 自动生成，
> 数据更新后重跑该脚本即可刷新，无需手工改图。

<!-- 本节由 tests/compare/gen_charts.py 从 raw.csv 自动生成，勿手工修改 -->

#### 批量写入（Linux，越大越好）

```
FDBFConcurrent  ██████████████████████████████████    301.0 万行/秒
FDBF            ███████████████████████               206.5 万行/秒
PDbf            ██████████                             91.6 万行/秒
pdbf_FZ         ███████████                            95.3 万行/秒
DBFEngine       (无此接口)                                —
dbflib          (无此接口)                                —
```

#### 批量写入（Windows，越大越好）

```
FDBFConcurrent  ██████████████████████████████████    438.6 万行/秒
FDBF            ████████████████████                  257.7 万行/秒
PDbf            █████████                             120.3 万行/秒
pdbf_FZ         ███████                                85.9 万行/秒
DBFEngine       (无此接口)                                —
dbflib          (无此接口)                                —
```

#### 逐行写入（Linux，越大越好）

```
FDBFConcurrent  ██████████████████████████████████    112.8 万行/秒
FDBF            █████████████████████████████          94.7 万行/秒
PDbf            █████████████████                      57.0 万行/秒
pdbf_FZ         ██████████████████                     58.3 万行/秒
DBFEngine       █████████████                          44.3 万行/秒
dbflib          (无此接口)                                —
```

#### 逐行写入（Windows，越大越好）

```
FDBFConcurrent  ██████████████████████████████████     27.2 万行/秒
FDBF            █████████████████████████████          23.0 万行/秒
PDbf            ███████████████████████████            21.9 万行/秒
pdbf_FZ         █████████████████████████              19.7 万行/秒
DBFEngine       ████████████████████                   16.1 万行/秒
dbflib          (无此接口)                                —
```

#### 全量读取（Linux，越大越好）

```
FDBFConcurrent  ██████████████████████████████████   1424.5 万行/秒
FDBF            ██████████████████████████           1105.1 万行/秒
PDbf            ████████████████████                  858.2 万行/秒
pdbf_FZ         ██████████████████                    768.7 万行/秒
DBFEngine       ██                                     77.4 万行/秒
dbflib          ██                                     96.1 万行/秒
```

#### 全量读取（Windows，越大越好）

```
FDBFConcurrent  ██████████████████████████████████   1699.2 万行/秒
FDBF            ███████████████████                   971.4 万行/秒
PDbf            ████████                              411.5 万行/秒
pdbf_FZ         ████████                              412.1 万行/秒
DBFEngine       █                                      65.6 万行/秒
dbflib          █                                      42.2 万行/秒
```

#### 相对倍数（以 FDBF 为 1.0）

**Windows**

| 实现 | 批量写 | 逐行写 | 全量读 |
|---|---:|---:|---:|
| FDBFConcurrent | 1.70× | 1.18× | 1.75× |
| **FDBF** | 1.00× | 1.00× | 1.00× |
| PDbf | 0.47× | 0.95× | 0.42× |
| pdbf_FZ | 0.33× | 0.85× | 0.42× |
| DBFEngine | — | 0.70× | 0.07× |
| dbflib | — | — | 0.04× |

**Linux**

| 实现 | 批量写 | 逐行写 | 全量读 |
|---|---:|---:|---:|
| FDBFConcurrent | 1.46× | 1.19× | 1.29× |
| **FDBF** | 1.00× | 1.00× | 1.00× |
| PDbf | 0.44× | 0.60× | 0.78× |
| pdbf_FZ | 0.46× | 0.62× | 0.70× |
| DBFEngine | — | 0.47× | 0.07× |
| dbflib | — | — | 0.09× |

### 单条操作延迟

| 操作 | Linux | Windows | 数据来源 |
|---|---:|---:|---|
| 批量追加一行（18 字段） | 0.58 us | 0.46 us | `rwbench` |
| 逐行追加一行（含每行提交） | 1.06 us | 4.34 us | `run_all` |
| 原地改一个字段（`WriteField(行,列)`） | 1.07 us | 1.86 us | `rwbench` |
| 读一行（18 字段，缓存模式） | **0.11 us** | 0.11 us | `rwbench` |

说明：
- 「逐行追加」取 `tests/compare/run_all.sh` 的 `write_perrow` 场景（含每行 `WriteCommit`）。
- 其余三项取 `tests/bench/rwbench`，它与 `run_all` 用的是同一张 18 字段 / 215 字节表。
- 两者都是 3 轮取最快，单线程 `-O2`。

### 吞吐随数据规模的变化

无 `fsync` 下扫描 10 万 → 200 万行（Linux），吞吐恒定，无衰减：

| 行数 | 文件大小 | us/行 | 行/秒 |
|---:|---:|---:|---:|
| 10 万 | 19 MB | 0.937 | 107 万 |
| 50 万 | 95 MB | 0.941 | 106 万 |
| 100 万 | 191 MB | 0.941 | 106 万 |
| 200 万 | 382 MB | 0.963 | 104 万 |

### 提升来自哪里

| 设计点 | 量化收益 | 实测依据 |
|---|---|---|
| 块式 IO 取代逐字段 IO | **75 倍** | 逐字段直读 9.7 万行/秒 → 分块读 729 万行/秒（Windows 实测） |
| 复用缓冲取代每字段堆分配 | **2.1~3.0 倍** | 批量写：PDbf 92 万 → FDBF 207 万行/秒 |
| 定点转换取代 `sprintf` | 格式化环节 **9.6 倍**；端到端**未生效** | 纯格式化 0.113 → 0.012 us/字段；但端到端 0.020 → 0.026 us/字段 |
| 列号取代字段名 | **2.4 倍** | 按字段名 0.71 us/行 → 按列号 0.30 us/行；`FindField` 占 58% |

（详细数据与复现方法见 [`tests/compare/`](tests/compare/README.md)）

## 使用场景

### 适合

**1. 交易/清算系统的日终导出与流水追加**

```
撮合/清算进程 ──写──► NQWT.DBF / NQHB.DBF ──读──► 上报/对账程序
```

- 追加型写入（`PrepareAppend` + `WriteCommit`）是最高效的路径
- 单文件串行写入场景，单线程即可达到百万行/秒
- 内置 GBK 转码，源文件无论 UTF-8 还是 GBK 都能产出合规字节

**2. 与既有 DBF 系统对接**

DBF 是很多老系统（券商柜台、财税、报表）的交换格式。需要一个**不需要装驱动、不需要 ODBC、单个头文件拷进来就能用**的库。

**3. 需要在 Windows 与 Linux 间传递 DBF**

本库专门保证了两平台落盘字节一致（见上文第五节）。同一份代码在两平台生成的 `.dbf` 可直接做校验和比对。

**4. 大批量数据导入/导出**

- 导出：`PrepareAppend(N)` 批量写，百万行级
- 导入：`Read(base, cnt)` 分块读，配合 `mmap` 加速只读场景

**5. 内存模式做模板填充**

```cpp
CPDbf db;
db.InitFile("template.dbf");   // 整个模板载入内存，文件句柄随即关闭
// ... 在内存里改数据 ...
db.SaveTo("output.dbf");       // 一次性落盘
```

适合「一份模板生成 N 份报表」的场景。

### 不适合

| 场景 | 原因 |
|---|---|
| **高并发写入同一文件** | 单文件写入必然串行化。请用 `FDBFConcurrent.h`，但注意写吞吐不会随线程数提升 |
| **要求断电不丢** | 默认是 `fflush`（进 OS 页缓存），断电会丢最后几秒。需要 `fsync`，代价高 1~2 个数量级 |
| **需要索引 / SQL 查询** | DBF 是平面文件，无索引能力。需要查询请导入 SQLite / MySQL |
| **单文件 > 2 GB 的极大数据量** | 已用 `fseeko`/`_fseeki64` 支持大文件，但 DBF 头部的记录数是 32 位，上限约 42 亿条记录 |
| **网络共享（CIFS/SMB）上的高频读写** | 延迟由网络往返主导，库本身的优化不起作用 |

---

## API 速览

### 建表

```cpp
int Create(const std::string& strFile, const std::vector<TDbfField>& vecField);
int Create(const std::string& strFile, const std::vector<TDbfField>& vecField,
           unsigned char nVersion);   // FV_FB3 / FV_VFP / FV_MD4 ...
```

### 批量写（推荐）

```cpp
int PrepareAppend(size_t nRecNum);              // 分配 N 行写缓冲
int WriteGo(int nRec);                          // 定位到缓冲内第 nRec 行
int WriteString(const std::string& strName, const std::string& strValue);
int WriteString(size_t nCol, const std::string& strValue);   // 更快：跳过字段名查找
int WriteInt   (size_t nCol, int nValue);
int WriteLong  (size_t nCol, long long nValue);
int WriteDouble(size_t nCol, double fValue);
int WriteCommit();                              // 缓冲 → 文件
int FileCommit();                               // 写文件尾标志 0x1A
```

### 原地改（按记录号）

```cpp
int WriteField(size_t nRecNo, size_t nCol, const std::string& strValue);
int WriteString(size_t nRecNo, const std::string& strName, const std::string& strValue);
int WriteInt   (size_t nRecNo, const std::string& strName, int nValue);
int WriteDouble(size_t nRecNo, const std::string& strName, double fValue);
int WriteFieldBatch(size_t nCol, const std::vector<std::pair<size_t, std::string> >& items);
```

### 分块读（推荐）

```cpp
int Read(int nRecNo, int nRecNum);              // 整块读进内存
int ReadGo(int nRec);                           // 定位到缓冲内第 nRec 行
int ReadString(size_t nCol, std::string& out);
int ReadInt   (size_t nCol, int& out);
int ReadDouble(size_t nCol, double& out);
```

### 直接读（逐字段，慢）

```cpp
std::string ReadString(size_t nRecNo, const std::string& strName);
int ReadField(size_t nRecNo, size_t nCol, std::string& strValue);
```

### 内存模式

```cpp
int InitFile(const std::string& strTemplateFile);   // 模板载入内存
int SaveTo(const std::string& strTargetFile);       // 内存 → 文件
```

### 诊断与控制

```cpp
const std::string& LastError() const;                       // 最近一次失败原因
void SetLastUpdate(int nYear2, int nMonth, int nDay);       // 固定"最后更新"日期
void SetAutoCharset(bool bEnable);                          // 是否自动 UTF-8→GBK
void SetAutoDate(bool bEnable);                             // 是否自动用当天日期
int  Open(const std::string& strFile, bool bReadOnly, bool bUseMMap);  // 只读 mmap
```

---

## 跨平台文件一致性

| 保证项 | 做法 |
|---|---|
| 结构体布局 | `#pragma pack(1)` + `static_assert(sizeof(TDbfHeader) == 32)` |
| 字段描述符 | 写盘前清零 `nPosition` / `nWorkId` / `szReserved` / `cMdxFlag` |
| 字符编码 | `PDBF_Utf8ToGbk()`：合法 UTF-8 转 GBK；非法 UTF-8 视为 GBK 原样通过 |
| 数值格式 | `"%*.*f"`，宽度 = 字段长度，精度 = 字段小数位 |
| 日期 | `SetLastUpdate()` 可注入，避免运行时差异 |
| 大文件偏移 | `fseeko`（POSIX）/ `_fseeki64`（Windows），避免 `long` 在 32 位下溢出 |

**实测**：同一份 1000 行 × 18 字段数据，GCC 16.2（MinGW/Windows）与 GCC 15.2（Ubuntu）生成的文件**逐字节相同**。

### 编码要求

| 平台 | 源文件编码 | 说明 |
|---|---|---|
| MSVC | UTF-8 with BOM，或加 `/utf-8` | 否则中文会按本地代码页解释 |
| GCC / Clang | UTF-8 | 默认即可 |
| POSIX | 需要 `iconv`（glibc 自带） | 无 `iconv.h` 时退化为不转码并定义 `PDBF_NO_ICONV` |

---

## 并发引擎

`FDBFConcurrent.h` 解决两个问题：

**1. 同一进程内对同一文件维护唯一实例**

```cpp
SDbfOptions opts;
opts.eFlushMode = FLUSH_GROUP_COMMIT;

// 无论多少次 Create/Open，返回的都是同一个共享实例
std::shared_ptr<CDbfSharedFile> sf =
    CDbfManager::Instance().Create("data.dbf", fields, FV_FB3, opts);
```

规范化路径去重，读写权限无缝升级，统一生命周期管理。

**2. 多线程并发读写**

| 能力 | 说明 |
|---|---|
| 读路径 | 读锁并发 + 4096 行分块缓存，`CDbfRowView` 零拷贝视图 |
| 写路径 | 锁外格式化（`CDbfRowBuilder`），极短临界区入队 |
| 组提交 | Leader-Follower 模式批量合并写入 |

### 三种刷盘策略

| 模式 | 语义 | 适用 |
|---|---|---|
| `FLUSH_GROUP_COMMIT` | 组提交到 OS 页缓存，跨进程立即可见 | **默认，实时性场景** |
| `FLUSH_GROUP_FSYNC` | 组提交 + `fsync` / `FlushFileBuffers` | 断电不丢 |
| `FLUSH_BUFFERED` | 异步/达阈值才刷盘 | 吞吐优先，非实时 |

### 并发实测

| 项目 | Linux | Windows |
|---|---|---|
| 单线程批量写 | 301 万行/秒 | 439 万行/秒 |
| 单线程全量读 | 1424 万行/秒 | 1699 万行/秒 |
| 2 线程并发读 | 1773 万行/秒 | 1425 万行/秒 |
| 8 线程 `FLUSH_GROUP_FSYNC` | 2881 行/秒 | 7969 行/秒 |
| 组提交 fsync 加速比（8 线程 vs 1 线程） | **3.8 倍** | **3.5 倍** |

**重要**：写入必然串行化。多线程写入不会提升吞吐，反而因锁竞争下降：

| 线程数 | GroupCommit（Linux） | Buffered（Linux） | GroupCommit（Windows） | Buffered（Windows） |
|---|---:|---:|---:|---:|
| 1 | 99.0 万行/秒 | 191.0 万行/秒 | 24.2 万行/秒 | 186.5 万行/秒 |
| 2 | 71.3 万 | 159.6 万 | 22.4 万 | 165.8 万 |
| 4 | 43.2 万 | 140.8 万 | 13.7 万 | 163.9 万 |
| 8 | **29.0 万** | **129.6 万** | **11.1 万** | **144.7 万** |

（每线程固定 5000 行，总行数随线程数线性增长；取 3 轮最快）

**结论**：多线程写请用 `FLUSH_BUFFERED`；`FLUSH_GROUP_COMMIT` 在多线程下是负优化——8 线程时吞吐只剩单线程的 29%（Linux）。

### 与 FDBF.h 的关系

`FDBFConcurrent.h` 内部 `#include "FDBF.h"`，共享字段编码与格式化逻辑。**两者生成的 `.dbf` 逐字节相同**，可混用。

---

## 构建与测试

无需构建——两个头文件都是 header-only，直接 `#include` 即可。

### 测试套件

```sh
cd tests

# 编译全部测试（性能 + 验证）
./build.sh

# 编译多实现对比基准
cd compare && ./build_compare.sh
```

详见 [`tests/README.md`](tests/README.md) 与 [`tests/compare/README.md`](tests/compare/README.md)。

### 测试目录

| 路径 | 内容 |
|---|---|
| `tests/bench/` | 性能基准（读写、规模、模式、成本拆解、持久化代价） |
| `tests/verify/` | 正确性验证（数据类型覆盖、跨平台一致性） |
| `tests/compare/` | 6 个实现的横向对比 + 公开样例 + 第三方库源码 |
| `tests/samples/` | 小尺寸样例 DBF |

### 独立验证工具

`tests/verify/dbflint.py` 是一个不依赖任何 C++ 代码的 DBF 解析器，可作为第三方裁判：

```sh
python tests/verify/dbflint.py dump tests/samples/sample_3rows.dbf
```

输出文件结构、字段描述符、每条记录的全部字段值，并检查 xBase 规范合规性。

---

## 已知限制与取舍

### 1. 数值溢出按"截断"处理，不填星号

xBase 惯例是数值超出字段宽度时整字段填 `*`（表示"数值无效/溢出"）。本库选择**截断**，与 `PDbf.h` / `pdbf_FZ.h` 保持一致。

**风险**：溢出会产出 `"10000."`、`"92233720"` 这类**看起像合法数值、实际值已失真**的文本。

**正常路径不会溢出**：`WriteDouble` 用 `"%*.*f"` 且宽度等于字段长度，输出长度恰好等于字段长度。只有数值本身放不下时才会走到截断。

如需改为填 `*`，改 `FillField` 一处即可。

### 2. 默认不 `fsync`

`WriteCommit` / `FileCommit` 内部只做 `fflush`（数据进 OS 页缓存）。

| 保障级别 | 代价 | 进程崩溃 | 断电 |
|---|---|---|---|
| `fflush` | 0.45~1.7 us | 不丢 | **丢最后几秒** |
| `fsync` 每笔 | 321~592 us | 不丢 | 不丢 |
| `fsync` 攒 100 笔 | 5~7 us | 不丢 | 最多丢 100 笔 |

`FDBFConcurrent.h` 的 `FLUSH_GROUP_FSYNC` 提供强持久化能力。

### 3. 字段描述符的规范差异

三份实现（FDBF / PDbf / pdbf_FZ）在字段描述符的偏移落位上不同：

| 实现 | 偏移 12–15（Field data address） | 偏移 18–19（Reserved） |
|---|---|---|
| **FDBF** | 0 | 0（规范） |
| PDbf | 0 | **写记录偏移**（规范外） |
| pdbf_FZ | **写记录偏移** | 0 |

常规读取器会忽略这两个字段，但严格按规范校验的工具可能报警。**`FDBF.h` 是三者中唯一完全合规的。**

### 4. 未测试的场景

- **网络共享（CIFS/SMB）**：延迟由网络往返与 SMB 协议主导，与本地磁盘不在同一量级
- **MSVC 下的中文落盘**：本报告只在 MinGW GCC 与 Linux GCC 下实测；MSVC 路径走「字面量已是 GBK」的分支，逻辑等价但未经实机验证
- **多线程混合负载的长时间稳定性**：已有短时压力测试，未做小时级浸泡

---

## 许可

Apache License 2.0，见文件头。
