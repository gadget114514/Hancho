# FreeHand (tools/freehand) 調査レポート

- 日付: 2026-12-06
- 対象: `tools/freehand`（`src/freehand`、`freehand-ai` 0.1.2）
- 参照: `tools/doc/freehand.md`（FreeHand (Hancho Supervisor Edition) 設計書）
- 検証環境: Windows 11 / Python 3.13.14 / uv 0.13.0 / git 2.53.0、接続は OpenCode Go（`openai-chat`、`deepseek-v4-pro`）

## 1. 結論

`tools/freehand` は microsoft/FreeHand 0.1.2 を Windows + Hancho Supervisor 向けにフォークしたもので、設計書 `tools/doc/freehand.md` の 4.1〜4.6 は**すべて実装済み**。CLI は起動・実行できる（`freehand 0.1.2`）。

一方で、実運用に影響する不具合が 1 件（環境ヘッダのシェル誤表示）、Windows 固有の誤警告が 1 件（`doctor`）、配布・保守面の欠落が 2 件（README / tests なし、Hancho リポジトリで未追跡）ある。いずれも小さな修正で対処できる。

なお `src/freehand/prompt.md` は、このセッションで Supervisor LLM に渡されているシステムプロンプトそのものである。本レポートの指摘 3.1 は、調査中に実際にコマンド失敗を引き起こした。

## 2. 構成

```text
User (terminal)
  ↓ 対話 TUI / -p ヘッドレス
freehand (src/freehand/cli.py)
  ↓ runtime: 1 ターン = 1 ループ（tools: bash のみ）
Hancho (hancho-cli.exe 経由でタスクキュー / BT / run_agent)
  ↓
Worker プロセス / 外部 LLM CLI
```

- パッケージ: `src/freehand/`（CLI / TUI / セッション / スナップショット / MCP / 課金メータ）と `src/freehand/runtime/`（agent / providers / auth / compaction / wincompat）
- 依存: `prompt_toolkit>=3.0.43`, `rich>=13.7`, `anthropic>=1.13,<2`（runtime 自体は stdlib のみ）
- `.venv` は uv 管理。`pip` は入っていない（`uv sync` / `uv run` 前提）

### セッションのファイル構成（`~/.freehand/sessions/<id>/`）

| パス | 内容 |
|---|---|
| `session.json` | id / cwd / project / created / interactive / title |
| `config.json` | そのセッションの実効設定 |
| `prompt.md` | セッション開始時のシステムプロンプト |
| `messages.json` | ユーザー発話ごとの items / commit / time |
| `transcript.json` | 編集可能な会話コンテキスト本体（`.state/transcript.last_good.json` に複製） |
| `snapshots.json` | スナップショット索引 |
| `.state/meta.json` | ターン数・tokens・cost・ツール回数・`src_hash` など |
| `.state/session.lock` | セッション排他（wincompat 経由） |
| `log/harness.log` | ターンごとの 1 行サマリ |
| `log/journal.jsonl` | ツール呼び出し・結果などのイベント列 |
| `log/outputs/tNNN_cM.txt` | ツール出力の生ログ |

`~/.freehand/` 直下に `auth.json` / `config.json` / `history` / `sessions` / `snapshots` / `trace` とロックファイル。

## 3. 設計書との照合

### 4.1 Windows でのファイルロック — 実装済み

- 共通ヘルパは `src/freehand/runtime/wincompat.py` の `file_lock` / `is_file_locked`（`msvcrt.LK_LOCK` / `LK_NBLCK`、空ファイル時は先頭 1 バイトを確保）。
- 利用箇所: `session.py:234, 747`、`control.py:364`（`is_file_locked`）、`snapshots.py:79`、`runtime/auth.py:187`、ほか inputs / providers。`fcntl` の直接利用は残っていない。
- 設計書は `runtime/winlock.py` と書いているが、実際の名前は `wincompat.py`（シェル・プロセス終了も同居）。

### 4.2 シェル実行とプロセスツリー終了 — 実装済み

