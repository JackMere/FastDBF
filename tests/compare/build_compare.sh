#!/bin/sh
# 编译全部对比基准
#
# 用法:
#   ./build_compare.sh           编译到 build/
#   ./build_compare.sh clean     清理
#
# 产物（每个对应一个实现，因为 CPDbf 同名类不能共存于同一编译单元）:
#   build/cmp_fdbf         FDBF.h
#   build/cmp_pdbf         PDbf.h（原版）
#   build/cmp_fz           pdbf_FZ.h
#   build/cmp_concurrent   FDBFConcurrent.h
#   build/cmp_dbfengine    bramhe/DBFEngine
#   build/cmp_dbflib       fschutt/dbflib

set -e
cd "$(dirname "$0")"

if [ "$1" = "clean" ]; then
    rm -rf build
    echo "cleaned"
    exit 0
fi

mkdir -p build

CXX=${CXX:-g++}
CXXFLAGS=${CXXFLAGS:--O2 -Wall -Wextra}
STD="-std=c++11"
ROOT=../..

# MinGW(Windows) 下默认动态链接 libstdc++/libgcc，运行时若 PATH 没有 MinGW
# 的 bin 目录会直接报 127。静态链接掉这两个库，产物可直接拷走运行。
case "$(uname -s)" in
    MINGW*|MSYS*|CYGWIN*)
        CXXFLAGS="$CXXFLAGS -static-libgcc -static-libstdc++"
        ;;
esac

echo "compiler: $CXX"
echo "flags   : $STD $CXXFLAGS"
echo

# ---- CPDbf 系三份（同一份源码，-DHDR 切换）----
for h in FDBF PDbf pdbf_FZ; do
    name=$(echo "$h" | tr 'A-Z' 'a-z')
    printf '  %-16s' "cmp_$name"
    if $CXX $STD $CXXFLAGS -DHDR="\"$ROOT/$h.h\"" -DBENCH_IMPL_NAME="\"$h\"" \
        -o "build/cmp_$name" compare_bench.cpp 2>"build/cmp_$name.err"; then
        echo "ok"
        rm -f "build/cmp_$name.err"
    else
        echo "FAILED"
        cat "build/cmp_$name.err"
        exit 1
    fi
done

# ---- 并发引擎 ----
printf '  %-16s' "cmp_concurrent"
if $CXX $STD $CXXFLAGS -pthread -o build/cmp_concurrent compare_bench_conc.cpp 2>"build/cmp_concurrent.err"; then
    echo "ok"
    rm -f "build/cmp_concurrent.err"
else
    echo "FAILED"
    cat "build/cmp_concurrent.err"
    exit 1
fi

# ---- DBFEngine ----
printf '  %-16s' "cmp_dbfengine"
if $CXX $STD $CXXFLAGS -DUSE_DBFENGINE -Ithirdparty/DBFEngine \
    -o build/cmp_dbfengine compare_bench_third.cpp thirdparty/DBFEngine/dbf.cpp \
    2>"build/cmp_dbfengine.err"; then
    echo "ok"
    rm -f "build/cmp_dbfengine.err"
else
    echo "FAILED"
    cat "build/cmp_dbfengine.err"
    exit 1
fi

# ---- dbflib ----
printf '  %-16s' "cmp_dbflib"
if $CXX $STD $CXXFLAGS -DUSE_DBFLIB -Ithirdparty/dbflib/include \
    -o build/cmp_dbflib compare_bench_third.cpp thirdparty/dbflib/src/*.cpp \
    2>"build/cmp_dbflib.err"; then
    echo "ok"
    rm -f "build/cmp_dbflib.err"
else
    echo "FAILED"
    cat "build/cmp_dbflib.err"
    exit 1
fi

# ---- 一致性验证程序（每个实现产出一个独立 .dbf 供比对）----
for h in FDBF PDbf pdbf_FZ; do
    name=$(echo "$h" | tr 'A-Z' 'a-z')
    printf '  %-16s' "verify_$name"
    EXTRA_DEF=""
    [ "$h" = "FDBF" ] && EXTRA_DEF="-DBENCH_HAS_SETDATE"
    if $CXX $STD $CXXFLAGS -DHDR="\"$ROOT/$h.h\"" -DBENCH_IMPL_NAME="\"$h\""         $EXTRA_DEF -o "build/verify_$name" verify_out.cpp 2>"build/verify_$name.err"; then
        echo "ok"
        rm -f "build/verify_$name.err"
    else
        echo "FAILED"
        cat "build/verify_$name.err"
        exit 1
    fi
done

echo
echo "done -> build/"
