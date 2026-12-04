# DBF 读写实现对比基准

对 6 个 C++ DBF 实现做同一口径的读写性能对比，并验证它们生成的 `.dbf` 文件是否语义等价、是否跨平台字节一致。

## 目录

- [对比对象](#对比对象)
- [测试环境](#测试环境)
- [测试方法](#测试方法)
- [性能数据](#性能数据)
- [结论](#结论)
- [正确性与一致性验证](#正确性与一致性验证)
- [已知差异](#已知差异)
- [复现步骤](#复现步骤)
- [限制](#限制)

---

## 对比对象

| 实现 | 来源 | 说明 |
|---|---|---|
| **FDBF.h** | 本仓库 | `PDbf.h` 与 `pdbf_FZ.h` 的合并版，单线程读写 |
| **FDBFConcurrent.h** | 本仓库 | 并发引擎，单例管理 + 读写锁 + 组提交 |
| **PDbf.h** | 本仓库（历史版本） | 上游为 [arbboter/PDbf](https://github.com/arbboter/PDbf) |
| **pdbf_FZ.h** | 本仓库（历史版本） | `PDbf.h` 的功能增强分支 |
| **DBFEngine** | [bramhe/DBFEngine](https://github.com/bramhe/DBFEngine) ★32 | 2013 年，支持 FoxPro DBF 读写 |
| **dbflib** | [fschutt/dbflib](https://github.com/fschutt/dbflib) ★9 | 2018 年，仅读取，一次性载入全文件 |

未纳入：`QDbf`（★18）依赖 Qt 运行时，与本地库不可比。

第三方库源码原样放在 `thirdparty/` 下，便于核对与复现。

## 测试环境

| 项目 | Windows | Linux |
|---|---|---|
| 主机 | Intel Core Ultra 9 285H | 同机 WSL2 |
| 系统 | Windows 11 (10.0.26200) | Ubuntu 26.04 |
| 编译器 | MinGW-w64 GCC **16.2.0** | GCC **15.2.0** |
| 磁盘 | 本地 SSD | 本地 SSD |
| 编译选项 | `-std=c++11 -O2 -Wall -Wextra` | 同左 |

原始数据与元信息见 `results_win/`、`results_linux/`（`raw.csv` + `meta.txt`）。

## 测试方法

### 统一的表结构

所有实现写同一张表：**18 字段 / 记录长度 215 字节**，覆盖 `C`（字符）、`N`（数值）、`D`（日期）、`L`（逻辑）四种类型。

| 列号 | 字段名 | 类型 | 长度 | 小数位 |
|---|---|---|---|---|
| 0 | ID | N | 10 | 0 |
| 1 | BIZDATE | D | 8 | 0 |
| 2 | BIZTIME | C | 8 | 0 |
| 3 | CODE | C | 12 | 0 |
| 4 | NAME | C | 20 | 0 |
| 5 | TYPE | C | 4 | 0 |
| 6 | AMOUNT | N | 16 | 2 |
| 7 | PRICE | N | 14 | 3 |
| 8 | QTY | N | 12 | 0 |
| 9 | BALANCE | N | 16 | 2 |
| 10 | ACCOUNT | C | 20 | 0 |
| 11 | BRANCH | C | 10 | 0 |
| 12 | OPERATOR | C | 12 | 0 |
| 13 | STATUS | C | 2 | 0 |
| 14 | FLAG | L | 1 | 0 |
| 15 | SEQ | N | 9 | 0 |
| 16 | EXT1 | C | 20 | 0 |
| 17 | NOTE | C | 20 | 0 |

表结构定义在 `bench_common.h`，所有实现共用，不含任何业务字段。

### 三个场景

| 场景 | 含义 | 对应 API |
|---|---|---|
| `write_batch` | 一次批量写入 5 万行 | `PrepareAppend(N)` + 循环写 + `WriteCommit` / 并发版 `AppendBatch` |
| `write_perrow` | 逐行写入 5 万行，每行都提交 | 每行 `PrepareAppend(1)` + `WriteCommit` / `AppendRow` |
| `read_all` | 读取 5 万行的全部 18 个字段 | 分批 `Read` + `ReadGo` + `ReadString(nCol)` / `BatchReader` + `RowView` |

### 计时口径

- 每个场景跑 **3 轮，取最快值**（排除首次冷启动与偶发抖动）
- 只统计核心读写循环，不含建表、生成数据的时间
- 数据量固定 5 万行（约 10.7 MB）
- 单线程
- 输出机器可读的 `RESULT,<实现>,<场景>,<行数>,<耗时ms>,<us/行>,<行/秒>`

> 注意：单次测量存在抖动，`write_perrow` 这类每行都要 `fflush` 的场景波动可达 ±20%。表中数字用于判断**量级差异**，不宜用于比较 5% 以内的差距。

## 性能数据

单位：**行/秒**（越大越好）。

### 批量写入（`write_batch`）

| 实现 | Windows | Linux |
|---|---:|---:|
| **FDBFConcurrent** | **4,385,580** | **3,009,745** |
| FDBF | 2,577,094 | 2,064,786 |
| PDbf | 1,203,216 | 916,314 |
| pdbf_FZ | 858,701 | 952,963 |
| DBFEngine | — | — |
| dbflib | — | — |

`—` 表示该实现没有批量接口（DBFEngine 只能逐条追加，dbflib 无写入能力）。

### 逐行写入（`write_perrow`）

| 实现 | Windows | Linux |
|---|---:|---:|
| **FDBFConcurrent** | **272,404** | **1,128,244** |
| FDBF | 230,397 | 947,038 |
| PDbf | 219,347 | 569,896 |
| pdbf_FZ | 196,522 | 582,635 |
| DBFEngine | 161,139 | 443,265 |
| dbflib | — | — |

### 全量读取（`read_all`）

| 实现 | Windows | Linux |
|---|---:|---:|
| **FDBFConcurrent** | **16,992,353** | **14,244,844** |
| FDBF | 9,714,019 | 11,051,150 |
| PDbf | 4,114,549 | 8,582,384 |
| pdbf_FZ | 4,120,823 | 7,686,715 |
| dbflib | 421,905 | 961,219 |
| DBFEngine | 656,027 | 774,494 |

### 相对倍数（以 FDBF.h 为 1.0，Win / Linux 分列）

| 实现 | 批量写 | 逐行写 | 全量读 |
|---|---:|---:|---:|
| FDBFConcurrent | 1.70 / 1.46 | 1.18 / 1.19 | 1.75 / 1.29 |
| FDBF | 1.00 / 1.00 | 1.00 / 1.00 | 1.00 / 1.00 |
| PDbf | 0.47 / 0.44 | 0.95 / 0.60 | 0.42 / 0.78 |
| pdbf_FZ | 0.33 / 0.46 | 0.85 / 0.62 | 0.42 / 0.70 |
| DBFEngine | — | 0.70 / 0.47 | 0.07 / 0.07 |
| dbflib | — | — | 0.04 / 0.09 |

注意 `read_all` 一列里 PDbf / pdbf_FZ 在两个平台差异明显（0.42 vs 0.78），
原因是 Windows 下 CRT 的 `std::string` 小对象构造开销更高。

## 结论

**1. 批量写是最大分水岭**

`FDBF` 的批量写比 `PDbf` 快 2.1~2.3 倍、比 `pdbf_FZ` 快 2.2~3.0 倍。差距来自字段填充路径：`PDbf.h` 每个字段一次 `new char[]` / `delete[]`，18 个字段 × 5 万行 = 180 万次堆操作；`FDBF.h` 在复用缓冲上直接 `memset` + `memcpy`，零分配。

**2. 逐行写的瓶颈不在格式化，而在 `fflush`**

`FDBF` 的逐行写在 Linux 上 94.7 万行/秒、Windows 上只有 23 万行/秒——**4 倍差距纯粹来自操作系统的 `fflush` 实现差异**。Windows 的 CRT 缓冲刷新代价明显更高。

**3. 读取差距主要来自「是否零分配」**

| 实现 | 读取方式 | 每行分配次数 |
|---|---|---|
| FDBF / FDBFConcurrent | 整块读入缓冲，字段直接 `memcpy` 到复用 `std::string` | 0 |
| PDbf / pdbf_FZ | 同上（但多一次 `std::string` 构造） | 0（有临时对象） |
| DBFEngine | 每行 `fseek` + 每字段返回 `std::string` 副本 | 18 |
| dbflib | 全文件载入 + 每字段 `make_shared<std::string>(substr(...))` | 18 |

dbflib 慢 11.5~23 倍、DBFEngine 慢 14~15 倍，本质是堆分配次数。

**4. 并发引擎的收益集中在两处**

- **读取**：BatchReader + RowView 零拷贝视图，比 CPDbf 快 1.3~1.8 倍
- **批写**：`CDbfBatchBuilder` 是连续整块缓冲，一次 `PWrite` 落盘，快 1.5~1.7 倍

但 `write_perrow` 只快 1.2 倍——因为两种实现都要每行落盘，锁开销抵消了部分收益。

## 正确性与一致性验证

### 三份 CPDbf 实现：语义完全等价

用 `compare_outputs.py` 按数值归一化后比较 1000 行 × 18 字段：

```
FDBF vs PDbf    : 值完全相同
  原始字节不同但值相同（格式差异）: 3000 处
  数值不相等                        : 0 处
  字符串/日期等不等                 : 0 处

FDBF vs pdbf_FZ : 值完全相同
  原始字节不同但值相同（格式差异）: 0 处
  数值不相等                        : 0 处
```

**18000 个字段值零差异**。所有字节差异都能归因于两类格式问题（见下节）。

### 跨平台字节一致

| 文件 | Windows (GCC 16.2) | Linux (GCC 15.2) | 结果 |
|---|---|---|---|
| `FDBF.dbf` | 215,610 B | 215,610 B | **IDENTICAL** |
| `PDbf.dbf` | 215,610 B | 215,610 B | **IDENTICAL** |
| `pdbf_FZ.dbf` | 215,610 B | 215,610 B | **IDENTICAL** |

1000 行 × 18 字段的文件在两个平台上**逐字节相同**。

### 并发引擎与 CPDbf 输出一致

`FDBFConcurrent.h` 的 `AppendBatch` / `AppendRow` 产出的 `.dbf`，与 `FDBF.h` 的 `CPDbf` **逐字节相同**。

### 样例文件校验值

`samples/` 下有三份 200 行的公开样例（各 43,610 字节），校验值见 `samples/checksums.txt`：

```
FDBF.dbf     full=401188bc2a9372c7...  body=0b3a900b87b440b8...
PDbf.dbf     full=1af3b6d5d1eb7f15...  body=b44eee167145b794...
pdbf_FZ.dbf  full=92ac8f0aa0a6d4de...  body=22997f0cfc00581c...
```

`body` 是跳过文件头前 4 字节（版本号 + 最后更新日期）后的哈希。之所以额外提供，是因为 `PDbf.h` / `pdbf_FZ.h` 没有 `SetLastUpdate()`，写入的是**当天日期**，它们的 `full` 哈希每天都会变；`body` 则可以长期复用。

## 已知差异

三份 CPDbf 实现之间有两处非数据性的字节差异，**都不影响读取结果**：

### 1. 字段描述符的偏移落位

xBase 规范中，字段描述符（32 字节）的偏移 12–15 是 *Field data address*，18–19 是 *Reserved for multi-user dBASE*（应为 0）。

| 实现 | 偏移 12–15 | 偏移 18–19 |
|---|---|---|
| FDBF | 写 0 | 写 0（规范） |
| PDbf | 写 0 | **写记录偏移**（规范外） |
| pdbf_FZ | **写记录偏移** | 写 0 |

实测统计（18 个字段）：

```
FDBF       addr!=0: 0     res18!=0: 0
PDbf       addr!=0: 0     res18!=0: 18
pdbf_FZ    addr!=0: 18    res18!=0: 0
```

常规读取器会忽略这两个字段，但严格按规范校验的工具可能报警。**`FDBF.h` 是三者中唯一完全合规的。**

### 2. 数值字段的填充与精度

| 实现 | 格式串 | `1234.56` 在 16 字节字段里的落盘结果 |
|---|---|---|
| PDbf | `"%f"` | `1234.560000`（左对齐，固定 6 位小数） |
| FDBF / pdbf_FZ | `"%*.*f"` | `         1234.56`（右对齐到字段宽度，按字段精度） |

两者**数值相等**，只是排版不同。`compare_outputs.py` 按数值归一化后确认零差异。

> 注意：如果下游程序对数值字段做**字符串精确匹配**（而不是按数值解析），这两种格式会产生不同结果。

## 复现步骤

### 编译

```sh
cd tests/compare
./build_compare.sh
```

产物在 `build/`，共 6 个基准程序 + 3 个验证程序。MinGW 下脚本会自动加 `-static-libgcc -static-libstdc++`，避免运行时找不到 DLL。

### 跑基准

```sh
./run_all.sh results_mine 50000
```

输出 `results_mine/raw.csv`（每个实现每场景一行）、`meta.txt`（环境信息），原始 `.dbf` 在 `results_mine/data/`。

### 跑正确性验证

```sh
mkdir -p /tmp/verify
./build/verify_fdbf    /tmp/verify 1000
./build/verify_pdbf    /tmp/verify 1000
./build/verify_pdbf_fz /tmp/verify 1000

python compare_outputs.py /tmp/verify FDBF PDbf pdbf_FZ
```

### 生成公开样例与校验值

```sh
./build/verify_fdbf    samples 200
./build/verify_pdbf    samples 200
./build/verify_pdbf_fz samples 200
python make_samples.py samples
```

## 限制

**1. 未测试网络共享（CIFS / SMB）**

所有数据都在本地磁盘上。走网络共享时，延迟由网络往返与 SMB 协议开销主导，与这里的数字不在同一量级。

**2. 未测试 `fsync` 强持久化**

`write_perrow` 用的是 `fflush`（数据进 OS 页缓存），并未真正落盘。若要求「断电不丢」，需要 `fsync`，代价会高出 1~2 个数量级。

**3. 未测试多线程并发**

`FDBFConcurrent.h` 的多线程扩展性见 `tests/bench/concurrent_bench.cpp` 与 `tests/bench/scalability.cpp`。注意：同一文件的写入必然串行化，线程数增加不会提升写吞吐。

**4. 单次测量，存在抖动**

每场景 3 轮取最快。`write_perrow` 受 `fflush` 影响波动较大。若要做严肃的统计结论，应增加轮数并报告中位数与置信区间。

**5. 第三方库有兼容性限制**

- **DBFEngine** 硬编码要求「记录起始 = 32 + 32×字段数 + 264」（只认 VFP 布局），**读不了标准 dBASE III 文件**。上表中它的读取数据是读自己的 VFP 文件得出的。
- **dbflib** 假定字段区长度是 32 的整数倍，**读不了 VFP 文件**（263 字节备注区会破坏整除性）。它的读取数据是读标准 dBASE III 文件得出的。

这两条是它们自身的设计限制，与性能无关，但意味着它们**不能直接替换** `FDBF.h`。

**6. 编译器的字面量编码差异**

MinGW/GCC 的窄字符串字面量是 UTF-8 字节，MSVC 是本地代码页（中文 Windows 为 GBK）。`FDBF.h` 写盘前统一转 GBK，因此两平台落盘一致；但本报告未在 MSVC 下实测。
