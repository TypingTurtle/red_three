// Runtime functions vm.cpp and ctx.h refer to that the equivalence test never calls.
#include "runtime.h"
namespace rt {
void psqLoadQ(Ctx&, u32, u32, bool, u32) { fatal("psqLoadQ"); }
void psqStoreQ(Ctx&, u32, u32, bool, u32) { fatal("psqStoreQ"); }
void safepoint(Ctx&, u32) {}
void traceEnter(Ctx&, u32) {}
void ctxResumed(Ctx&) {}
}  // namespace rt
