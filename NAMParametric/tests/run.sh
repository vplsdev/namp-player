#!/usr/bin/env bash
# Build and run the NAMParametric unit tests (no Xcode, no plugin build needed):
#   NAMParametric/tests/run.sh
# Needs the submodules (git submodule update --init) and a C++20 compiler (clang++ or g++).
set -euo pipefail
here="$(cd "$(dirname "$0")" && pwd)"
core="$here/../../NeuralAmpModelerCore"
build="$here/build"
mkdir -p "$build"
CXX=${CXX:-clang++}
flags=(-std=c++20 -O2 -DNAM_ENABLE_A2_FAST -I"$core" -isystem "$here/../../eigen"
       -I"$core/Dependencies/nlohmann" ${EXTRA_CXXFLAGS:-})

# The NAM core is compiled once (objects, not an archive: model architectures register
# themselves from static initializers, which a linker would drop from an archive).
if [ ! -f "$build/core/.done" ] || [ -n "$(find "$core/NAM" -newer "$build/core/.done" -name '*.[ch]*' | head -1)" ]; then
  echo "building NeuralAmpModelerCore..."
  rm -rf "$build/core" && mkdir -p "$build/core"
  pids=()
  for src in "$core"/NAM/*.cpp "$core"/NAM/*/*.cpp; do
    obj="$build/core/$(basename "${src%.cpp}").$(basename "$(dirname "$src")").o"
    "$CXX" "${flags[@]}" -c "$src" -o "$obj" & pids+=($!)
  done
  for p in "${pids[@]}"; do wait "$p"; done
  touch "$build/core/.done"
fi

for t in test_namp_vectors test_namp_switch test_baked_player; do
  "$CXX" "${flags[@]}" "$here/$t.cpp" "$build"/core/*.o -o "$build/$t"
done

failed=0
run() { echo "== $*"; "$@" || failed=1; }
run "$build/test_namp_vectors" "$here/vectors"
run "$build/test_namp_switch" "$here/vectors"
run "$build/test_baked_player" "$here/vectors"
[ $failed = 0 ] && echo "ALL TESTS PASSED" || { echo "SOME TESTS FAILED"; exit 1; }