- `wincompat.shell_argv()` は POSIX で `bash -lc`、Windows では `pwsh` → `powershell.exe` → `cmd.exe` の順。PowerShell では UTF-8 出力を前置設定。
- `popen_new_group_kwargs()` が Windows で `CREATE_NEW_PROCESS_GROUP`、POSIX で `start_new_session=True`。
- `kill_process_tree()` を使用: `runtime/agent.py:804`（キャンセル）、`1511-1532`（タイムアウト・中止）、`inputs.py`（`stop_shell`）。
- ツール自体の名前は `bash` のまま、`agent.py:301` で Windows の description を "PowerShell" に切り替えている。

### 4.3 CUI 専用化 — 実装済み

- `web/`、`server.py`、`daemon.py`、`desktop/` 系ファイルは存在しない。`cli.py` に web サブコマンドへの参照なし。
- `pyproject.toml` の `package-data` に `web/*` なし、`Operating System :: Microsoft :: Windows` あり。

### 4.4 Supervisor 用プロンプト — 実装済み

- `src/freehand/prompt.md`（1614 バイト）は Windows シェル、`hancho-cli.exe help --json`、`transcript_path` による自己編集、ターン行の仕様を記述。実行中の Supervisor プロンプトと一致することを確認。
- ただし後述 4.1 のとおり、環境ヘッダの記述がプロンプト本文（PowerShell 前提）と食い違う。

### 4.5 OpenCode Zen API 直叩き — 実装済み

`src/freehand/session.py:57-71` の `SERVICES` に 6 プリセットあり。

| プリセット | プロトコル | `api_base` |
|---|---|---|
| `opencode` | openai-chat | `https://opencode.ai/zen/v1` |
| `opencode-responses` | openai-responses | `https://opencode.ai/zen/v1` |
| `opencode-claude` | anthropic | `https://opencode.ai/zen` |
| `opencode-go` | openai-chat | `https://opencode.ai/zen/go/v1` |
| `opencode-go-responses` | openai-responses | `https://opencode.ai/zen/go/v1` |
| `opencode-go-claude` | anthropic | `https://opencode.ai/zen/go` |

認証は `OPENCODE_API_KEY`。`cli.py` と `modelmetadata.py` にも対応する定義がある。

### 4.6 OpenCode CLI プロバイダ — 実装済み

- `src/freehand/runtime/providers.py:1647` に `class OpenCodeCli(Chat)`。`opencode run --format json` を `OPENCODE_PERMISSION='{"*":"deny"}'` 付きで呼び、ツール実行を止めたうえで推論とトークン量を取る。
- `--provider opencode-cli` として `cli.py` の選択肢に露出済み。

## 4. 指摘事項

### 4.1 環境ヘッダがシェルを誤って伝える（重要・実害あり）

- 箇所: `src/freehand/session.py:977`

```python
shell = Path(os.environ.get("SHELL") or "sh").name
lines = [..., f"shell: {shell} (commands run in bash -lc)", ...]
```

- 問題: 「commands run in bash -lc」が全 OS で固定。Windows の実体は `wincompat.shell_argv()` が選ぶ PowerShell（この環境は `SHELL=C:\Program Files\Git\usr\bin\bash.exe`、`pwsh` なし、`powershell.exe` あり）。
- 実害: 調査の turn 1〜2 でモデルが環境ヘッダを信じて `cd ... && git status` を実行し、PowerShell のパースエラーで 2 回失敗した。ツール description（"runs PowerShell commands on Windows"）とは整合しているが、環境ヘッダが逆のことを言っている。
- 修正案: `os.name == "nt"` では `wincompat.shell_argv()` が選ぶシェル名（`powershell.exe` / `cmd.exe`）を表示し、`bash -lc` の文言は POSIX のみに出す。`SHELL` が設定されていても Windows では採用しない。

### 4.2 `doctor` の auth.json 権限警告は Windows では偽陽性

- 実行結果: `✗ auth.json mode 0o666 (too open; run chmod 600 ...)` で終了コード 1。
- Windows のパーミッションは ACL で、`0o666` は POSIX モードの見かけ値。`chmod` は実効的な制限にならない。
- 修正案: Windows ではチェックをスキップ、または ACL（`icacls` / `Get-Acl`）で本人以外の書き込み可否を見る。少なくとも警告ではなく情報扱いにする。

### 4.3 README.md と tests/ が無い

