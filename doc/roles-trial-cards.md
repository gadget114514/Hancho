# Roles trial: textstats (dummy task) — cards 900-1 to 900-2

Written by: designer (Opus). Executed by: manager (FreeHand) through Hancho, with opencode workers.
Purpose: a throwaway task to check the designer / manager / worker split (see `doc/designer-manager-worker.md`).

## Card defaults (manager passes this to `task create --card-defaults`)

```json
{"cwd":"D:\\wsgit\\Hancho\\.hancho-roles-trial\\textstats","build":"python -m compileall -q .","test":"python -m unittest -v test_textstats","engines":[{"engine":"opencode","model":"opencode/deepseek-v4.1-flash"}]}
```

## Decisions

| Item | Decision |
|---|---|
| Language | Python 3 standard library only (no pip installs) |
| Location | Only files inside the card's working directory (`.hancho-roles-trial\textstats`) |
| Words | A word is a maximal run of letters, digits or apostrophes (`[A-Za-z0-9']+`), compared case-insensitively |
| Done | Both cards succeed; `python -m unittest -v test_textstats` passes |

## Cards

| Card | Content | Depends on |
|---|---|---|
| 900-1 | `textstats.py` library functions and their unit tests | — |
| 900-2 | Command-line entry point printing JSON, and its test | 900-1 |

## 900-1 Text statistics library

Create `textstats.py` and `test_textstats.py` in the working directory.

- `words(text: str) -> list[str]`: the words of `text`, lowercased, in order. A word is a maximal run matching `[A-Za-z0-9']+`.
- `word_count(text: str) -> int`: `len(words(text))`.
- `top_words(text: str, n: int) -> list[tuple[str, int]]`: the `n` most frequent words with their counts, sorted by count descending, then by word ascending. `n <= 0` returns `[]`.
- `test_textstats.py` uses `unittest` and covers: empty text, mixed case (`"A a A"` → one word with count 3), punctuation (`"hi, there! hi."`), apostrophes (`"don't stop"` → 2 words), tie ordering, and `n = 0`.

Files you may touch: `textstats.py`, `test_textstats.py`.
Success: `python -m unittest -v test_textstats` passes in the working directory.

## 900-2 Command-line entry point

Depends on: 900-1

Add a command-line entry point to `textstats.py`, and tests for it to `test_textstats.py`.

- `python textstats.py <path> [--top N]` reads the UTF-8 file at `<path>` and prints one line of JSON: `{"words": <word_count>, "top": [[word, count], ...]}`. `--top` defaults to 3.
- A missing file prints `error: file not found: <path>` to stderr and exits with code 2.
- Keep the library functions from 900-1 unchanged.
- Tests run the script with `subprocess` and `sys.executable` on a temporary file (`tempfile`), check the JSON, and check the missing-file exit code 2.

Files you may touch: `textstats.py`, `test_textstats.py`.
Success: `python -m unittest -v test_textstats` passes in the working directory, including the new tests.
