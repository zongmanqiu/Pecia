// test_assert.h - minimal assertion harness for Pecia unit tests.
// No external framework: a failing CHECK prints the file:line and the
// expression, increments the failure counter, and the test main() returns
// non-zero. Kept deliberately tiny so the test target builds in seconds.
#pragma once

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <iterator>
#include <string>
#include <type_traits>

namespace test {
inline int &failCount() { static int n = 0; return n; }
inline int &checkCount() { static int n = 0; return n; }

// Format one failed CHECK_EQ operand. The old implementation cast everything
// to long long, which silently truncated floats (42.5f printed as "42").
// Floating-point operands now keep their fractional part as a double.
template <typename T>
inline void appendValue(std::string &out, T v) {
    if constexpr (std::is_floating_point_v<T>) {
        char buf[64];
        std::snprintf(buf, sizeof(buf), "%.17g", static_cast<double>(v));
        out += buf;
    } else if constexpr (std::is_convertible_v<const T &, std::string>) {
        out += static_cast<std::string>(v);
    } else {
        out += std::to_string((long long)v);
    }
}

// Keep C arrays intact when formatting so CHECK_EQ prints their contents
// instead of a pointer address. char arrays are printed as strings.
template <typename T, size_t N>
inline void appendValue(std::string &out, const T (&v)[N]) {
    if constexpr (std::is_same_v<std::remove_cv_t<T>, char>) {
        out += std::string(v);
    } else {
        out += "[";
        for (size_t i = 0; i < N; ++i) {
            if (i) out += ", ";
            appendValue(out, v[i]);
        }
        out += "]";
    }
}

// Compare C arrays by element content, not by decayed pointer identity.
template <typename A, typename B>
inline bool eqValues(const A &a, const B &b) {
    if constexpr (std::is_array_v<A> && std::is_array_v<B>) {
        return std::extent_v<A> == std::extent_v<B> &&
               std::equal(std::begin(a), std::end(a), std::begin(b));
    } else {
        return a == b;
    }
}
}

#define CHECK(cond)                                                            \
    do {                                                                       \
        ++test::checkCount();                                                  \
        if (!(cond)) {                                                         \
            ++test::failCount();                                               \
            std::fprintf(stderr, "FAIL %s:%d: %s\n",                           \
                         __FILE__, __LINE__, #cond);                           \
            std::fflush(stderr);                                               \
            std::abort();                                                      \
        }                                                                      \
    } while (0)

#define CHECK_EQ(a, b)                                                         \
    do {                                                                       \
        ++test::checkCount();                                                  \
        const auto &va = (a);                                                  \
        const auto &vb = (b);                                                  \
        if (!test::eqValues(va, vb)) {                                         \
            ++test::failCount();                                               \
            std::string sa, sb;                                                \
            test::appendValue(sa, va);                                         \
            test::appendValue(sb, vb);                                         \
            std::fprintf(stderr, "FAIL %s:%d: %s == %s  (%s vs %s)\n",          \
                         __FILE__, __LINE__, #a, #b,                           \
                         sa.c_str(), sb.c_str());                              \
            std::fflush(stderr);                                               \
            std::abort();                                                      \
        }                                                                      \
    } while (0)

#define TEST_MAIN()                                                            \
    int main() {                                                               \
        int fails = test::failCount();                                         \
        std::fprintf(stderr, "%d checks, %d failures\n",                       \
                     test::checkCount(), fails);                               \
        return fails ? 1 : 0;                                                  \
    }
