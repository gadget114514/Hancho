#pragma once

#include <cstddef>
#include <string>

namespace pc {

inline constexpr size_t kDefaultOutputDigestBudget = 8192;

struct OutputDigestOptions {
    size_t budgetBytes = kDefaultOutputDigestBudget;
    int errorContextLines = 2;
    int tailLines = 20;
    std::string hintCommand;  // e.g. "hancho-cli logs --id 12 --lines A-B"
};

struct OutputDigestResult {
    std::string text;
    size_t totalLines = 0;
    size_t totalBytes = 0;
    size_t budgetBytes = kDefaultOutputDigestBudget;
    size_t errorMatchCount = 0;
    size_t warningCount = 0;
    size_t uniqueWarningCount = 0;
    size_t passCount = 0;
    size_t failCount = 0;
    bool truncated = false;
};

// Produce a deterministic, rule-based digest of a job log within opts.budgetBytes.
// Intended ONLY for supervisor / advisor LLMs; never for human UI views or stored logs.
OutputDigestResult BuildOutputDigest(const std::string& logText,
                                     const OutputDigestOptions& opts = OutputDigestOptions{});

struct LineRange {
    size_t startLine = 1;  // 1-based inclusive
    size_t endLine = 0;    // 1-based inclusive; 0 means end of log
};

// Parse a 1-based inclusive line range: "A-B", "A", "A-", or "-B".
bool ParseLineRange(const std::string& spec, LineRange& outRange, std::string& outError);

// Extract 1-based inclusive lines [startLine, endLine] prefixed with "L<n>: ".
std::string ExtractLineRange(const std::string& logText,
                             const LineRange& range,
                             size_t* outTotalLines = nullptr);

} // namespace pc
