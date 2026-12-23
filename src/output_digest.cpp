#include "output_digest.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <sstream>
#include <unordered_map>
#include <vector>

namespace pc {

namespace {

constexpr size_t kMaxSingleLineBytes = 400;

std::string ToLowerAscii(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (unsigned char c : s) {
        out.push_back(static_cast<char>(std::tolower(c)));
    }
    return out;
}

std::string TrimWhitespace(const std::string& s) {
    size_t start = 0;
    while (start < s.size() && (s[start] == ' ' || s[start] == '\t' || s[start] == '\r' || s[start] == '\n')) {
        ++start;
    }
    size_t end = s.size();
    while (end > start && (s[end - 1] == ' ' || s[end - 1] == '\t' || s[end - 1] == '\r' || s[end - 1] == '\n')) {
        --end;
    }
    return s.substr(start, end - start);
}

bool IsWordChar(unsigned char c) {
    return std::isalnum(c) != 0 || c == '_';
}

// Find whole word `word` (already lowercase) in `lower`.
bool ContainsWord(const std::string& lower, const char* word, size_t wordLen) {
    size_t pos = 0;
    while ((pos = lower.find(word, pos)) != std::string::npos) {
        bool leftOk = (pos == 0) || !IsWordChar(static_cast<unsigned char>(lower[pos - 1]));
        bool rightOk = (pos + wordLen >= lower.size()) || !IsWordChar(static_cast<unsigned char>(lower[pos + wordLen]));
        if (leftOk && rightOk) return true;
        pos += 1;
    }
    return false;
}

// Check if `lower` contains "0 <word>" (e.g. "0 error(s)", "0 errors", "0 warning(s)").
bool IsZeroCountOf(const std::string& lower, const char* word, size_t wordLen) {
    size_t pos = 0;
    bool sawAny = false;
    while ((pos = lower.find(word, pos)) != std::string::npos) {
        bool leftOk = (pos == 0) || !IsWordChar(static_cast<unsigned char>(lower[pos - 1]));
        size_t endPos = pos + wordLen;
        bool rightOk = (endPos >= lower.size()) ||
                       !IsWordChar(static_cast<unsigned char>(lower[endPos])) ||
                       (lower[endPos] == 's' && (endPos + 1 >= lower.size() || !IsWordChar(static_cast<unsigned char>(lower[endPos + 1]))));
        if (leftOk && rightOk) {
            sawAny = true;
            // Walk back over whitespace to see if preceded by a standalone '0'.
            size_t p = pos;
            while (p > 0 && (lower[p - 1] == ' ' || lower[p - 1] == '\t')) --p;
            bool precededByZero = (p > 0 && lower[p - 1] == '0' &&
                                   (p == 1 || !std::isdigit(static_cast<unsigned char>(lower[p - 2]))));
            bool precededByNo = (p >= 2 && lower[p - 2] == 'n' && lower[p - 1] == 'o' &&
                                 (p == 2 || !IsWordChar(static_cast<unsigned char>(lower[p - 3]))));
            if (!precededByZero && !precededByNo) {
                return false;
            }
        }
        pos += 1;
    }
    return sawAny;
}

// Match "LNK" followed by 1+ digits (e.g. LNK2019, LNK1120).
bool ContainsLnkCode(const std::string& line) {
    size_t pos = 0;
    while ((pos = line.find("LNK", pos)) != std::string::npos) {
        if (pos + 3 < line.size() && std::isdigit(static_cast<unsigned char>(line[pos + 3]))) {
            return true;
        }
        pos += 3;
    }
    return false;
}

// Match "<digits> <keyword>" (e.g. "12 passed", "3 failed", "2 tests failed").
bool ContainsNumberThenKeyword(const std::string& lower, const char* kw, size_t kwLen) {
    size_t pos = 0;
    while ((pos = lower.find(kw, pos)) != std::string::npos) {
        bool leftOk = (pos == 0) || !IsWordChar(static_cast<unsigned char>(lower[pos - 1]));
        bool rightOk = (pos + kwLen >= lower.size()) || !IsWordChar(static_cast<unsigned char>(lower[pos + kwLen]));
        if (leftOk && rightOk) {
            // Look backwards up to 16 chars for a digit (allowing words like "tests ").
            size_t lookStart = (pos > 16) ? (pos - 16) : 0;
            for (size_t i = pos; i > lookStart; --i) {
                if (std::isdigit(static_cast<unsigned char>(lower[i - 1]))) {
                    return true;
                }
            }
        }
        pos += 1;
    }
    return false;
}

bool IsErrorLine(const std::string& line, const std::string& lower) {
    if (line.find("FAILED") != std::string::npos) return true;
    if (line.find("[FAIL]") != std::string::npos) return true;
    if (line.find("Traceback") != std::string::npos) return true;
    if (line.find("Exception") != std::string::npos) return true;
    if (line.find("Error:") != std::string::npos || line.find("Error(") != std::string::npos) return true;
    if (ContainsLnkCode(line)) return true;
    if (ContainsWord(lower, "fatal", 5)) return true;
    if (ContainsWord(lower, "error", 5) || ContainsWord(lower, "errors", 6)) {
        if (!IsZeroCountOf(lower, "error", 5)) return true;
    }
    return false;
}

bool IsCountOnlyLine(const std::string& lower, const char* word, size_t wordLen) {
    std::string t = TrimWhitespace(lower);
    if (t.empty()) return false;
    size_t i = 0;
    while (i < t.size() && std::isdigit(static_cast<unsigned char>(t[i]))) ++i;
    if (i == 0) return false;
    while (i < t.size() && (t[i] == ' ' || t[i] == '\t')) ++i;
    if (t.compare(i, wordLen, word) != 0) return false;
    i += wordLen;
    if (i == t.size()) return true;
    std::string rest = t.substr(i);
    return rest == "s" || rest == "(s)" || rest == "." || rest == "s." || rest == "(s).";
}

bool IsWarningLine(const std::string& lower) {
    if (ContainsWord(lower, "warning", 7) || ContainsWord(lower, "warnings", 8)) {
        if (!IsZeroCountOf(lower, "warning", 7) && !IsCountOnlyLine(lower, "warning", 7)) return true;
    }
    return false;
}

bool IsTestSummaryLine(const std::string& line, const std::string& lower) {
    if (ContainsNumberThenKeyword(lower, "passed", 6)) return true;
    if (ContainsNumberThenKeyword(lower, "failed", 6)) return true;
    if (lower.find("tests passed") != std::string::npos) return true;
    if (lower.find("tests failed") != std::string::npos) return true;
    if (lower.find("tests run:") != std::string::npos) return true;
    if (line.find("The following tests FAILED:") != std::string::npos) return true;
    if (lower.rfind("ran ", 0) == 0 && lower.find(" test") != std::string::npos) return true;
    if (line.find("FAILED (") != std::string::npos) return true;
    if (line.find("PASSED (") != std::string::npos) return true;
    return false;
}

std::string TruncateUtf8Safe(const std::string& s, size_t maxBytes) {
    if (s.size() <= maxBytes) return s;
    size_t n = maxBytes;
    while (n > 0 && (static_cast<unsigned char>(s[n]) & 0xC0) == 0x80) {
        --n;
    }
    return s.substr(0, n);
}

std::string ClipLine(const std::string& line, size_t maxBytes = kMaxSingleLineBytes) {
    if (line.size() <= maxBytes) return line;
    const std::string suffix = " ...[clipped]";
    if (maxBytes <= suffix.size()) return TruncateUtf8Safe(line, maxBytes);
    return TruncateUtf8Safe(line, maxBytes - suffix.size()) + suffix;
}

std::vector<std::string> SplitLines(const std::string& text) {
    std::vector<std::string> lines;
    if (text.empty()) return lines;
    size_t start = 0;
    while (start <= text.size()) {
        size_t nl = text.find('\n', start);
        if (nl == std::string::npos) {
            if (start < text.size()) {
                std::string l = text.substr(start);
                if (!l.empty() && l.back() == '\r') l.pop_back();
                lines.push_back(std::move(l));
            }
            break;
        }
        std::string l = text.substr(start, nl - start);
        if (!l.empty() && l.back() == '\r') l.pop_back();
        lines.push_back(std::move(l));
        start = nl + 1;
        if (start == text.size()) break;
    }
    return lines;
}

std::string FormatNumberedLine(size_t oneBasedLine, const std::string& line) {
    return "L" + std::to_string(oneBasedLine) + ": " + ClipLine(line) + "\n";
}

} // namespace

OutputDigestResult BuildOutputDigest(const std::string& logText, const OutputDigestOptions& opts) {
    OutputDigestResult res;
    res.totalBytes = logText.size();
    res.budgetBytes = opts.budgetBytes > 0 ? opts.budgetBytes : kDefaultOutputDigestBudget;

    std::vector<std::string> lines = SplitLines(logText);
    res.totalLines = lines.size();

    const int contextRadius = std::max(0, opts.errorContextLines);
    const int tailCount = std::max(0, opts.tailLines);

    std::vector<bool> isError(lines.size(), false);
    std::vector<size_t> summaryIndices;

    struct WarningGroup {
        std::string text;
        size_t firstLine = 0; // 1-based
        size_t count = 0;
    };
    std::vector<WarningGroup> warnings;
    std::unordered_map<std::string, size_t> warningIndex;

    for (size_t i = 0; i < lines.size(); ++i) {
        const std::string& line = lines[i];
        const std::string lower = ToLowerAscii(line);

        if (line.find("[PASS]") != std::string::npos) res.passCount++;
        if (line.find("[FAIL]") != std::string::npos) res.failCount++;

        if (IsErrorLine(line, lower)) {
            isError[i] = true;
            res.errorMatchCount++;
        } else if (IsWarningLine(lower)) {
            res.warningCount++;
            std::string key = TrimWhitespace(line);
            if (!key.empty()) {
                auto it = warningIndex.find(key);
                if (it == warningIndex.end()) {
                    warningIndex[key] = warnings.size();
                    warnings.push_back(WarningGroup{std::move(key), i + 1, 1});
                } else {
                    warnings[it->second].count++;
                }
            }
        }

        if (IsTestSummaryLine(line, lower)) {
            summaryIndices.push_back(i);
        }
    }
    res.uniqueWarningCount = warnings.size();

    // 1. Build header.
    std::string hint = opts.hintCommand.empty()
        ? "hancho-cli logs --id <id> --lines A-B"
        : opts.hintCommand;
    std::ostringstream headerOss;
    headerOss << "[output digest: " << res.totalLines << " lines, " << res.totalBytes
              << " bytes | budget " << res.budgetBytes << " bytes | read ranges: "
              << hint << "]\n";
    std::string header = headerOss.str();

    if (header.size() >= res.budgetBytes) {
        res.text = TruncateUtf8Safe(header, res.budgetBytes);
        res.truncated = true;
        return res;
    }

    // 2. Build Test Summary section.
    std::string summarySection;
    if (!summaryIndices.empty() || res.passCount > 0 || res.failCount > 0) {
        std::ostringstream oss;
        oss << "\n--- Test summary ---\n";
        if (res.passCount > 0 || res.failCount > 0) {
            oss << "counts: " << res.passCount << " [PASS], " << res.failCount << " [FAIL]\n";
        }
        // Keep up to 12 summary lines (preferring the last ones if there are many).
        size_t startIdx = summaryIndices.size() > 12 ? (summaryIndices.size() - 12) : 0;
        for (size_t k = startIdx; k < summaryIndices.size(); ++k) {
            size_t idx = summaryIndices[k];
            oss << FormatNumberedLine(idx + 1, lines[idx]);
        }
        summarySection = oss.str();
    }

    // 3. Build Error Context lines (ordered, merged windows).
    std::vector<std::string> errorEntries;
    if (res.errorMatchCount > 0) {
        std::vector<bool> includeLine(lines.size(), false);
        for (size_t i = 0; i < lines.size(); ++i) {
            if (!isError[i]) continue;
            size_t lo = (i >= static_cast<size_t>(contextRadius)) ? (i - static_cast<size_t>(contextRadius)) : 0;
            size_t hi = std::min(lines.size() - 1, i + static_cast<size_t>(contextRadius));
            for (size_t j = lo; j <= hi; ++j) includeLine[j] = true;
        }
        bool prevIncluded = false;
        bool anyAdded = false;
        for (size_t i = 0; i < lines.size(); ++i) {
            if (includeLine[i]) {
                if (anyAdded && !prevIncluded) {
                    errorEntries.push_back("...\n");
                }
                errorEntries.push_back(FormatNumberedLine(i + 1, lines[i]));
                anyAdded = true;
                prevIncluded = true;
            } else {
                prevIncluded = false;
            }
        }
    }

    // 4. Build Collapsed Warnings entries (repeated warnings first, then single warnings).
    std::vector<std::string> warningEntries;
    if (!warnings.empty()) {
        std::vector<size_t> order(warnings.size());
        for (size_t i = 0; i < warnings.size(); ++i) order[i] = i;
        std::stable_sort(order.begin(), order.end(), [&](size_t a, size_t b) {
            bool repA = warnings[a].count > 1;
            bool repB = warnings[b].count > 1;
            if (repA != repB) return repA > repB;
            return warnings[a].count > warnings[b].count;
        });
        for (size_t idx : order) {
            const auto& wg = warnings[idx];
            std::string entry = "L" + std::to_string(wg.firstLine) + ": " + ClipLine(wg.text);
            if (wg.count > 1) {
                entry += " (x" + std::to_string(wg.count) + ")";
            }
            entry += "\n";
            warningEntries.push_back(std::move(entry));
        }
    }

    // 5. Build Tail lines (last N lines).
    std::vector<std::string> tailEntries;
    if (!lines.empty() && tailCount > 0) {
        size_t start = lines.size() > static_cast<size_t>(tailCount)
            ? (lines.size() - static_cast<size_t>(tailCount))
            : 0;
        for (size_t i = start; i < lines.size(); ++i) {
            tailEntries.push_back(FormatNumberedLine(i + 1, lines[i]));
        }
    }

    // Assemble sections within res.budgetBytes.
    // Priority: header -> summary -> tail (reserved up to 35% of remaining) -> errors -> warnings -> extra tail if needed.
    std::string out = header;
    size_t remaining = res.budgetBytes - out.size();

    // Add summary if it fits (cap summary to at most 20% of budget so it never starves errors/tail).
    if (!summarySection.empty()) {
        size_t summaryCap = std::min(remaining, std::max<size_t>(256, res.budgetBytes / 5));
        if (summarySection.size() <= summaryCap) {
            out += summarySection;
            remaining = res.budgetBytes - out.size();
        } else if (remaining > 64) {
            out += TruncateUtf8Safe(summarySection, summaryCap - 16) + "\n...[clipped]\n";
            remaining = res.budgetBytes - out.size();
            res.truncated = true;
        }
    }

    // Pre-calculate tail section capped to tailBudget so errors always get room.
    std::string tailSection;
    if (!tailEntries.empty()) {
        std::string tailHeader = "\n--- Tail (last " + std::to_string(tailEntries.size()) + " lines) ---\n";
        size_t fullTailSize = tailHeader.size();
        for (const auto& e : tailEntries) fullTailSize += e.size();

        // If errors exist, cap tail at 40% of remaining budget (min 512 bytes if available);
        // if no errors exist, tail can use up to 75% of remaining.
        size_t tailBudget = errorEntries.empty()
            ? (remaining * 3) / 4
            : std::max<size_t>(std::min<size_t>(512, remaining / 2), (remaining * 2) / 5);
        if (fullTailSize <= tailBudget) {
            tailSection = tailHeader;
            for (const auto& e : tailEntries) tailSection += e;
        } else if (tailBudget > tailHeader.size() + 32) {
            // Keep as many of the VERY LAST lines as fit in tailBudget.
            std::vector<std::string> kept;
            size_t used = tailHeader.size();
            for (auto it = tailEntries.rbegin(); it != tailEntries.rend(); ++it) {
                if (used + it->size() > tailBudget) break;
                used += it->size();
                kept.push_back(*it);
            }
            std::reverse(kept.begin(), kept.end());
            tailSection = tailHeader;
            for (const auto& e : kept) tailSection += e;
            res.truncated = true;
        }
    }

    size_t budgetForErrorsAndWarnings = (remaining > tailSection.size())
        ? (remaining - tailSection.size())
        : 0;

    // Reserve a small slice for collapsed warnings if both errors and warnings exist.
    size_t warningReserve = 0;
    if (!warningEntries.empty() && !errorEntries.empty() && budgetForErrorsAndWarnings > 512) {
        warningReserve = std::min<size_t>(1024, budgetForErrorsAndWarnings / 5);
    }

    // 6. Add Errors section.
    if (!errorEntries.empty() && budgetForErrorsAndWarnings > 48) {
        size_t errorBudget = budgetForErrorsAndWarnings - warningReserve;
        std::string errHeader = "\n--- Errors (" + std::to_string(res.errorMatchCount) + " matches) ---\n";
        if (errHeader.size() < errorBudget) {
            std::string errSection = errHeader;
            size_t omitted = 0;
            const std::string omitSuffixReserve = "...[more error lines omitted]\n";
            for (size_t i = 0; i < errorEntries.size(); ++i) {
                const auto& entry = errorEntries[i];
                bool isLast = (i + 1 == errorEntries.size());
                size_t needed = entry.size() + (isLast ? 0 : omitSuffixReserve.size());
                if (errSection.size() + needed <= errorBudget) {
                    errSection += entry;
                } else {
                    omitted = errorEntries.size() - i;
                    break;
                }
            }
            if (omitted > 0) {
                std::string note = "...[" + std::to_string(omitted) + " more error lines omitted]\n";
                if (errSection.size() + note.size() <= errorBudget) {
                    errSection += note;
                }
                res.truncated = true;
            }
            out += errSection;
        }
    }

    // 7. Add Collapsed Warnings section with whatever remains before tail.
    size_t remainingBeforeTail = (res.budgetBytes > out.size() + tailSection.size())
        ? (res.budgetBytes - out.size() - tailSection.size())
        : 0;
    if (!warningEntries.empty() && remainingBeforeTail > 48) {
        std::string warnHeader = "\n--- Warnings (" + std::to_string(res.warningCount) +
                                 " total, " + std::to_string(res.uniqueWarningCount) + " unique) ---\n";
        if (warnHeader.size() < remainingBeforeTail) {
            std::string warnSection = warnHeader;
            size_t omitted = 0;
            const std::string omitReserve = "...[more warnings omitted]\n";
            for (size_t i = 0; i < warningEntries.size(); ++i) {
                const auto& entry = warningEntries[i];
                bool isLast = (i + 1 == warningEntries.size());
                size_t needed = entry.size() + (isLast ? 0 : omitReserve.size());
                if (warnSection.size() + needed <= remainingBeforeTail) {
                    warnSection += entry;
                } else {
                    omitted = warningEntries.size() - i;
                    break;
                }
            }
            if (omitted > 0) {
                std::string note = "...[" + std::to_string(omitted) + " more warnings omitted]\n";
                if (warnSection.size() + note.size() <= remainingBeforeTail) {
                    warnSection += note;
                }
                res.truncated = true;
            }
            out += warnSection;
        }
    }

    // 8. Append Tail section.
    if (!tailSection.empty() && out.size() + tailSection.size() <= res.budgetBytes) {
        out += tailSection;
    }

    // Hard safety cap: never exceed budgetBytes.
    if (out.size() > res.budgetBytes) {
        out = TruncateUtf8Safe(out, res.budgetBytes);
        res.truncated = true;
    }

    res.text = std::move(out);
    return res;
}

bool ParseLineRange(const std::string& spec, LineRange& outRange, std::string& outError) {
    outError.clear();
    std::string trimmed = TrimWhitespace(spec);
    if (trimmed.empty()) {
        outError = "empty line range";
        return false;
    }
    auto parsePositive = [](const std::string& s, size_t& val) -> bool {
        if (s.empty()) return false;
        for (unsigned char c : s) {
            if (!std::isdigit(c)) return false;
        }
        try {
            unsigned long long n = std::stoull(s);
            if (n == 0) return false;
            val = static_cast<size_t>(n);
            return true;
        } catch (...) {
            return false;
        }
    };

    size_t dash = trimmed.find('-');
    if (dash == std::string::npos) {
        size_t line = 0;
        if (!parsePositive(trimmed, line)) {
            outError = "invalid line range '" + spec + "' (expected A-B, 1-based)";
            return false;
        }
        outRange.startLine = line;
        outRange.endLine = line;
        return true;
    }

    std::string left = TrimWhitespace(trimmed.substr(0, dash));
    std::string right = TrimWhitespace(trimmed.substr(dash + 1));
    if (left.empty() && right.empty()) {
        outError = "invalid line range '" + spec + "' (expected A-B, 1-based)";
        return false;
    }

    size_t startLine = 1;
    size_t endLine = 0;
    if (!left.empty() && !parsePositive(left, startLine)) {
        outError = "invalid start line in '" + spec + "' (must be >= 1)";
        return false;
    }
    if (!right.empty() && !parsePositive(right, endLine)) {
        outError = "invalid end line in '" + spec + "' (must be >= 1)";
        return false;
    }
    if (endLine > 0 && startLine > endLine) {
        outError = "invalid line range '" + spec + "' (start > end)";
        return false;
    }
    outRange.startLine = startLine;
    outRange.endLine = endLine;
    return true;
}

std::string ExtractLineRange(const std::string& logText,
                             const LineRange& range,
                             size_t* outTotalLines) {
    // Scan newline offsets directly so only the requested lines are copied.
    const size_t startLine = std::max<size_t>(1, range.startLine);
    const size_t endLine = range.endLine;
    std::ostringstream oss;
    size_t total = 0;
    if (!logText.empty()) {
        size_t lineStart = 0;
        while (true) {
            size_t nl = logText.find('\n', lineStart);
            if (nl == std::string::npos) {
                if (lineStart >= logText.size()) break;
                ++total;
                if (total >= startLine && (endLine == 0 || total <= endLine)) {
                    size_t len = logText.size() - lineStart;
                    if (len > 0 && logText[lineStart + len - 1] == '\r') --len;
                    oss << "L" << total << ": " << logText.substr(lineStart, len) << "\n";
                }
                break;
            }
            ++total;
            if (total >= startLine && (endLine == 0 || total <= endLine)) {
                size_t len = nl - lineStart;
                if (len > 0 && logText[lineStart + len - 1] == '\r') --len;
                oss << "L" << total << ": " << logText.substr(lineStart, len) << "\n";
            }
            lineStart = nl + 1;
            if (lineStart == logText.size()) break;
        }
    }
    if (outTotalLines) *outTotalLines = total;
    if (total == 0 || startLine > total) return "";
    return oss.str();
}

} // namespace pc
