#pragma once

#include <cmath>
#include <cstdio>

extern int g_failures;

#define CHECK(cond)                                                     \
    do {                                                                \
        if (!(cond)) {                                                  \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            g_failures++;                                               \
        }                                                               \
    } while (0)

// Close to, and says by how much not.
#define CHECK_NEAR(a, b, eps)                                                                                    \
    do {                                                                                                         \
        const double va = double(a), vb = double(b);                                                             \
        if (!(std::fabs(va - vb) <= double(eps))) {                                                              \
            std::printf("FAIL %s:%d: %s = %.6g, not %s = %.6g\n", __FILE__, __LINE__, #a, va, #b, vb);           \
            g_failures++;                                                                                        \
        }                                                                                                        \
    } while (0)

void RunShaderTests();   // shader_tests.cpp
void RunBitstreamTests();  // bitstream_tests.cpp
void RunServerTests();   // axrb_server_tests.cpp; not on Windows
