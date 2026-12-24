// SPDX-License-Identifier: MIT
// A deliberately tiny test harness.
//
// Crucible already fetches three dependencies; a test framework would be a
// fourth, for something that fits in fifty lines. Tests self-register, report
// every failure in a case rather than stopping at the first, and the binary
// exits non-zero if anything failed, which is all CTest needs.
#pragma once

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <functional>
#include <iostream>
#include <sstream>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

namespace harness {

/// What a case needs to run at all.
enum class Needs {
    Nothing,
    Model,          ///< the GGUF CRUCIBLE_TEST_MODEL names, and a runtime to load it with
    KnowingModel,   ///< and one that can answer a question: not CI's, which tells stories
};

struct TestCase {
    std::string           name;
    std::function<void()> body;
    Needs                 needs = Needs::Nothing;
};

inline std::vector<TestCase>& registry() {
    static std::vector<TestCase> cases;
    return cases;
}

inline int& failure_count() {
    static int failures = 0;
    return failures;
}

/// The case running now, for a crash report to name. A crash takes the process
/// with it before the harness can say anything, so the name has to be
/// somewhere a handler can read it.
inline std::string& current_test() {
    static std::string name;
    return name;
}

struct Registrar {
    Registrar(const char* name, std::function<void()> body, Needs needs = Needs::Nothing) {
        registry().push_back({name, std::move(body), needs});
    }
};

/// The GGUF a case that needs a model loads: a small one, named in
/// CRUCIBLE_TEST_MODEL. Empty when none is.
inline std::string test_model() {
    const char* named = std::getenv("CRUCIBLE_TEST_MODEL");
    return named == nullptr || *named == '\0' ? std::string() : std::filesystem::absolute(named).string();
}

/// Whether what a case needs is here.
inline bool has(Needs needs) {
    if (needs == Needs::Nothing) {
        return true;
    }
    const std::string model = test_model();
    std::error_code   ec;
    return !model.empty()
           && (needs == Needs::Model || std::filesystem::file_size(model, ec) >= std::uintmax_t{100} * 1000 * 1000);
}

/// A failure as GitHub Actions' own error command, for a run there.
///
/// The log of a CI run can only be read signed in; the annotations a run
/// leaves on its commit can be read by anyone. Written this way a failure
/// is one of those, naming the case, the file and line, and what was wrong.
inline void annotate(const char* file, int line, const std::string& message) {
    const auto escape = [](const std::string& text, bool property) {
        std::string out;
        for (const char c : text) {
            if (c == '%') out += "%25";
            else if (c == '\r') out += "%0D";
            else if (c == '\n') out += "%0A";
            else if (property && c == ':') out += "%3A";
            else if (property && c == ',') out += "%2C";
            else out += c;
        }
        return out;
    };
    // From the checkout down, which is how GitHub names a file.
    std::string path = file;
    for (const char* tests : {"/tests/", "\\tests\\"}) {
        if (const std::size_t at = path.rfind(tests); at != std::string::npos) {
            path = "tests/" + path.substr(at + 7);
            break;
        }
    }
    std::cout << "::error file=" << escape(path, true) << ",line=" << line
              << ",title=" << escape(current_test(), true) << "::" << escape(message, false) << std::endl;
}

inline void report_failure(const char* file, int line, const std::string& message) {
    ++failure_count();
    // Flushed for the same reason the case names are: a failed check is often
    // the step before a crash, and a line still in the buffer dies with it.
    std::cout << "    FAIL " << file << ":" << line << "  " << message << std::endl;
    if (const char* actions = std::getenv("GITHUB_ACTIONS"); actions != nullptr && std::string(actions) == "true") {
        annotate(file, line, message);
    }
}

/// Every case, or only those named in `only`, where "--models" is every one
/// that needs a model: CI runs those on their own, once a runtime is in place
/// to load one with. A name no case has is a failure, so that a case renamed
/// is not quietly skipped, and so is asking for the cases that need a model
/// with none named.
inline int run_all(std::vector<std::string> only = {}) {
    int failed_cases = 0;
    int skipped      = 0;
    if (const auto all = std::find(only.begin(), only.end(), "--models"); all != only.end()) {
        only.erase(all);
        for (const TestCase& test : registry()) {
            if (test.needs != Needs::Nothing) {
                only.push_back(test.name);
            }
        }
        if (test_model().empty()) {
            std::cout << "  CRUCIBLE_TEST_MODEL names no model" << std::endl;
            ++failed_cases;
        }
    }
    for (const std::string& name : only) {
        if (std::none_of(registry().begin(), registry().end(),
                         [&name](const TestCase& test) { return test.name == name; })) {
            std::cout << "  no case is called " << name << std::endl;
            ++failed_cases;
        }
    }
    // How long each case took, for the slowest list at the end: a suite that
    // took half a minute on every machine took twenty on the Mac runner, for
    // a release and a half before anybody could say which cases did it.
    std::vector<std::pair<double, std::string>> took;
    for (const TestCase& test : registry()) {
        if (!only.empty() && std::find(only.begin(), only.end(), test.name) == only.end()) {
            continue;
        }
        if (!has(test.needs)) {
            ++skipped;
            continue;
        }
        const int before = failure_count();
        const auto began = std::chrono::steady_clock::now();
        current_test() = test.name;
        // Flushed, not just ended. When a case crashes, whatever names are still
        // in the buffer die with the process, and the log then stops up to a
        // page of names before the one that did it.
        std::cout << "  " << test.name << std::endl;
        try {
            test.body();
        } catch (const std::exception& e) {
            report_failure("<exception>", 0, std::string("threw: ") + e.what());
        } catch (...) {
            report_failure("<exception>", 0, "threw a non-std exception");
        }
        if (failure_count() > before) {
            ++failed_cases;
        }
        took.emplace_back(std::chrono::duration<double>(std::chrono::steady_clock::now() - began).count(), test.name);
    }

    std::sort(took.begin(), took.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
    double total = 0.0;
    for (const auto& one : took) {
        total += one.first;
    }
    std::cout << "\nslowest of " << took.size() << " cases, " << static_cast<long>(total) << " s in all:\n";
    for (std::size_t i = 0; i < took.size() && i < 15; ++i) {
        char seconds[32];
        std::snprintf(seconds, sizeof seconds, "%8.2f s  ", took[i].first);
        std::cout << seconds << took[i].second << "\n";
    }

    std::cout << "\n";
    if (skipped > 0) {
        std::cout << skipped << " skipped, for a model CRUCIBLE_TEST_MODEL does not name\n";
    }
    std::cout << took.size() << " cases, " << failed_cases << " failed, "
              << failure_count() << " assertions failed\n";
    return failed_cases == 0 ? 0 : 1;
}

}  // namespace harness

#define TEST(name)                                                            \
    static void name();                                                       \
    static const harness::Registrar registrar_##name(#name, name);            \
    static void name()

/// A case that loads a model, harness::test_model(). Skipped, and counted,
/// where none is named.
#define MODEL_TEST(name)                                                      \
    static void name();                                                       \
    static const harness::Registrar registrar_##name(#name, name, harness::Needs::Model); \
    static void name()

/// One whose model has to know the answer.
#define KNOWING_MODEL_TEST(name)                                              \
    static void name();                                                       \
    static const harness::Registrar registrar_##name(#name, name, harness::Needs::KnowingModel); \
    static void name()

/// Compare with operator==, printing both sides when they differ.
#define CHECK_EQ(actual, expected)                                            \
    do {                                                                      \
        const auto& a_ = (actual);                                            \
        const auto& e_ = (expected);                                          \
        if (!(a_ == e_)) {                                                    \
            std::ostringstream os_;                                           \
            os_ << #actual " == " #expected "\n"                              \
                << "         got: " << a_ << "\n"                             \
                << "    expected: " << e_;                                    \
            harness::report_failure(__FILE__, __LINE__, os_.str());           \
        }                                                                     \
    } while (false)

#define CHECK(condition)                                                      \
    do {                                                                      \
        if (!(condition)) {                                                   \
            harness::report_failure(__FILE__, __LINE__, #condition);          \
        }                                                                     \
    } while (false)