- `pyproject.toml` は `readme = "README.md"`、`testpaths = ["tests"]` を指定するが、どちらも存在しない。
- `uv build --wheel` は成功する（`freehand_ai-0.1.2-py3-none-any.whl`）が、long description の本文は空。PyPI 公開や Hancho の配布物に含める場合は説明文が欠ける。
- テストは 1 本も無く、フォーク後の Windows 改修（wincompat 等）に回帰網が無い。`dev` extra に `pytest` / `pyflakes` があるので、少なくとも `wincompat`（ロック・シェル選択・kill）と `agent.environment()` の単体テストは置く価値がある。

### 4.4 Hancho リポジトリで未追跡、ビルド生成物が ignore されていない

- `git status`: `?? tools/freehand/`。フォーク内容がバージョン管理下に無く、差分・復旧・共有ができない。
- `tools/freehand/.gitignore` は `.venv/`、`__pycache__/`、`*.py[cod]`、`*.egg-info/`、`.pytest_cache/` のみ。`uv build` が作る `build/`（と `dist/`）が対象外で、誤コミットの危険がある。今回の検証で生成された `build/` は削除済み。
- 判断が必要: (a) サブモジュール、(b) ツリーごと vendoring（`.venv` と `src/freehand_ai.egg-info` を除く）、(c) Hancho と別リポジトリで管理し `tools/freehand` には置かない。`model-metadata.json`（1.4MB）と `model-icons.json`（451KB）を含めるかも併せて決める。

### 4.5 設計書が「予定」のまま

- `tools/doc/freehand.md` の見出しや記述が計画時点のまま（`5. 実行方法（予定）`、`winlock.py` 等）。実装済みの 4.1〜4.6 と、実際のファイル名・既定モデルを反映する更新が望ましい。

## 5. 検証したコマンドと結果

| コマンド | 結果 |
|---|---|
| `.venv\Scripts\python.exe -c "import freehand"` | `0.1.2`、`tools/freehand/src/freehand/__init__.py`（editable） |
| `python -m freehand --version` | `freehand 0.1.2` |
| `python -m freehand --help` | サブコマンド 13 個（login/logout/status/models/sessions/trace/skills/mcp/stats/doctor/gc/update/check）、provider 5 種 |
| `python -m freehand doctor` | 7 項目 OK、`auth.json` のみ NG、終了コード 1（→ 4.2） |
| `uv build --wheel` | 成功（long description 空、→ 4.3） |
| `pyflakes` | 未導入のため未実施（`dev` extra に含まれる） |

## 6. 推奨する次の作業（優先順）

1. 4.1 の環境ヘッダ修正（`session.py:environment()`、数行）。プロンプト本文と実挙動の矛盾を消す。
2. 4.2 の `doctor` Windows 対応。
3. 4.3 の最小テスト（`wincompat` と `environment()`）と README 追加。
4. 4.4 の管理方針決定と `.gitignore` への `build/`・`dist/` 追加。
5. 4.5 の設計書更新。

## 7. 未確認

- `tests/` 欠落のため、ロック・プロセス終了・コンパクションの挙動は静的な読解のみで判断した。
- 上流 microsoft/FreeHand との差分は、このリポジトリに履歴が無いため未比較（`wincompat.py` と OpenCode 系プリセットが本フォーク固有と推定）。
- TUI（対話モード）と `login` / `mcp` は今回実行していない。
- `-p` ヘッドレス実行と `--json` イベント出力は 8 章で検証済み。`trace` / `stats` は未実行。

## 8. Supervisor / Worker フロントエンドとしての実地検証（2026-12-06 追記）

検証条件: `freehand -p`（ヘッドレス）、`--model deepseek-v4.1-flash`（`deepseek-v4-pro` は OpenCode 側で 403）、Hancho 0.10.13、Windows 11。

### 8.1 外部ワーカーへの委譲（Supervisor → Hancho → worker）

- タスク: 「hancho-cli.exe で PowerShell の 2 秒スリープ＋`WORKER-RESULT-42` を worker として起動し、結果と pid を報告」
- 結果: **成功**。worker #9（OS pid 96140）が completed / exit 0、出力 `WORKER-RESULT-42`。
- 途中で起きたこと:
  - `--cmd` に `;` を含むと `Chained command detected` で拒否
  - クオートが崩れて `powershell -NoProfile -Command Start-Sleep` だけが起動し、stdin が開いたまま 120 秒ハング（モデルが `hancho-cli kill` で回収）
  - `-EncodedCommand`（UTF-16LE Base64）で回避して成功
