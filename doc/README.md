# Documents under doc/

This folder holds the authoritative specifications, reference documents, release notes, and development plans/reviews. Archived unmaintained specs formerly under `obsoleted/` have been removed.

Rule: plans and task cards are written in English, and the English version is the source. When a Japanese version is needed, it is kept next to it as `-ja.md`. Japanese documents that have not been translated yet are marked below and will be translated the next time they are edited.

## Documents

| Document | Language | Contents |
| :--- | :--- | :--- |
| [bt-spec.md](bt-spec.md) | Japanese | `direction` and Behavior Tree specification |
| [core-invariants.md](core-invariants.md) | Japanese | Basic behaviour rules R1-R11 and CR-12, CR-14 to CR-19, checked by `core_invariants_smoke` |
| [code-review-checklist.md](code-review-checklist.md) | Japanese | Points every code review must check (CR-20 to CR-21): cases the automated tests do not cover |
| [ci.md](ci.md) | English | Using Hancho in CI (Jenkins, GitHub Actions, and similar): opt-in flags and environment variables |
| [ci-ja.md](ci-ja.md) | Japanese | The same as `ci.md`, in Japanese |
| [demo.md](demo.md) | Japanese | Demo mode: deterministic execution with fixed time and data for regression tests and screenshots |
| [mcp-tools.md](mcp-tools.md) | Japanese | Full MCP tool list, default advertised starter set, and `HANCHO_MCP_TOOLS` |
| [task-lifecycle.txt](task-lifecycle.txt) | Japanese | State lifecycle diagram for `task` / `direction` / `job` / `attempt` |
| [terminology.md](terminology.md) | English | Glossary: task, direction, job, attempt, exec / agent, and the name changes |
| [terminology-ja.md](terminology-ja.md) | Japanese | The same glossary, in Japanese |
| [release-notes.md](release-notes.md) | English | Release notes (v0.10.15 and earlier) |
| [release-notes-ja.md](release-notes-ja.md) | Japanese | Release notes in Japanese (v0.10.15 and earlier) |

## Other folders

| Path | Contents |
| :--- | :--- |
| [images/](images/) | Screenshots and diagrams used in the README |
| [releases/](releases/) | Release notes for v0.11.0 and later |
| [schema/](schema/) | JSON schema for the `hancho.event/1` event stream ([README.md](schema/README.md) in English, [README-ja.md](schema/README-ja.md) in Japanese) |

## English status

English: `ci.md`, `terminology.md`, and `schema/README.md`. All other documents in this folder are Japanese for now.
