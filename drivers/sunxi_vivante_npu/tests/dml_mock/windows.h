/* SPDX-License-Identifier: GPL-2.0-or-later */
// Only the method signatures and fields read by directml.cpp. No ABI claims.
#pragma once
#if defined(_WIN32) || !defined(VIP_OFFLINE_TEST)
#error Host-only DML mock
#endif
#include <cstdint>
#include <cstddef>
using HRESULT = int32_t;
using UINT = uint32_t;
using UINT64 = uint64_t;
using SIZE_T = size_t;
constexpr HRESULT S_OK = 0, E_INVALIDARG = -1, E_OUTOFMEMORY = -2, DXGI_ERROR_UNSUPPORTED = -3, E_FAIL = -4;
#define FAILED(x) ((x) < 0)
#define SUCCEEDED(x) ((x) >= 0)
#define IID_PPV_ARGS(p) p
struct GUID { uint32_t a; uint16_t b, c; uint8_t d[8]; };
