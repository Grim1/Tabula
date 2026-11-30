#pragma once
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <winsock2.h>
#include <windows.h>
#include <wrl/client.h>

#include <cstdio>
#include <cstdint>
#include <string>

using Microsoft::WRL::ComPtr;

#define LOG(...)                         \
    do {                                 \
        std::fprintf(stderr, __VA_ARGS__); \
        std::fputc('\n', stderr);        \
    } while (0)

// Log and return false from the enclosing function when an HRESULT fails.
#define HR_CHECK(expr)                                                         \
    do {                                                                       \
        HRESULT hr_ = (expr);                                                  \
        if (FAILED(hr_)) {                                                     \
            LOG("%s:%d %s failed: 0x%08lX", __FILE__, __LINE__, #expr, hr_);   \
            return false;                                                      \
        }                                                                      \
    } while (0)

inline int64_t nowUs() {
    static LARGE_INTEGER f = [] { LARGE_INTEGER x; QueryPerformanceFrequency(&x); return x; }();
    LARGE_INTEGER c;
    QueryPerformanceCounter(&c);
    return (int64_t)(c.QuadPart * 1000000 / f.QuadPart);
}
