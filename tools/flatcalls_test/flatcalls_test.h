// tools/flatcalls_test: the test's functions (flatcalls_test.cpp, table_test.cpp from run.sh)
#pragma once
#include <algorithm>
#include "ctx.h"
namespace rt {
constexpr u32 kTestFns = 1024;  // distinct functions, by id (an address's index modulo this)
template <u32 I> void tf(Ctx& c) { c.r[3] = I; }
}  // namespace rt
