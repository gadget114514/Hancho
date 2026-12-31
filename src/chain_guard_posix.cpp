#include "chain_guard.h"

#ifndef _WIN32

#include <cctype>
#include <sstream>
#include <string>
#include <vector>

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

std::string BuildHint(const std::vector<std::string>& parts) {
    std::ostringstream oss;
    oss << "Register one job per command with taskqueue_add (timeouts are per job):\n";
    oss << "  {\"taskqueue\":\"main\",\"jobs\":[\n";
    for (size_t i = 0; i < parts.size(); ++i) {
        oss << "    {\"id\":\"step" << (i + 1) << "\",\"command\":\""
            << (parts[i].empty() ? std::string("<command>") : parts[i])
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
    std::string inner = Trim(command);
    if (inner.empty()) return true;

    // POSIX wait loops. `sleep` alone is not a loop, but a while/until body
    // containing sleep or a test is polling and should be a dependency.
    std::string lower = Lower(inner);
    if ((lower.find("while ") != std::string::npos || lower.rfind("while", 0) == 0 ||
         lower.find("until ") != std::string::npos || lower.rfind("until", 0) == 0) &&
        (lower.find("sleep") != std::string::npos || lower.find("test ") != std::string::npos ||
         lower.find("[ ") != std::string::npos)) {
        outError = "Waiting loop detected. Do not poll for another process; declare a dependency instead.\n"
                   "Use dependsOn in taskqueue_add.\n" + BuildHint({inner});
        return false;
    }
    if (lower.find(" in $(seq ") != std::string::npos ||
        lower.find(" in `seq ") != std::string::npos) {
        outError = "Waiting loop detected (seq loop). Use dependsOn in taskqueue_add.\n" +
                   BuildHint({inner});
        return false;
    }

    bool inSingle = false;
    bool inDouble = false;
    for (size_t i = 0; i < inner.size(); ++i) {
        char c = inner[i];
        if (inSingle) {
            if (c == '\'') inSingle = false;
            continue;
        }
        if (inDouble) {
            if (c == '\\' && i + 1 < inner.size()) { ++i; continue; }
            if (c == '"') inDouble = false;
            continue;
        }
        if (c == '\\' && i + 1 < inner.size()) { ++i; continue; }
        if (c == '\'') { inSingle = true; continue; }
        if (c == '"') { inDouble = true; continue; }

        std::string op;
        if (c == '&') {
            if (i + 1 < inner.size() && inner[i + 1] == '&') { op = "&&"; ++i; }
            else op = "&";
        } else if (c == '|') {
            if (i + 1 < inner.size() && inner[i + 1] == '|') { op = "||"; ++i; }
            else continue; // a single pipe is allowed
        } else if (c == '\n' || c == '\r') {
            op = "newline";
        } else if (c == ';') {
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
            << "A job must be exactly one command. " << BuildHint(parts);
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
    bool inSingle = false;
    bool inDouble = false;

    for (size_t i = 0; i < s.size(); ++i) {
        const char c = s[i];
        if (inSingle) {
            if (c == '\'') inSingle = false;
            continue;
        }
        if (inDouble) {
            if (c == '\\' && i + 1 < s.size()) {
                ++i;
                continue;
            }
            if (c == '"') inDouble = false;
            continue;
        }
        if (c == '\\' && i + 1 < s.size()) {
            ++i;
            continue;
        }
        if (c == '\'') {
            inSingle = true;
            continue;
        }
        if (c == '"') {
            inDouble = true;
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

    if (inSingle || inDouble) {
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

#endif // !_WIN32
