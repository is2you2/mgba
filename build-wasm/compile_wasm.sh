#!/usr/bin/env bash
set -euo pipefail

script_dir="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
source_dir="$(dirname -- "$script_dir")"
build_dir="${1:-${MGBA_WASM_BUILD_DIR:-$script_dir/.cmake-wasm}}"
output_dir="${MGBA_WASM_OUTPUT_DIR:-$script_dir}"
mkdir -p -- "$output_dir"

# Set MGBA_WASM_ES_MODULE=1 for bundlers using a default ES module import.
emcc "$source_dir/src/platform/wasm/wasm-main.c" "$build_dir/libmgba.a" \
    -I"$source_dir/include" -I"$source_dir/src" -I"$build_dir/include" \
    -D_GNU_SOURCE -DENABLE_DIRECTORIES -DENABLE_VFS -DENABLE_VFS_FD \
    -DM_CORE_GB -DM_CORE_GBA -DUSE_PTHREADS \
    -pthread -sPTHREAD_POOL_SIZE=4 \
    -sMODULARIZE=1 -sEXPORT_ES6="${MGBA_WASM_ES_MODULE:-0}" -sEXPORT_NAME=createMGBA \
    -sINITIAL_MEMORY=128MB -sALLOW_MEMORY_GROWTH=1 \
    -sEXPORTED_FUNCTIONS='["_malloc","_free"]' \
    -sEXPORTED_RUNTIME_METHODS='["ccall","cwrap","HEAP8","HEAPU8","HEAP16","HEAP32","setValue","getValue"]' \
    -O3 -o "$output_dir/mgba.js"
chmod 644 "$output_dir/mgba.js" "$output_dir/mgba.wasm"
