"""Mask secrets in what the model and the journal see.

Configured with "redact" in config.json: true (the rules below), false, or a list of
{"pattern": <regex>, "replace": <text>} (a bare string is a pattern replaced with "[redacted]").
Applied to bash output before it reaches the model, to the shared copy of `!command` output, and to
every journal record. The full output file under log/outputs keeps what the command printed, so the
person can still read it; delete that file when it held a secret.

This is a convenience, not a boundary: a secret the rules do not match still gets through.
"""
from __future__ import annotations

import re
from typing import Any, List, Pattern, Tuple

DEFAULT_RULES = [
    (r"(?i)\bsk-(?:ant-)?[A-Za-z0-9_-]{16,}", "[redacted-key]"),
    (r"(?i)\b(?:ghp|gho|ghu|ghs|ghr)_[A-Za-z0-9]{20,}", "[redacted-token]"),
    (r"\bAKIA[0-9A-Z]{16}\b", "[redacted-key]"),
    (r"(?i)(bearer\s+)[A-Za-z0-9._\-]{20,}", r"\1[redacted]"),
    (r"-----BEGIN [A-Z ]*PRIVATE KEY-----[\s\S]*?-----END [A-Z ]*PRIVATE KEY-----", "[redacted-private-key]"),
]


def compile_rules(spec: Any) -> List[Tuple[Pattern[str], str]]:
    """The rules to apply: False -> none, True/None -> DEFAULT_RULES, a list -> the person's own."""
    if spec is False:
        return []
    rules = DEFAULT_RULES if spec is None or spec is True else spec
    out: List[Tuple[Pattern[str], str]] = []
    if not isinstance(rules, list):
        return out
    for rule in rules:
        if len(out) >= 100:
            break
        pattern: Any
        repl: Any = "[redacted]"
        if isinstance(rule, (tuple, list)) and len(rule) == 2:
            pattern, repl = rule
        elif isinstance(rule, str):
            pattern = rule
        elif isinstance(rule, dict):
            pattern = rule.get("pattern")
            repl = rule.get("replace", "[redacted]")
        else:
            continue
        if not isinstance(pattern, str) or not pattern:
            continue
        try:
            out.append((re.compile(pattern), repl if isinstance(repl, str) else "[redacted]"))
        except re.error:
            continue
    return out


def apply(text: str, rules: List[Tuple[Pattern[str], str]]) -> str:
    """*text* with every rule applied in order; the same text when there is nothing to do."""
    if not text or not rules:
        return text
    for rx, repl in rules:
        try:
            text = rx.sub(repl, text)
        except Exception:  # noqa: BLE001  (a replacement the pattern cannot use: leave it as it is)
            pass
    return text
