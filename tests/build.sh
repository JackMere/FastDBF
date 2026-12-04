#!/bin/sh
# 编译全部测试程序
#
# 用法:
#   ./build.sh            编译到 build/ 目录
#   ./build.sh clean      清理

set -e

cd "$(dirname "$0")"

if [ "$1" = "clean" ]; then
    rm -rf build
    echo "cleaned"
    exit 0
fi

mkdir -p build

CXX=${CXX:-g++}
CXXFLAGS=${CXXFLAGS:--std=c++11 -O2 -Wall -Wextra}

echo "compiler: $CXX"
echo "flags   : $CXXFLAGS"
echo

for f in bench/*.cpp verify/*.cpp; do
    name=$(basename "$f" .cpp)
    printf '  %-16s' "$name"
    # 用到 std::thread 的加 -pthread
    case "$name" in
        e2e|mtime|test_concurrent|concurrent_bench) EXTRA="-pthread" ;;
        *)         EXTRA="" ;;
    esac
    if $CXX $CXXFLAGS $EXTRA -o "build/$name" "$f" 2>"build/$name.err"; then
        echo "ok"
        rm -f "build/$name.err"
    else
        echo "FAILED"
        cat "build/$name.err"
        exit 1
    fi
done

echo
echo "done -> build/"
