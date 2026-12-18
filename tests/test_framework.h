#pragma once
// Tiny dependency-free unit test harness.
#include <cmath>
#include <cstdio>
#include <functional>
#include <string>
#include <vector>

namespace srtest {

struct TestCase {
    std::string name;
    std::function<void()> fn;
};

inline std::vector<TestCase>& Registry() {
    static std::vector<TestCase> r;
    return r;
}

inline int& Failures() {
    static int f = 0;
    return f;
}

struct Registrar {
    Registrar(const char* name, std::function<void()> fn) { Registry().push_back({name, std::move(fn)}); }
};

inline void ReportFailure(const char* file, int line, const std::string& msg) {
    ++Failures();
    std::printf("  [FAIL] %s:%d: %s\n", file, line, msg.c_str());
}

}  // namespace srtest

#define TEST_CASE(name)                                                                     \
    static void name();                                                                     \
    static ::srtest::Registrar reg_##name(#name, name);                                     \
    static void name()

#define CHECK(cond)                                                                         \
    do {                                                                                    \
        if (!(cond)) ::srtest::ReportFailure(__FILE__, __LINE__, "CHECK(" #cond ")");       \
    } while (0)

#define CHECK_EQ(a, b)                                                                      \
    do {                                                                                    \
        auto _a = (a);                                                                      \
        auto _b = (b);                                                                      \
        if (!(_a == _b)) {                                                                  \
            ::srtest::ReportFailure(__FILE__, __LINE__,                                     \
                                    std::string("CHECK_EQ(" #a ", " #b ")"));               \
        }                                                                                   \
    } while (0)

#define CHECK_NEAR(a, b, eps)                                                               \
    do {                                                                                    \
        const double _a = static_cast<double>(a);                                           \
        const double _b = static_cast<double>(b);                                           \
        if (std::fabs(_a - _b) > (eps)) {                                                   \
            ::srtest::ReportFailure(__FILE__, __LINE__,                                     \
                                    "CHECK_NEAR(" #a ", " #b "): " + std::to_string(_a) +   \
                                        " vs " + std::to_string(_b));                       \
        }                                                                                   \
    } while (0)
