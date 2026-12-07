// Minimal dependency-free test harness.
#pragma once

#include <cstdio>
#include <functional>
#include <string>
#include <vector>

namespace tf {

struct TestCase {
    const char*           name;
    std::function<void()> fn;
};

inline std::vector<TestCase>& registry() {
    static std::vector<TestCase> r;
    return r;
}
inline int& failures() {
    static int f = 0;
    return f;
}
inline int& checks() {
    static int c = 0;
    return c;
}

struct Registrar {
    Registrar(const char* name, std::function<void()> fn) { registry().push_back({name, std::move(fn)}); }
};

inline int run_all(const char* filter) {
    int failed_tests = 0, ran = 0;
    for (auto& t : registry()) {
        if (filter && std::string(t.name).find(filter) == std::string::npos) continue;
        const int before = failures();
        ++ran;
        try {
            t.fn();
        } catch (const std::exception& e) {
            ++failures();
            std::printf("  exception: %s\n", e.what());
        }
        const bool ok = failures() == before;
        if (!ok) ++failed_tests;
        std::printf("[%s] %s\n", ok ? " OK " : "FAIL", t.name);
    }
    std::printf("\n%d/%d tests passed, %d checks, %d failed checks\n", ran - failed_tests, ran, checks(), failures());
    return failed_tests ? 1 : 0;
}

}  // namespace tf

#define TF_CAT2(a, b) a##b
#define TF_CAT(a, b) TF_CAT2(a, b)
#define TEST(name)                                                         \
    static void TF_CAT(test_fn_, __LINE__)();                              \
    static tf::Registrar TF_CAT(test_reg_, __LINE__)(name, &TF_CAT(test_fn_, __LINE__)); \
    static void TF_CAT(test_fn_, __LINE__)()

#define CHECK(cond)                                                                 \
    do {                                                                            \
        ++tf::checks();                                                             \
        if (!(cond)) {                                                              \
            ++tf::failures();                                                       \
            std::printf("  %s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); \
        }                                                                           \
    } while (0)

#define CHECK_EQ(a, b)                                                                             \
    do {                                                                                           \
        ++tf::checks();                                                                            \
        const auto& va_ = (a);                                                                     \
        const auto& vb_ = (b);                                                                     \
        if (!(va_ == vb_)) {                                                                       \
            ++tf::failures();                                                                      \
            std::printf("  %s:%d: CHECK_EQ failed: %s == %s  (%lld vs %lld)\n", __FILE__, __LINE__, \
                        #a, #b, static_cast<long long>(va_), static_cast<long long>(vb_));         \
        }                                                                                          \
    } while (0)

#define REQUIRE(cond)                                                                 \
    do {                                                                              \
        ++tf::checks();                                                               \
        if (!(cond)) {                                                                \
            ++tf::failures();                                                         \
            std::printf("  %s:%d: REQUIRE failed: %s\n", __FILE__, __LINE__, #cond); \
            return;                                                                   \
        }                                                                             \
    } while (0)
