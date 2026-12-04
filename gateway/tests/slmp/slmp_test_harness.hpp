#pragma once

// Minimal, dependency-free test harness for the standalone SLMP module build.
//
// A renamed copy of tests/fins/fins_test_harness.hpp (same macros, same semantics), kept separate
// so the SLMP module does not depend on the FINS module.
//
// The main project's tests use GoogleTest, which is fetched from github.com (FetchContent). The
// SLMP tests must build and run where that is impossible, so they use this header instead: a
// registry of test cases, non-fatal CHECKs, fatal REQUIREs and a main() that runs every case (or
// those whose name contains argv[1]) and returns non-zero if any failed. It is intentionally tiny
// and is not meant to replace GoogleTest elsewhere in the repository.
//
// Every assertion macro expands to exactly one function call (the macros only capture the
// expression text, file and line), so assertions add no control flow to the test bodies.

#include <cstdlib>
#include <exception>
#include <iostream>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace ieg::slmp::testing {

using TestFunction = void (*)();

struct TestCase
{
    std::string_view name;
    TestFunction body{};
};

inline std::vector<TestCase>& registry()
{
    static std::vector<TestCase> tests;
    return tests;
}

inline int& current_failures()
{
    static int failures = 0;
    return failures;
}

// Registers a test case during static initialization. Cannot throw: an allocation failure this
// early is unrecoverable, so it aborts instead.
struct Registrar
{
    Registrar(std::string_view name, TestFunction body) noexcept
    {
        try {
            registry().push_back(TestCase{.name = name, .body = body});
        } catch (...) {
            std::abort();
        }
    }
};

// Thrown by REQUIRE to abort the current test case only.
struct RequireFailed
{
};

inline void report_failure(std::string_view file, int line, std::string_view message)
{
    std::cerr << "    " << file << ':' << line << ": FAILED: " << message << '\n';
    ++current_failures();
}

// Prints integral types (including std::uint8_t) as numbers.
template <typename T>
std::string printable(const T& value)
{
    std::ostringstream out;
    out << +value;
    return out.str();
}

inline void check(bool condition, std::string_view expression, std::string_view file, int line)
{
    if (!condition) {
        report_failure(file, line, expression);
    }
}

inline void require(bool condition, std::string_view expression, std::string_view file, int line)
{
    if (!condition) {
        report_failure(file, line, expression);
        throw RequireFailed{};
    }
}

// Equality with both values in the message (arithmetic types).
template <typename A, typename B>
void check_eq(const A& a, const B& b, std::string_view expr_a, std::string_view expr_b,
              std::string_view file, int line)
{
    if (!(a == b)) {
        std::string message{expr_a};
        message += " == ";
        message += expr_b;
        message += " (" + printable(a) + " vs " + printable(b) + ")";
        report_failure(file, line, message);
    }
}

// Equality for types that are not printable with unary + (containers, enums, structs).
template <typename A, typename B>
void check_same(const A& a, const B& b, std::string_view expression, std::string_view file,
                int line)
{
    if (!(a == b)) {
        report_failure(file, line, expression);
    }
}

inline int run_all(int argc, char** argv)
{
    const std::vector<std::string_view> args(argv, argv + argc);
    const std::string_view filter = args.size() > 1 ? args[1] : std::string_view{};
    int passed = 0;
    int failed = 0;
    for (const auto& test : registry()) {
        if (!filter.empty() && test.name.find(filter) == std::string_view::npos) {
            continue;
        }
        current_failures() = 0;
        std::cout << "[ RUN      ] " << test.name << '\n' << std::flush;
        try {
            test.body();
        } catch (const RequireFailed&) {
            std::cerr << "    (test case aborted by REQUIRE)\n";
        } catch (const std::exception& error) {
            report_failure(__FILE__, __LINE__,
                           std::string{"unexpected exception: "} + error.what());
        } catch (...) {
            report_failure(__FILE__, __LINE__, "unexpected non-standard exception");
        }
        if (current_failures() == 0) {
            ++passed;
            std::cout << "[       OK ] " << test.name << '\n' << std::flush;
        } else {
            ++failed;
            std::cout << "[  FAILED  ] " << test.name << '\n' << std::flush;
        }
    }
    std::cout << '\n'
              << passed << " passed, " << failed << " failed, " << passed + failed << " total"
              << '\n'
              << std::flush;
    if (passed + failed == 0) {
        std::cerr << "no test matched the filter\n";
        return 1;
    }
    return failed == 0 ? 0 : 1;
}

} // namespace ieg::slmp::testing

// Function-like macros are unavoidable here: they capture the expression text, __FILE__ and
// __LINE__ and define uniquely named test functions (as GoogleTest's macros do).
// NOLINTBEGIN(cppcoreguidelines-macro-usage)

#define SLMP_CONCAT_INNER(a, b) a##b
#define SLMP_CONCAT(a, b) SLMP_CONCAT_INNER(a, b)
#define SLMP_TEST_FUNCTION(suite, name)                                                            \
    SLMP_CONCAT(slmp_test_, SLMP_CONCAT(suite, SLMP_CONCAT(_, name)))

// Defines and registers a test case: SLMP_TEST(SlmpFrame, EncodesFixtureA) { ... }
#define SLMP_TEST(suite, name)                                                                     \
    static void SLMP_TEST_FUNCTION(suite, name)();                                                 \
    static const ::ieg::slmp::testing::Registrar SLMP_CONCAT(                                      \
        SLMP_TEST_FUNCTION(suite, name), _registrar){#suite "." #name,                             \
                                                     &SLMP_TEST_FUNCTION(suite, name)};            \
    static void SLMP_TEST_FUNCTION(suite, name)()

// Non-fatal: records the failure and continues the test case.
#define CHECK(condition) ::ieg::slmp::testing::check((condition), #condition, __FILE__, __LINE__)

#define CHECK_EQ(a, b) ::ieg::slmp::testing::check_eq((a), (b), #a, #b, __FILE__, __LINE__)

#define CHECK_SAME(a, b)                                                                           \
    ::ieg::slmp::testing::check_same((a), (b), #a " == " #b, __FILE__, __LINE__)

// Fatal: records the failure and aborts the current test case.
#define REQUIRE(condition)                                                                         \
    ::ieg::slmp::testing::require((condition), #condition, __FILE__, __LINE__)

#define SLMP_TEST_MAIN()                                                                           \
    int main(int argc, char** argv)                                                                \
    {                                                                                              \
        return ::ieg::slmp::testing::run_all(argc, argv);                                          \
    }

// NOLINTEND(cppcoreguidelines-macro-usage)
