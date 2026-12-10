#!/bin/bash
# The flight stick's turret aim that stays where it is left (src/runtime/stick_hold.h): builds and
# runs stick_hold_test.cpp. Usage: tools/stick_hold_test/run.sh  (Linux, clang++ or g++)
set -e
here=$(cd "$(dirname "$0")" && pwd)
cxx=${CXX:-$(command -v clang++ || command -v g++)}
out=$(mktemp -d /tmp/stick_hold_test.XXXXXX)
trap 'rm -rf "$out"' EXIT
"$cxx" -O1 -std=c++20 -Wall -I"$here/../../src/runtime" -o "$out/t" "$here/stick_hold_test.cpp"
"$out/t"
