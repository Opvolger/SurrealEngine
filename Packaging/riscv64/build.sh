#!/bin/sh
# Cross-compile SurrealEngine for riscv64 in the container from ./Containerfile.
#
#   Packaging/riscv64/build.sh [extra cmake args]
#
# CFLAGS/CXXFLAGS from the environment are used for a new build dir, e.g. a profiling build with frame pointers:
#   BUILD=build-riscv64-fp CXXFLAGS="-fno-omit-frame-pointer" CFLAGS="-fno-omit-frame-pointer" Packaging/riscv64/build.sh
#
# Output: build-riscv64/ (SurrealEngine, SurrealEditor, SurrealDebugger).
# Build the image first:
#   podman build -t surrealengine-riscv64 -f Packaging/riscv64/Containerfile Packaging/riscv64
set -e
cd "$(dirname "$0")/../.."
IMAGE=${IMAGE:-surrealengine-riscv64}
BUILD=${BUILD:-build-riscv64}

exec podman run --rm -e CFLAGS -e CXXFLAGS -v "$PWD":/src:Z -w /src "$IMAGE" sh -c "
	set -e
	# zipdir (packs Resources/ into SurrealEngine.pk3) has to run here, so build it for the build machine.
	mkdir -p $BUILD/host
	[ $BUILD/host/zipdir -nt Tools/Zipdir/Zipdir.cpp ] || g++ -std=c++20 -O2 -o $BUILD/host/zipdir \
		Tools/Zipdir/*.cpp -x c Thirdparty/miniz/miniz.c -IThirdparty -IThirdparty/miniz
	cmake -S . -B $BUILD -DZIPDIR_EXECUTABLE=/src/$BUILD/host/zipdir -G Ninja \
		-DCMAKE_BUILD_TYPE=${BUILD_TYPE:-Release} \
		-DCMAKE_SYSTEM_NAME=Linux \
		-DCMAKE_SYSTEM_PROCESSOR=riscv64 \
		-DCMAKE_C_COMPILER=riscv64-linux-gnu-gcc \
		-DCMAKE_CXX_COMPILER=riscv64-linux-gnu-g++ \
		-DCMAKE_FIND_ROOT_PATH=/usr/riscv64-linux-gnu \
		-DCMAKE_LIBRARY_ARCHITECTURE=riscv64-linux-gnu \
		-DCMAKE_BUILD_RPATH_USE_ORIGIN=ON \
		$*
	cmake --build $BUILD
	riscv64-linux-gnu-strip -o $BUILD/SurrealEngine.stripped $BUILD/SurrealEngine
"
