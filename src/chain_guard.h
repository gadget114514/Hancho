#pragma once

#include <string>
#include <vector>

namespace pc {

struct SafeChainNode {
    enum class Kind { Leaf, Sequence, Fallback };
    Kind kind = Kind::Leaf;
    std::string command;                 // populated when kind == Leaf
    std::vector<SafeChainNode> children; // populated when kind == Sequence or Fallback
};

// Returns true when the command is a single command that may be launched.
// Returns false and fills outError when the command chains multiple commands
// (&&, ||, &, newline, powershell ';') or polls for another process
// (a "wait loop"). The error message includes the detected position, split
// candidates and a taskqueue_add example.
bool CheckChainGuard(const std::string& command, std::string& outError);

// Parses a command chained solely with top-level '&&' and/or '||' into a BT-ready
// Sequence (&&) / Fallback (||) tree using standard shell left-associative precedence
// (POSIX sh and Windows cmd.exe both treat && and || as equal precedence, left-to-right),
// collapsing consecutive same-operator chains into flat children lists.
// Rejects outer shell wrappers (cmd /c, powershell, bash -c), disallowed operators
// (single '&', ';', '\n', '\r', subshell '(' / ')'), wait loops, empty segments, and
// shell-state-mutating builtins (cd/chdir/pushd/popd/set/setlocal/export/unset/alias/source/./call).
// Returns true with a Sequence or Fallback root when safely expandable; returns false
// otherwise and populates outReason (empty if the command simply has no '&&' or '||').
bool TryParseSafeCommandChain(const std::string& command,
                              SafeChainNode& outTree,
                              std::string& outReason);

} // namespace pc