- 所要: 185 秒 / 入力 154,708 トークン / $0.006882

### 8.2 タスク生成・指示・BT 作成

独立した `--data-dir` で実行し、生成物の実在を別コマンドで確認した。

| 生成物 | 実体 | 確認結果 |
|---|---|---|
| タスク | `task_1`（open、「Probe supervisor task」） | `task list --json` に存在 |
| 指示カード | `dir_1`（planned、「Worker creates and verifies hello.txt」＋作業手順の body） | `direction list --json` に存在 |
| BT | `probe-hello-bt`（`dir_2`、sequence + exec 2 ノード） | `bt validate` = `{"ok":true,"valid":true,"warnings":[]}`、`bt register` 成功（planned、nodeRuns 0） |

- 所要: 42 秒 / 10 モデル呼び出し / 入力 151,034（cached 129,280）/ 出力 3,179 / $0.005558
- `bt start` による実行: `write-hello` は成功（`hello.txt` の内容一致）、`verify-hello` は **launchFailed**。
- 原因: leaf の command が引用符内で `;` 連結した PowerShell スクリプトになっており、ジョブ登録時に `Chained command detected: operator ';' at position 42` で拒否された。`bt validate` はこれを検出しない（構造だけを見ている）。
- つまり **BT の「生成・検証・登録」はできるが、生成された BT がそのまま実行できるとは限らない**。1 ジョブ 1 コマンド（`;` と `&&` 禁止）の制約を validate でも見るべき。

### 8.3 Worker フロントエンド（Hancho のストリーム解析）

- freehand の `--json` は JSON Lines（`session` / `model_call` / `reasoning` / `text` / `tool_start` / `tool_end` / `result`）。ツール呼び出しと結果が構造化されて出る。
- `hancho-cli start --json-stream` に載せると `stream_events=0`・`agent_type` 空のままで、**現状のパーサは freehand を認識しない**。
- 対応案: `<data-dir>/adapters/freehand.json`（Tier 1 の `match` / `rules` / `map`）を追加するか、`exec` 変換（Tier 3）、または `HANCHO_EVENT_PIPE` + `hancho-cli event emit` で正規化イベントを送る。
- プロセスとしては正常動作（exit 0、completed）。`worker status` / GUI のツール表示はアダプタ追加後になる。

### 8.4 トークン消費の実測

| 条件 | 入力 | 出力 | コスト | 時間 |
|---|---|---|---|---|
| ツール無し 1 ターン（プロジェクト外） | 1,038 | 3 | $0.000157 | 3 s |
| ツール無し 1 ターン（Hancho ルート、CLAUDE.md 同梱） | 3,040 | 3 | $0.000458 | 3 s |
| ツール 2 回の小タスク | 3,938（cached 2,304） | 222 | $0.000385 | 5 s |
| 外部ワーカー委譲 | 154,708 | — | $0.006882 | 185 s |
| タスク＋カード＋BT 生成 | 151,034（cached 129,280） | 3,179 | $0.005558 | 42 s |
| 本調査セッション（51 ターン、v4-pro） | 1,976,826（cached 1,902,976 = 96%） | 26,594 | $0.032740 | 12 min |

- 固定オーバーヘッド: 約 1,040 トークン（プロジェクト外）、約 3,040 トークン（Hancho ルート。CLAUDE.md 6,770 バイトぶんが +2,000 程度）
- ターンあたりの伸び: 小タスクで約 1,450 トークン/呼び出し。`help --json` の全量やコマンド出力をコンテキストに積むことが支配的
- キャッシュ率が高いほど安い（本セッションは 96% キャッシュで 1.98M 入力が $0.033）

#### 累計入力の分解（タスク＋カード＋BT 生成の実測）

| ターン | コンテキスト | 累計入力 | cached |
|---|---|---|---|
| 1 | 1,214 | 1,214 | 0 |
| 2 | 12,745 | 13,959 | 0 |
| 3 | 13,415 | 27,374 | 12,672 |
| 5 | 16,595 | 57,775 | 39,680 |
| 8 | 18,595 | 112,126 | 91,904 |
| 10 | 20,041 | 151,034 | 129,280 |

