#include "chain_guard.h"
#include <string>
#include <vector>
#include <sstream>
#include <cctype>

namespace pc {

namespace {

std::string Trim(const std::string& s) {
    size_t b = 0;
    size_t e = s.size();
    while (b < e && std::isspace(static_cast<unsigned char>(s[b]))) b++;
    while (e > b && std::isspace(static_cast<unsigned char>(s[e - 1]))) e--;
    return s.substr(b, e - b);
}

std::string Lower(const std::string& s) {
    std::string out = s;
    for (char& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}

bool StartsWithCI(const std::string& s, const std::string& prefix) {
    if (s.size() < prefix.size()) return false;
    return Lower(s.substr(0, prefix.size())) == Lower(prefix);
}

std::string StripSurroundingQuotes(const std::string& s) {
    std::string t = Trim(s);
    if (t.size() >= 2 && t.front() == '"' && t.back() == '"') return t.substr(1, t.size() - 2);
    return t;
}

// Remove an outer `cmd /c "..."` or `powershell -Command "..."` wrapper.
// Sets isPowerShell when the wrapper was a PowerShell one.
std::string StripOuterWrapper(const std::string& command, bool& isPowerShell) {
    isPowerShell = false;
    std::string s = Trim(command);
    if (s.empty()) return s;

    if (StartsWithCI(s, "cmd")) {
        size_t i = 3;
        if (i + 4 <= s.size() && Lower(s.substr(i, 4)) == ".exe") i += 4;
        while (i < s.size() && std::isspace(static_cast<unsigned char>(s[i]))) i++;
        if (i + 2 <= s.size() && (s[i] == '/' || s[i] == '-') &&
            (std::tolower(static_cast<unsigned char>(s[i + 1])) == 'c')) {
            i += 2;
            std::string rest = Trim(s.substr(i));
            return StripSurroundingQuotes(rest);
        }
        return s;
    }

    if (StartsWithCI(s, "powershell") || StartsWithCI(s, "pwsh")) {
        std::string lower = Lower(s);
        size_t cmdPos = lower.find("-command");
        if (cmdPos == std::string::npos) cmdPos = lower.find("-c ");
        if (cmdPos != std::string::npos) {
            size_t argStart = cmdPos;
            while (argStart < s.size() && !std::isspace(static_cast<unsigned char>(s[argStart]))) argStart++;
            isPowerShell = true;
            return StripSurroundingQuotes(s.substr(argStart));
        }
        isPowerShell = true;
        return s;
    }
    return s;
}

std::vector<std::string> SplitOnOperator(const std::string& inner, const std::string& op) {
    std::vector<std::string> parts;
    size_t pos = 0;
    while (true) {
        size_t found = inner.find(op, pos);
        if (found == std::string::npos) {
            parts.push_back(Trim(inner.substr(pos)));
            break;
        }
        parts.push_back(Trim(inner.substr(pos, found - pos)));
        pos = found + op.size();
    }
    return parts;
}

// True when one PowerShell statement only writes text. A trailing statement made of
// these cmdlets does not run a second command, so `Build-It; Write-Output done`
// still counts as one job.
bool IsPowerShellOutputStatement(const std::string& raw) {
    const std::string s = Trim(raw);
    if (s.empty()) return true;
    const std::string lower = Lower(s);
    static const char* const kOutputStatements[] = {
        "write-output", "write-host", "write-verbose", "write-information", "echo"};
    for (const char* name : kOutputStatements) {
        const std::string prefix(name);
        if (lower.size() < prefix.size()) continue;
        if (lower.compare(0, prefix.size(), prefix) != 0) continue;
        if (lower.size() == prefix.size()) return true;
        const unsigned char next = static_cast<unsigned char>(lower[prefix.size()]);
        if (std::isspace(next) || next == '(') return true;
    }
    return false;
}

// True when every statement after `start` (split on top-level ';') only writes output.
// This allows the verify-leaf idiom `if (...) { exit 1 }; Write-Output ok` without
// allowing `...; <another command>`.
bool PowerShellTailIsOutputOnly(const std::string& script, size_t start) {
    size_t segStart = start;
    bool inStr = false;
    bool inSingle = false;
    bool escaped = false;
    for (size_t i = start; i < script.size(); ++i) {
        const char c = script[i];
        if (inSingle) {
            if (c == '\'') inSingle = false;
            continue;
        }
        if (inStr) {
            if (escaped) escaped = false;
            else if (c == '`') escaped = true;
            else if (c == '"') inStr = false;
            continue;
        }
        if (c == '\'') { inSingle = true; continue; }
        if (c == '"') { inStr = true; continue; }
        if (c == '&') return false;
        if (c == '|' && i + 1 < script.size() && script[i + 1] == '|') return false;
        if (c == ';' || c == '\n' || c == '\r') {
            if (!IsPowerShellOutputStatement(script.substr(segStart, i - segStart))) return false;
            segStart = i + 1;
        }
    }
    return IsPowerShellOutputStatement(script.substr(segStart));
}

std::string BuildTaskqueueHint(const std::vector<std::string>& parts) {
    std::ostringstream oss;
    oss << "Register one job per command with taskqueue_add (timeouts are per job and are never summed):\n";
    oss << "  {\"taskqueue\":\"main\",\"jobs\":[\n";
    for (size_t i = 0; i < parts.size(); ++i) {
        oss << "    {\"id\":\"step" << (i + 1) << "\",\"command\":\"" << (parts[i].empty() ? std::string("<command>") : parts[i])
            << "\",\"summary\":\"<one line summary>\",\"timeoutSec\":1800";
        if (i > 0) oss << ",\"dependsOn\":[\"step" << i << "\"]";
        oss << "}" << (i + 1 < parts.size() ? "," : "") << "\n";
    }
    oss << "  ]}\n";
    return oss.str();
}

std::string StripOuterQuotes(const std::string& s) {
    size_t b = 0;
    size_t e = s.size();
    while (b < e && (s[b] == '"' || s[b] == '\'')) ++b;
    while (e > b && (s[e - 1] == '"' || s[e - 1] == '\'')) --e;
    return s.substr(b, e - b);
}

bool IsOuterShellWrapper(const std::string& s) {
    size_t i = 0;
    while (i < s.size() && !std::isspace(static_cast<unsigned char>(s[i]))) ++i;
    std::string first = Lower(StripOuterQuotes(s.substr(0, i)));

    // cmd /c, cmd.exe /c
    if (first == "cmd" || first == "cmd.exe") {
        size_t j = i;
        while (j < s.size() && std::isspace(static_cast<unsigned char>(s[j]))) ++j;
        if (j + 2 <= s.size() && (s[j] == '/' || s[j] == '-') &&
            std::tolower(static_cast<unsigned char>(s[j + 1])) == 'c' &&
            (j + 2 == s.size() || std::isspace(static_cast<unsigned char>(s[j + 2])) || s[j + 2] == '"')) {
            return true;
        }
    }

    // powershell, pwsh
    if (first == "powershell" || first == "powershell.exe" ||
        first == "pwsh" || first == "pwsh.exe") {
        return true;
    }

    // bash -c, sh -c
    size_t slash = first.find_last_of("/\\");
    std::string base = (slash == std::string::npos) ? first : first.substr(slash + 1);
    if (base == "bash" || base == "bash.exe" || base == "sh" || base == "sh.exe") {
        size_t j = i;
        while (j < s.size()) {
            while (j < s.size() && std::isspace(static_cast<unsigned char>(s[j]))) ++j;
            if (j >= s.size()) break;
            size_t tokStart = j;
            while (j < s.size() && !std::isspace(static_cast<unsigned char>(s[j]))) ++j;
            std::string tok = Lower(s.substr(tokStart, j - tokStart));
            if (tok == "-c" || tok == "-lc") return true;
        }
    }

    return false;
}

bool IsShellStateBuiltinSegment(const std::string& seg) {
    size_t i = 0;
    while (i < seg.size() && !std::isspace(static_cast<unsigned char>(seg[i]))) ++i;
    const std::string rawTok = seg.substr(0, i);
    while (i < seg.size() && std::isspace(static_cast<unsigned char>(seg[i]))) ++i;
    const bool hasMoreTokens = (i < seg.size());

    const std::string tok = Lower(StripOuterQuotes(rawTok));
    static const char* const kBuiltins[] = {
        "cd", "chdir", "pushd", "popd", "set", "setlocal", "endlocal",
        "export", "unset", "alias", "source", ".", "call",
        "set-location", "sl", "push-location", "pop-location",
        "set-variable", "sv", "set-item"
    };
    for (const char* b : kBuiltins) {
        if (tok == b) return true;
    }

    // PowerShell $env:VAR=val
    if (tok.rfind("$env:", 0) == 0 && seg.find('=') != std::string::npos) {
        return true;
    }

    // Bare VAR=val with no following command
    if (!hasMoreTokens) {
        size_t eq = rawTok.find('=');
        if (eq != std::string::npos && eq > 0) {
            bool validName = (std::isalpha(static_cast<unsigned char>(rawTok[0])) || rawTok[0] == '_');
            for (size_t k = 1; k < eq && validName; ++k) {
                unsigned char ch = static_cast<unsigned char>(rawTok[k]);
                if (!std::isalnum(ch) && ch != '_') validName = false;
            }
            if (validName) return true;
        }
    }

    return false;
}

} // namespace

bool CheckChainGuard(const std::string& command, std::string& outError) {
    outError.clear();
    std::string trimmed = Trim(command);
    if (trimmed.empty()) return true;

    bool isPowerShell = false;
    std::string inner = StripOuterWrapper(trimmed, isPowerShell);

    // Wait loop detection (simple pattern match as allowed by the design).
    std::string lower = Lower(inner);
    if ((lower.find("while") != std::string::npos || lower.find("until") != std::string::npos) &&
        (lower.find("test-path") != std::string::npos || lower.find("start-sleep") != std::string::npos)) {
        outError = "Waiting loop detected. Do not poll for another process; declare a dependency instead.\n"
                   "Use dependsOn in taskqueue_add (e.g. \"dependsOn\":[\"otherJobId\"]).\n" +
                   BuildTaskqueueHint({inner});
        return false;
    }
    if (lower.find(":loop") != std::string::npos && lower.find("goto") != std::string::npos) {
        outError = "Waiting loop detected (goto loop). Do not poll for another process; declare a dependency instead.\n"
                   "Use dependsOn in taskqueue_add (e.g. \"dependsOn\":[\"otherJobId\"]).\n" +
                   BuildTaskqueueHint({inner});
        return false;
    }

    bool inStr = false;
    bool inSingle = false;
    bool escaped = false;
    for (size_t i = 0; i < inner.size(); ++i) {
        char c = inner[i];
        if (inSingle) {
            if (c == '\'') inSingle = false;
            continue;
        }
        if (inStr) {
            if (escaped) escaped = false;
            else if (isPowerShell ? (c == '`') : (c == '\\')) escaped = true;
            else if (c == '"') inStr = false;
            continue;
        }
        if (isPowerShell && c == '\'') { inSingle = true; continue; }
        if (c == '"') { inStr = true; continue; }
        if (c == '^') { ++i; continue; }

        std::string op;
        if (c == '&') {
            if (i + 1 < inner.size() && inner[i + 1] == '&') { op = "&&"; i++; }
            else op = "&";
        } else if (c == '|') {
            if (i + 1 < inner.size() && inner[i + 1] == '|') { op = "||"; i++; }
            else continue; // single pipe is allowed
        } else if (c == '\n' || c == '\r') {
            if (isPowerShell && PowerShellTailIsOutputOnly(inner, i + 1)) continue;
            op = "newline";
        } else if (c == ';' && isPowerShell) {
            if (PowerShellTailIsOutputOnly(inner, i + 1)) continue;
            op = ";";
        }
        if (op.empty()) continue;

        std::vector<std::string> parts;
        if (op == "&&" || op == "||") parts = SplitOnOperator(inner, op);
        else if (op == "&") parts = SplitOnOperator(inner, "&");
        else if (op == ";") parts = SplitOnOperator(inner, ";");
        else parts = {Trim(inner.substr(0, i)), Trim(inner.substr(i + 1))};

        std::ostringstream oss;
        oss << "Chained command detected: operator '" << op << "' at position " << i << ".\n"
            << "A job must be exactly one command. " << BuildTaskqueueHint(parts);
        outError = oss.str();
        return false;
    }

    return true;
}

bool TryParseSafeCommandChain(const std::string& command,
                              SafeChainNode& outTree,
                              std::string& outReason) {
    outTree = SafeChainNode{};
    outReason.clear();

    const std::string s = Trim(command);
    if (s.empty()) return false;

    if (IsOuterShellWrapper(s)) {
        outReason = "outer shell wrapper cannot be safely split into separate processes";
        return false;
    }

    std::vector<std::string> segments;
    std::vector<SafeChainNode::Kind> ops;
    size_t segStart = 0;
    bool inStr = false;
    bool escaped = false;

    for (size_t i = 0; i < s.size(); ++i) {
        const char c = s[i];
        if (inStr) {
            if (escaped) {
                escaped = false;
            } else if (c == '\\') {
                escaped = true;
            } else if (c == '"') {
                inStr = false;
            }
            continue;
        }
        if (c == '"') {
            inStr = true;
            continue;
        }
        if (c == '^') {
            ++i;
            continue;
        }
        if (c == '&') {
            if (i + 1 < s.size() && s[i + 1] == '&') {
                segments.push_back(Trim(s.substr(segStart, i - segStart)));
                ops.push_back(SafeChainNode::Kind::Sequence);
                ++i;
                segStart = i + 1;
            } else {
                outReason = "top-level '&' operator is not supported in safe command chains";
                return false;
            }
        } else if (c == '|') {
            if (i + 1 < s.size() && s[i + 1] == '|') {
                segments.push_back(Trim(s.substr(segStart, i - segStart)));
                ops.push_back(SafeChainNode::Kind::Fallback);
                ++i;
                segStart = i + 1;
            }
        } else if (c == ';') {
            outReason = "top-level ';' operator is not supported in safe command chains";
            return false;
        } else if (c == '\n' || c == '\r') {
            outReason = "multiline commands are not supported in safe command chains";
            return false;
        } else if (c == '(' || c == ')') {
            outReason = "top-level subshell grouping '(' / ')' is not supported in safe command chains";
            return false;
        }
    }

    if (inStr) {
        outReason = "unterminated quote in command";
        return false;
    }

    segments.push_back(Trim(s.substr(segStart)));
    if (ops.empty()) return false;

    for (const std::string& seg : segments) {
        if (seg.empty()) {
            outReason = "empty command segment in chain";
            return false;
        }
        if (IsShellStateBuiltinSegment(seg)) {
            outReason = "shell-state-mutating builtin cannot be safely split across processes: " + seg;
            return false;
        }
        std::string segErr;
        if (!CheckChainGuard(seg, segErr)) {
            outReason = segErr;
            return false;
        }
    }

    SafeChainNode cur;
    cur.kind = SafeChainNode::Kind::Leaf;
    cur.command = segments[0];
    for (size_t i = 0; i < ops.size(); ++i) {
        SafeChainNode leaf;
        leaf.kind = SafeChainNode::Kind::Leaf;
        leaf.command = segments[i + 1];
        if (cur.kind == ops[i]) {
            cur.children.push_back(std::move(leaf));
        } else {
            SafeChainNode next;
            next.kind = ops[i];
            next.children.push_back(std::move(cur));
            next.children.push_back(std::move(leaf));
            cur = std::move(next);
        }
    }

    outTree = std::move(cur);
    return true;
}

} // namespace pc
