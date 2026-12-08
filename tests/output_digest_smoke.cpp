#include "output_digest.h"

#include <cassert>
#include <iostream>
#include <sstream>
#include <string>

namespace {

int g_failed = 0;

void Check(bool cond, const char* expr, const std::string& detail = "") {
    if (!cond) {
        std::cerr << "[FAIL] " << expr;
        if (!detail.empty()) std::cerr << " (" << detail << ")";
        std::cerr << "\n";
        ++g_failed;
    }
}

void TestMsvcBuildLog() {
    std::ostringstream oss;
    oss << "MSBuild version 17.9.8+b34f75857 for .NET Framework\n";
    for (int i = 1; i <= 40; ++i) {
        oss << "  Compiling module_" << i << ".cpp\n";
    }
    for (int i = 0; i < 15; ++i) {
        oss << "  src\\util.cpp(42): warning C4100: 'unused': unreferenced formal parameter\n";
    }
    oss << "  ctx-before-2\n";
    oss << "  ctx-before-1\n";
    oss << "  src\\main.cpp(128): error C2065: 'foo': undeclared identifier\n";
    oss << "  ctx-after-1\n";
    oss << "  ctx-after-2\n";
    for (int i = 1; i <= 30; ++i) {
        oss << "  Linking object_" << i << ".obj\n";
    }
    oss << "  main.obj : error LNK2019: unresolved external symbol \"void __cdecl bar(void)\" referenced in function main\n";
    oss << "  build\\app.exe : fatal error LNK1120: 1 unresolved externals\n";
    for (int i = 1; i <= 25; ++i) {
        oss << "  post-step line " << i << "\n";
    }
    oss << "Build FAILED.\n";
    oss << "    15 Warning(s)\n";
    oss << "    2 Error(s)\n";

    const std::string log = oss.str();
    pc::OutputDigestOptions opts;
    opts.budgetBytes = 8192;
    opts.hintCommand = "hancho-cli logs --id 7 --lines A-B";

    auto d = pc::BuildOutputDigest(log, opts);
    Check(d.text.size() <= opts.budgetBytes, "MSVC digest respects 8KB budget");
    Check(d.text.find("[output digest:") != std::string::npos, "MSVC digest has header");
    Check(d.text.find("hancho-cli logs --id 7 --lines A-B") != std::string::npos, "MSVC digest has hint");
    Check(d.text.find("error C2065") != std::string::npos, "MSVC digest keeps C2065");
    Check(d.text.find("ctx-before-2") != std::string::npos, "MSVC digest keeps 2 lines before error");
    Check(d.text.find("ctx-after-2") != std::string::npos, "MSVC digest keeps 2 lines after error");
    Check(d.text.find("L59:") != std::string::npos, "MSVC digest prefixes error with line number");
    Check(d.text.find("LNK2019") != std::string::npos, "MSVC digest keeps LNK2019");
    Check(d.text.find("LNK1120") != std::string::npos, "MSVC digest keeps LNK1120");
    Check(d.text.find("(x15)") != std::string::npos, "MSVC digest collapses 15 repeated warnings");
    Check(d.text.find("Build FAILED.") != std::string::npos, "MSVC digest keeps tail");
    Check(d.warningCount == 15, "MSVC warningCount == 15");
    Check(d.uniqueWarningCount == 1, "MSVC uniqueWarningCount == 1");
}

void TestCtestLog() {
    std::ostringstream oss;
    oss << "Test project D:/wsgit/Hancho/build\n";
    for (int i = 1; i <= 50; ++i) {
        oss << "  [PASS] test_case_" << i << " (0.01 sec)\n";
    }
    oss << "  before_fail_2\n";
    oss << "  before_fail_1\n";
    oss << "  [FAIL] test_case_51: expected 42 got 0\n";
    oss << "  after_fail_1\n";
    oss << "  [FAIL] test_case_52: timeout\n";
    oss << "\n";
    oss << "96% tests passed, 2 tests failed out of 52\n";
    oss << "The following tests FAILED:\n";
    oss << "\t 51 - test_case_51 (Failed)\n";
    oss << "\t 52 - test_case_52 (Timeout)\n";

    const std::string log = oss.str();
    pc::OutputDigestOptions opts;
    opts.budgetBytes = 4096;
    auto d = pc::BuildOutputDigest(log, opts);

    Check(d.text.size() <= opts.budgetBytes, "ctest digest respects budget");
    Check(d.passCount == 50, "ctest passCount == 50");
    Check(d.failCount == 2, "ctest failCount == 2");
    Check(d.text.find("50 [PASS], 2 [FAIL]") != std::string::npos, "ctest digest has PASS/FAIL counts");
    Check(d.text.find("96% tests passed, 2 tests failed out of 52") != std::string::npos, "ctest digest keeps summary");
    Check(d.text.find("test_case_51") != std::string::npos, "ctest digest keeps failed test");
    Check(d.text.find("before_fail_2") != std::string::npos, "ctest digest keeps context");
}

void TestPythonTracebackLog() {
    std::ostringstream oss;
    for (int i = 1; i <= 100; ++i) {
        oss << "INFO step " << i << ": processing item\n";
    }
    oss << "pre-tb-2\n";
    oss << "pre-tb-1\n";
    oss << "Traceback (most recent call last):\n";
    oss << "  File \"runner.py\", line 88, in main\n";
    oss << "    parse_config(raw)\n";
    oss << "  File \"config.py\", line 14, in parse_config\n";
    oss << "    return int(raw)\n";
    oss << "  File \"deep.py\", line 9, in convert\n";
    oss << "    raise ValueError('bad')\n";
    oss << "ValueError: invalid literal for int() with base 10: 'abc'\n";
    oss << "  post-val-1\n";
    oss << "  post-val-2\n";
    oss << "  post-val-3\n";
    oss << "CustomException: aborting run\n";
    for (int i = 1; i <= 25; ++i) {
        oss << "cleanup line " << i << "\n";
    }

    const std::string log = oss.str();
    pc::OutputDigestOptions opts;
    opts.budgetBytes = 4096;
    auto d = pc::BuildOutputDigest(log, opts);

    Check(d.text.size() <= opts.budgetBytes, "Python digest respects budget");
    Check(d.text.find("Traceback (most recent call last):") != std::string::npos, "Python digest keeps Traceback");
    Check(d.text.find("pre-tb-2") != std::string::npos, "Python digest keeps 2 lines before Traceback");
    Check(d.text.find("ValueError: invalid literal") != std::string::npos, "Python digest keeps ValueError");
    Check(d.text.find("CustomException: aborting run") != std::string::npos, "Python digest keeps Exception");
    Check(d.text.find("cleanup line 25") != std::string::npos, "Python digest keeps tail");
}

void TestHugeLogStrictBudget() {
    std::ostringstream oss;
    for (int i = 1; i <= 1500; ++i) {
        if (i % 10 == 0) {
            oss << "src/file_" << i << ".cpp(" << i << "): error C2001: synthetic error number " << i << "\n";
        } else if (i % 3 == 0) {
            oss << "src/warn.cpp(1): warning C4996: deprecated call\n";
        } else {
            oss << "normal build output line " << i << " with some padding text to grow byte size\n";
        }
    }
    oss << "final_sentinel_line\n";
    const std::string log = oss.str();
    Check(log.size() > 65536, "Huge log is > 64KB");

    for (size_t budget : {size_t(8192), size_t(2048), size_t(512)}) {
        pc::OutputDigestOptions opts;
        opts.budgetBytes = budget;
        auto d = pc::BuildOutputDigest(log, opts);
        Check(d.text.size() <= budget, "Huge log strictly respects budget",
              "got " + std::to_string(d.text.size()) + " > " + std::to_string(budget));
        Check(d.truncated, "Huge log marks truncated=true");
        if (budget >= 2048) {
            Check(d.text.find("final_sentinel_line") != std::string::npos, "Huge log keeps final line");
        }
    }
}

void TestLineRange() {
    pc::LineRange r;
    std::string err;
    Check(pc::ParseLineRange("10-20", r, err) && r.startLine == 10 && r.endLine == 20, "ParseLineRange 10-20");
    Check(pc::ParseLineRange("5", r, err) && r.startLine == 5 && r.endLine == 5, "ParseLineRange 5");
    Check(pc::ParseLineRange("10-", r, err) && r.startLine == 10 && r.endLine == 0, "ParseLineRange 10-");
    Check(pc::ParseLineRange("-5", r, err) && r.startLine == 1 && r.endLine == 5, "ParseLineRange -5");
    Check(!pc::ParseLineRange("", r, err), "ParseLineRange rejects empty");
    Check(!pc::ParseLineRange("0-5", r, err), "ParseLineRange rejects 0-5");
    Check(!pc::ParseLineRange("10-5", r, err), "ParseLineRange rejects 10-5");
    Check(!pc::ParseLineRange("abc", r, err), "ParseLineRange rejects abc");

    const std::string sample = "alpha\nbeta\ngamma\ndelta\nepsilon\n";
    size_t total = 0;
    Check(pc::ParseLineRange("2-4", r, err), "Parse 2-4");
    std::string slice = pc::ExtractLineRange(sample, r, &total);
    Check(total == 5, "ExtractLineRange total == 5");
    Check(slice == "L2: beta\nL3: gamma\nL4: delta\n", "ExtractLineRange 2-4 exact output", slice);
}

} // namespace

int main() {
    TestMsvcBuildLog();
    TestCtestLog();
    TestPythonTracebackLog();
    TestHugeLogStrictBudget();
    TestLineRange();

    if (g_failed != 0) {
        std::cerr << "output_digest_smoke FAILED (" << g_failed << " checks failed)\n";
        return 1;
    }
    std::cout << "output_digest_smoke PASSED\n";
    return 0;
}
