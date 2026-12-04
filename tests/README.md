# 测试与验证

本目录包含 `FDBF.h` 的全部测试程序。所有程序只依赖仓库根目录的 `FDBF.h`，不含任何业务代码。

## 目录结构

```
tests/
├── build.sh              编译脚本
├── bench/                性能基准
│   ├── demo_schema.h     通用演示表结构（18 字段 / 215 字节）
│   ├── rwbench.cpp       本地读写基准（写入 4 项、读取 5 项）
│   ├── scale.cpp         规模线性度（10 万 → 200 万行）
│   ├── modes.cpp         不同写入模式对比（Open/Close vs 常开 vs 批量）
│   ├── micro.cpp         字段类型成本（C / N-int / N-double）
│   ├── breakdown.cpp     开销构成拆解（FindField 占比）
│   ├── fmt.cpp           数值格式化优化空间
│   ├── durab.cpp         持久化代价（fflush vs fsync vs 批量 fsync）
│   ├── fair.cpp          内存模式 vs 直接落盘（公平对比）
│   ├── e2e.cpp           写入 → 另一进程可见的延迟
│   ├── mtime.cpp         文件 mtime 粒度与刷新行为
│   └── vis.cpp           跨进程可见性验证
├── verify/               正确性与一致性验证
│   ├── dbflint.py        独立 DBF 解析器（不依赖 C++ 代码）
│   ├── compare.py        多实现/多平台的语义差异矩阵
│   ├── gen_types.cpp     数据类型全覆盖生成（可对拍三份头文件）
│   ├── gen_hard.cpp      跨平台一致性加固测试
│   ├── gen_samples.cpp   生成样例 DBF 文件
│   └── xplat_check.cpp   双平台逐字节一致性验证
├── samples/              样例 DBF 文件（可直接用于格式检查）
│   ├── sample_empty.dbf          空表模板
│   ├── sample_3rows.dbf          3 行样例
│   ├── sample_100rows.dbf        100 行样例
│   └── sample_vfp_10rows.dbf     VFP 版本（含 263 字节头部备注区）
└── reports/
    └── performance.md    性能测试报告
```

## 编译

```sh
chmod +x build.sh
./build.sh          # 全部编译到 build/
./build.sh clean    # 清理
```

可用环境变量覆盖编译器：

```sh
CXX=clang++ CXXFLAGS="-std=c++17 -O3 -march=native" ./build.sh
```

Windows 下用 Git Bash 或 WSL 运行同一脚本。

## 运行

```sh
mkdir -p /tmp/dbfout

./build/rwbench /tmp/dbfout     # 本地读写性能
./build/micro   /tmp/dbfout     # 按字段类型的成本
./build/scale   /tmp/dbfout     # 规模线性度
./build/durab   /tmp/dbfout     # 持久化代价
./build/modes   /tmp/dbfout     # 写入模式对比
```

磁盘占用提示：`rwbench` 约 100 MB，`scale` 峰值约 400 MB，`durab` 约 5 MB。

## 验证样例文件

```sh
python verify/dbflint.py dump samples/sample_3rows.dbf
```

`dbflint.py` 是独立的 Python 解析器，不依赖任何 C++ 代码，可作为第三方裁判：

- 解析头部、字段描述符、记录区
- 输出「字段名 → 值」语义视图
- 检查 xBase 规范合规性（字段布局、头长度、记录长度、文件尾标志等）

## 重新生成样例

```sh
./build/gen_samples samples
```

## 跨平台一致性验证

在两个平台上分别生成，然后逐字节比对：

```sh
# Windows
./build/xplat_check /tmp/win_out

# Linux / WSL
./build/xplat_check /tmp/lin_out

# 比对
for f in /tmp/win_out/*.dbf; do
    cmp "$f" "/tmp/lin_out/$(basename $f)" && echo "IDENTICAL $(basename $f)"
done
```

## 对拍三份头文件

`gen_types.cpp` 默认用 `FDBF.h`，可通过 `-DHDR` 切换到其他实现：

```sh
g++ -std=c++11 -DHDR='"../../PDbf.h"' -o build/gen_pdbf verify/gen_types.cpp
g++ -std=c++11 -DHDR='"../../pdbf_FZ.h"' -o build/gen_fz verify/gen_types.cpp
```

三个程序各生成一份 `all.dbf`，再用 `compare.py` 比对语义：

```sh
python verify/compare.py \
    "PDbf=/tmp/o1/all.dbf" \
    "FZ=/tmp/o2/all.dbf" \
    "FDBF=/tmp/o3/all.dbf"
```

## 已知限制

- **CIFS/SMB 网络共享未测试**：所有基准都在本地磁盘上运行。网络共享的延迟取决于网络往返和 SMB 协议开销，量级完全不同。
- **`fsync` 依赖具体文件系统**：`durab` 测的是本机 SSD 的表现，不同磁盘（HDD / 企业级 NVMe / 虚拟化存储）会有数量级差异。
- **单线程**：未测试多线程并发写入。DBF 本身不支持并发写，多线程需在应用层加锁。
