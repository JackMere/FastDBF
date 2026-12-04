#!/bin/sh
# 跑全部对比基准并汇总成 CSV
#
# 用法:
#   ./run_all.sh <outdir> [rows]
#
# 产物:
#   <outdir>/raw.csv      每个实现每场景一行
#   <outdir>/../?         原始数据留在 outdir/data/ 下

set -e
cd "$(dirname "$0")"

OUT=${1:-results}
ROWS=${2:-50000}

mkdir -p "$OUT/data"
RAW="$OUT/raw.csv"
: > "$RAW"

echo "rows=$ROWS" > "$OUT/meta.txt"
echo "host=$(uname -s) $(uname -m)" >> "$OUT/meta.txt"
if command -v g++ >/dev/null 2>&1; then
    echo "compiler=$(g++ --version | head -1)" >> "$OUT/meta.txt"
fi
echo "date=$(date -u '+%Y-%m-%dT%H:%M:%SZ')" >> "$OUT/meta.txt"

for b in cmp_fdbf cmp_pdbf cmp_pdbf_fz cmp_concurrent cmp_dbfengine cmp_dbflib; do
    if [ ! -x "build/$b" ]; then
        echo "skip $b (not built)"
        continue
    fi
    printf '  %-18s' "$b"
    # 第三方库会往 stdout/stderr 打印表头等调试信息，
    # 只保留 RESULT 行进入 raw.csv，其余丢到 .noise 便于排查。
    ./build/"$b" "$OUT/data" "$ROWS" > "$OUT/$b.out" 2> "$OUT/$b.err"
    rc=$?
    grep '^RESULT,' "$OUT/$b.out" >> "$RAW" || true
    cat "$OUT/$b.out" | grep -v '^RESULT,' > "$OUT/$b.noise" 2>/dev/null || true
    if [ $rc -eq 0 ]; then echo "done"; else echo "FAILED(rc=$rc)"; fi
done

echo
echo "== raw.csv =="
cat "$RAW"
