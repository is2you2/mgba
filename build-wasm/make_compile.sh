#!/usr/bin/env bash
set -euo pipefail

output_dir="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
source_dir="$(dirname -- "$output_dir")"
build_dir="${MGBA_WASM_BUILD_DIR:-$output_dir/.cmake-wasm}"

emcmake cmake -S "$source_dir" -B "$build_dir" \
    -DLIBMGBA_ONLY=ON -DCMAKE_BUILD_TYPE=Release -DCMAKE_C_FLAGS="-pthread -D_GNU_SOURCE"
cmake --build "$build_dir" --target mgba --parallel "${CMAKE_BUILD_PARALLEL_LEVEL:-4}"
"$output_dir/compile_wasm.sh" "$build_dir"