- コンテキストのピークは約 20,000 トークン。151,034 は **10 ターン分の「毎ターン全文を送り直す」積算**であり、1 回の呼び出しで 15 万を送っているわけではない。
- キャッシュ率 86% で実課金 $0.005558。タスクごとに新しいセッションなのでタスク間で積み上がらない（`-c` で継続した場合のみ累積する）。
- 1 ターンあたり約 15,000〜20,000 の入力が積まれるため、**コストはターン数に比例**する。削減は無駄ターンの除去がいちばん効く。
- 外部ワーカー委譲の実測は 10 ターン中 3 ターンがガード由来（`&&` 拒否 → 120 秒ハング → `kill` → `-EncodedCommand` で成功）。ガードを直せば 6〜7 ターン、累計 9〜10 万・実課金 $0.004 程度の見込み。
- 1 ターン目から 2 ターン目で 1,214 → 12,745 に跳ねるのは `help --json` の全量投入による。サブコマンド別ヘルプか、定型 JSON の最小例をプロンプトに置けば毎タスク 1〜2 万トークン減らせる。

### 8.5 判定

- **Supervisor フロントエンド: 可**。`-p` / `--json` で Hancho と協調でき、外部ワーカーの起動・待機・結果取得、タスク／指示カード／BT の生成まで到達した。
- 実用化には次の 3 点が必要:
  1. 環境ヘッダのシェル誤表示（4.1）の修正。試行錯誤の主因で、委譲タスクでも同じ回り道をした。
   - 追記: 連鎖コマンドのガードは一貫していない。`echo a; echo b`、`echo a && echo b`、パイプ、`cmd /c "echo a & echo b"` は登録が通るのに、`powershell -Command "Start-Sleep -Seconds 1; Write-Output x"` は拒否される（引用符内の複数文を検査しているらしい）。判定基準を明文化するか、`bt validate` と同じ場所で検証するのが望ましい。
  2. `help --json` が巨大でコンテキストを圧迫する。プロンプトに「1 ジョブ 1 コマンド」「`;` / `&&` 禁止」「複雑な PowerShell は `-EncodedCommand`」を明記する。
  3. BT leaf のコマンドを `bt validate` / 登録時に検証し、`Chained command detected` を実行前に返す（設計は 9.2）。
- **Worker フロントエンド: プロセスとしては可、構造化イベントは未対応**。`adapters/freehand.json` を足せば `worker stream` と GUI のツール表示が可能になる見込み。

## 9. Supervisor と Hancho の契約を揃える（設計案。9.1 は実施済み）

### 9.1 実施済み: スキルを FreeHand から見える場所に置き、分割した

- `skills/hancho/SKILL.md`（46 KB）を **5.2 KB の目次**にし、本文は `skills/hancho/reference/` へ 6 分割（EN と JA で 12 ファイル）。
<<<<<<< HEAD
- FreeHand のスキル探索は `~/.freehand/skills`、`<repo>/.agents/skills`、`<repo>/.freehand/skills` のみ（`session.py:1013-1020`）。`skills/` は対象外だったため、`.agents/skills/hancho/SKILL.md`（798 B、description 343 文字）を追加して `freehand skills` で認識されることを確認した。
- 目次には「投入前に `reference/02-supervisor-rules.md` を読む」と明記し、1 ジョブ 1 コマンド・必須フィールド・結果ファイル形式・成功条件・ポーリング禁止という契約へ最短で到達できるようにした。
- description は FreeHand が 500 文字で切り詰めるため、555 → 343 文字（JA は 195 文字）に短縮し、3 つの `SKILL.md` で同じ文面にした。`README.md` / `README-ja.md` のスキル節に FreeHand の探索場所と junction 手順を追記した。
- 検証: 分割前の非空行がすべて残っていること（欠落 0 行）、コードフェンスが各ファイルで閉じていること。

### 9.2 実施済み（Hancho 側）: 書く前に検証する（`--dry-run` と検証の統一）

