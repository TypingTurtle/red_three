# OpenXR headers

`include/openxr/openxr.h`, `openxr_platform.h` and `openxr_platform_defines.h`, unchanged, from
the Khronos OpenXR SDK (https://github.com/KhronosGroup/OpenXR-SDK, `include/openxr`, main
branch on 2026-11-28; `XR_CURRENT_API_VERSION` 1.1.65). License: Apache-2.0 (`LICENSE`).

Headers only: Red Three loads the OpenXR loader (`openxr_loader.dll` / `libopenxr_loader.so.1`)
at run time (`src/runtime/vr/openxr.cpp`) and does not link it.
