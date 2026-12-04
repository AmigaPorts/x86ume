# SPDX-License-Identifier: MPL-2.0
set(CMAKE_SYSTEM_NAME Generic)
set(CMAKE_SYSTEM_PROCESSOR x86_64)

set(CMAKE_C_COMPILER gcc)
set(CMAKE_CXX_COMPILER g++)
# Preserve the original AArch64 plain-char convention in shared C and C++.
set(CMAKE_C_FLAGS_INIT "-funsigned-char")
set(CMAKE_CXX_FLAGS_INIT "-funsigned-char")
set(CMAKE_AR ar)
set(CMAKE_RANLIB ranlib)
set(CMAKE_OBJCOPY objcopy)
set(CMAKE_TRY_COMPILE_TARGET_TYPE STATIC_LIBRARY)