> 追記（2026-12-06、stable 0.10.13）: 以下のうち `taskqueue add --dry-run`（CLI / IPC / MCP）と `bt validate` / `bt register` / `bt start` の leaf `command` 検証は実装した。詳細と残項目は `doc/20261206-review.md` の 11 章を参照。FreeHand 本体の 4.1〜4.5 は `tools/freehand` がある `main` 側の作業。
=======
- FreeHand のスキル探索は `~/.freehand/skills`、`<repo>/.agents/skills`、`<repo>/.freehand/skills` のみ（`session.py:1013-1020`）。`skills/` は対象外だったため、`.agents/skills/hancho/SKILL.md`（817 B、description 376 文字）を追加して `freehand skills` で認識されることを確認した。
- 目次には「投入前に `reference/02-supervisor-rules.md` を読む」と明記し、1 ジョブ 1 コマンド・必須フィールド・結果ファイル形式・成功条件・ポーリング禁止という契約へ最短で到達できるようにした。
- 検証: 分割前の非空行がすべて残っていること（欠落 0 行）、コードフェンスが各ファイルで閉じていること。

### 9.2 実施済み（Hancho 側）: 書く前に検証する（`--dry-run` と検証の統一）

> 追記（2026-12-06、stable 0.10.13）: 以下のうち `taskqueue add --dry-run`（CLI / IPC / MCP）と `bt validate` / `bt register` / `bt start` の leaf `command` 検証は実装した。詳細と残項目は `doc/20261206-review.md` の 11 章を参照。FreeHand 本体の 4.1〜4.5 は `tools/freehand` がある `main` 側の作業。
>>>>>>> origin/stable

詳細設計は `doc/20261206-review.md`（チェーンガード統一と投入前検証の設計）を参照。

**目的**: 「投入してから怒られる」をやめ、キューを汚さずに 1 ターンで自己修正させる。ガードの判定が経路によって違う問題（8.2 追記）も同時に解消する。

**追加するコマンド**
- `taskqueue add --dry-run`: 何も登録せず、正規化した計画・警告・推定秒数を返す。
- `bt validate` の拡張: 現在はノード構造だけを見る。leaf の `command` に登録時と同じ検証を適用し、ノードパス付きで返す。
- `direction add --dry-run`: カード本文と付随ジョブを検証して返す。

**返す形（案）**

```json
{
  "ok": false,
  "dryRun": true,
  "jobs": [
    {"id": "write", "command": "powershell -NoProfile -File write.ps1",
     "dependsOn": [], "timeoutSec": 60, "success": {"filesNewer": ["out.txt"]}}
  ],
  "warnings": [
    {"code": "chained-command", "job": "verify", "detail": "operator ';' at position 42",
     "fix": "split into two jobs, or move the script into a .ps1 and call it with -File"},
    {"code": "missing-success-check", "job": "verify"},
    {"code": "summary-not-english", "job": "write"}
  ],
  "estimateSec": 120
}
```

**検査項目**
1. 連鎖コマンド（`;` `&&` `&` `||` 改行）— すべての経路で同一判定にする
2. 待ちループ（`while` + `Start-Sleep` / `goto` ループ）
3. 必須フィールド（`id` / `command` / `summary` / `timeoutSec`）
4. 成功条件の有無（`exitCode` だけなら警告）
5. `summary` / `title` / カード本文の英語
6. 依存の循環、`id` の重複、未知の `dependsOn`

**実装箇所の当たり**
- 判定本体: `src/chain_guard.cpp`（Windows）/ `src/chain_guard_posix.cpp`
- 呼び出し: `src/taskqueue.cpp:4584`（add）、`5797` / `6131`（update / supersede）、`src/ipc_server.cpp:1447` / `2241`（start 系）
- `bt validate` は `src/taskqueue*.cpp` の検証関数に leaf の command 検査を足す形。

**期待効果**
- 外部ワーカー委譲で使った無駄な 3 ターン（`&&` 拒否 → 120 秒ハング → `-EncodedCommand` で回避）が不要になる。1 タスク 6〜7 ターン、累計 9〜10 万トークンの見込み（8.4）。
- `launchFailed`（実行時）が validate 時点に前倒しされ、BT が「valid なのに動かない」状態を防げる。

### 9.3 併せて検討: コマンドを文字列ではなく型で渡す

- `{"argv": ["powershell", "-NoProfile", "-File", "verify.ps1"]}` の形を `command` と併存させる。引用符崩れとガードの誤検出が構造的に消える。
- あるいは MCP の `taskqueue_add` / `bt_register` / `bt_validate` を FreeHand から使う（`freehand mcp add`）。文字列を組まないので、同じ事故が起きない。
