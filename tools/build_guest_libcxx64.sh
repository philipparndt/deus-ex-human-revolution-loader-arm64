#!/bin/sh
# Build x86_64 libc++, libc++abi and libunwind from LLVM sources for 64-bit
# guests (Mankind Divided). The guest's inlined std::string code uses the x86_64
# layout, which differs from arm64's (_LIBCPP_ABI_ALTERNATE_STRING_LAYOUT), so
# the host's libc++ cannot be used; C++ exceptions also have to unwind guest
# frames, which only an x86_64 libunwind running as guest code can do.
#
# Output: build/guest64/lib/{libc++.1.dylib,libc++abi.1.dylib,libunwind.1.dylib}
set -e
VER=20.1.8
ROOT=$(cd "$(dirname "$0")/.." && pwd)
SRC=$ROOT/build/guest-src/llvm-project-$VER.src
OUT=$ROOT/build/guest64
if [ ! -d "$SRC/runtimes" ]; then
    mkdir -p "$ROOT/build/guest-src"
    cd "$ROOT/build/guest-src"
    curl -sSLf -o llvm.tar.xz "https://github.com/llvm/llvm-project/releases/download/llvmorg-$VER/llvm-project-$VER.src.tar.xz"
    tar xJf llvm.tar.xz "llvm-project-$VER.src/libcxx" "llvm-project-$VER.src/libcxxabi" \
        "llvm-project-$VER.src/libunwind" "llvm-project-$VER.src/runtimes" "llvm-project-$VER.src/cmake" \
        "llvm-project-$VER.src/llvm/cmake" "llvm-project-$VER.src/llvm/utils/llvm-lit" "llvm-project-$VER.src/third-party" "llvm-project-$VER.src/libc"
fi
mkdir -p "$OUT/obj"
cd "$OUT/obj"
cmake -G "Unix Makefiles" "$SRC/runtimes" \
    -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_OSX_ARCHITECTURES=x86_64 \
    -DCMAKE_OSX_DEPLOYMENT_TARGET=11.0 \
    -DCMAKE_INSTALL_PREFIX="$OUT" \
    -DLLVM_ENABLE_RUNTIMES="libcxx;libcxxabi;libunwind" \
    -DLIBCXX_INCLUDE_TESTS=OFF -DLIBCXX_INCLUDE_BENCHMARKS=OFF \
    -DLIBCXXABI_INCLUDE_TESTS=OFF -DLIBUNWIND_INCLUDE_TESTS=OFF \
    -DLIBCXX_ENABLE_STATIC=OFF -DLIBCXXABI_ENABLE_STATIC=OFF -DLIBUNWIND_ENABLE_STATIC=OFF \
    -DLIBCXXABI_USE_LLVM_UNWINDER=ON \
    -DLIBCXX_ABI_VERSION=1 >/dev/null
make -j"$(sysctl -n hw.ncpu)" install-cxx install-cxxabi install-unwind >/dev/null
ls -la "$OUT/lib"/*.dylib
