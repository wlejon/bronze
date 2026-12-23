#pragma once

// Each failed check of a doctest binary as a line of JSON too, beside doctest's
// own report (brass/verify/counterexample_line.hpp). Included once, by the file
// that has doctest's main.

#include <string>

#include <brass/verify/counterexample_line.hpp>
#include <doctest/doctest.h>

namespace bronze::check {

struct CounterexampleLines : doctest::IReporter {
    const doctest::TestCaseData* test = nullptr;

    explicit CounterexampleLines(const doctest::ContextOptions&) {}

    void test_case_start(const doctest::TestCaseData& t) override { test = &t; }
    void test_case_reenter(const doctest::TestCaseData& t) override { test = &t; }
    void test_case_exception(const doctest::TestCaseException& e) override {
        brass::verify::print_counterexample_line({"exception", e.error_string.c_str(), test ? test->m_name : "",
                                                  test ? test->m_file.c_str() : "",
                                                  test ? static_cast<int>(test->m_line) : 0});
    }
    void log_assert(const doctest::AssertData& a) override {
        if (!a.m_failed || (a.m_at & doctest::assertType::is_warn)) return;
        std::string what = std::string(doctest::assertString(a.m_at)) + "(" + a.m_expr + ")";
        if (a.m_threw) {
            what += std::string(" threw ") + a.m_exception.c_str();
        } else if (a.m_decomp.size() > 0) {
            what += std::string(", with ") + a.m_decomp.c_str();
        }
        brass::verify::print_counterexample_line(
            {"check-failure", what, test ? test->m_name : "", a.m_file, a.m_line});
    }
    void log_message(const doctest::MessageData& m) override {
        if (m.m_severity & doctest::assertType::is_warn) return;
        brass::verify::print_counterexample_line(
            {"check-failure", m.m_string.c_str(), test ? test->m_name : "", m.m_file, m.m_line});
    }

    void report_query(const doctest::QueryData&) override {}
    void test_run_start() override {}
    void test_run_end(const doctest::TestRunStats&) override {}
    void test_case_end(const doctest::CurrentTestCaseStats&) override {}
    void subcase_start(const doctest::SubcaseSignature&) override {}
    void subcase_end() override {}
    void test_case_skipped(const doctest::TestCaseData&) override {}
};

} // namespace bronze::check

DOCTEST_REGISTER_LISTENER("counterexample-lines", 1, bronze::check::CounterexampleLines);
