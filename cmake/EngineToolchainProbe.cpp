// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Caleb Buahin
/**
 * @file EngineToolchainProbe.cpp
 * @brief Names the C++ library and the C library a build uses, for the compatibility key.
 * @details cmake/EngineAbi.cmake compiles this file, never runs it, and reads the two texts below
 * from the object file. They hold what the compiler's name does not settle: Clang builds against
 * libc++ or libstdc++, libstdc++ has two layouts of std::string, and Linux has glibc and musl.
 * Not compiled with the Microsoft C++ ABI, where the toolset and the runtime library say it all.
 * @author Caleb Buahin <caleb.buahin@gmail.com>
 * @date 2026
 * @copyright Copyright (c) 2026 Caleb Buahin
 * @license Apache-2.0
 */
#include <cstdlib>

#define OPENSWMM_PROBE_TEXT_(x) #x
#define OPENSWMM_PROBE_TEXT(x) OPENSWMM_PROBE_TEXT_(x)

#if defined(_LIBCPP_VERSION) && defined(_LIBCPP_ABI_VERSION)
#define OPENSWMM_PROBE_CXX_LIBRARY "libc++" OPENSWMM_PROBE_TEXT(_LIBCPP_ABI_VERSION)
#elif defined(__GLIBCXX__) && _GLIBCXX_USE_CXX11_ABI
#define OPENSWMM_PROBE_CXX_LIBRARY "libstdc++.cxx11"
#elif defined(__GLIBCXX__)
#define OPENSWMM_PROBE_CXX_LIBRARY "libstdc++.precxx11"
#else
#define OPENSWMM_PROBE_CXX_LIBRARY ""
#endif

#if defined(__GLIBC__)
#define OPENSWMM_PROBE_C_LIBRARY "glibc"
#else
#define OPENSWMM_PROBE_C_LIBRARY ""
#endif

// External linkage keeps both texts in the object file although nothing refers to them.
extern const char openswmm_probe_cxx_library[];
extern const char openswmm_probe_c_library[];
const char openswmm_probe_cxx_library[] =
    "OPENSWMM-PROBE:cxx-library[" OPENSWMM_PROBE_CXX_LIBRARY "]";
const char openswmm_probe_c_library[] = "OPENSWMM-PROBE:c-library[" OPENSWMM_PROBE_C_LIBRARY "]";
