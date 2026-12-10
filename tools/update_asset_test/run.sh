#!/bin/bash
# Which file of a GitHub release each build's updater downloads (src/runtime/update_asset.h):
# builds and runs update_asset_test.cpp. Usage: tools/update_asset_test/run.sh  (Linux, clang++ or g++)
set -e
here=$(cd "$(dirname "$0")" && pwd)
cxx=${CXX:-$(command -v clang++ || command -v g++)}
out=$(mktemp -d /tmp/update_asset_test.XXXXXX)
trap 'rm -rf "$out"' EXIT
"$cxx" -O1 -std=c++20 -Wall -I"$here/../../src/runtime" -o "$out/t" "$here/update_asset_test.cpp"
"$out/t"
