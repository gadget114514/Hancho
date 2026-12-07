# FreeHand (Hancho Supervisor Edition) 設計書

## 1. 概要と目的

本書は、Microsoft FreeHand を `tools/freehand` にフォークし、**Windows 上で Hancho を手足として駆動する CUI 専用の Supervisor LLM** として動作させるための設計を定める。

- **位置づけ**: Claude Code / OpenCode などの外部エージェントに代わる、FreeHand 思想（最小プロンプト・1 ツール・自己コンテキスト編集・メータ）に基づく **Supervisor LLM ハーネス**。
- **対象範囲**: **CUI のみ**（対話型 TUI および `-p` ヘッドレス実行）。Web UI（`server.py` / `web/`）、Desktop アプリ（`desktop/`）、ブラウザ用ターミナル（`terminals.py`）は除外する。
- **UI 統合なし**: Supervisor との対話はターミナル（CUI）で行い、Hancho が管理する裏方のプロセス・キュー・BT・ワーカーは既存の `HanchoDashboard.exe` / `HanchoTerm.exe` で監視する。Hancho 本体（C++）への UI 統合は行わない。

---

## 2. アーキテクチャと役割分担

```text
User (Terminal / CUI)
  │ 対話 / プロンプト (-p)
  ▼
FreeHand Supervisor (tools/freehand)
  │ - 最小プロンプト (prompt.md)
  │ - 自己編集可能な transcript.json
  │ - ターンごとのメータ (tokens / cost / elapsed)
  │ - 唯一のツール: shell (コマンド実行 + timeout_s)
  ├──► 軽い調査・単発コマンド (rg, git status, python 等) ──► 直接実行
  └──► 長期・並列・委譲タスク (ビルド, テスト, キュー, BT, run_agent)
         │ hancho-cli.exe 経由で委譲
         ▼
       HanchoCore (既存のプロセス管理・ConPTY・キュー・BT)
         ▼
       Worker プロセス / 外部 LLM CLI (claude, opencode, codex 等)
```

### 設計原則

1. **ツールは 1 つだけ（MCP ツール群をモデルに渡さない）**
   - Hancho の MCP ツール群を大量にツールスキーマへ載せると、コンテキスト消費と手順拘束が増え、FreeHand の強みが失われる。
   - モデルに公開するツールは **シェル実行 1 本** のままとし、`prompt.md` に **`hancho-cli.exe`（`hancho-cli.exe help --json` で仕様参照可能）が利用できる** というランタイムの事実だけを最小限に記述する。
2. **軽量実行と Hancho 委譲の使い分けはモデルに任せる**
   - 毎回の小さな `rg` やファイル確認まで IPC 経由にするとレイテンシが増えるため、軽いコマンドは Supervisor のシェルで直接実行し、長時間ジョブ・依存関係のあるキュー・BT・別エージェント呼び出し（`run_agent`）を Supervisor の判断で `hancho-cli.exe` に投げる。

---

## 3. フォーク構成（`tools/freehand`）

オリジナルから CUI 動作に必要なファイルのみをフォークし、Web / Desktop 関連を除外する。

- **残すもの**:
  - `pyproject.toml`, `LICENSE`, `THIRD_PARTY_NOTICES.md`
  - `src/freehand/`: `cli.py`, `tui.py`, `ui.py`, `control.py`, `session.py`, `snapshots.py`, `inputs.py`, `hooks.py`, `mcp.py`, `meter.py`, `export.py`, `gitflow.py`, `limits.py`, `stats.py`, `style.py`, `suggestions.py`, `usercommands.py`, `connections.py`, `copilot_bridge.py`, `brand.py`, `modelicons.py`, `modelmetadata.py`, `prompt.md`, JSON/LICENSE アセット
  - `src/freehand/runtime/`: `agent.py`, `providers.py`, `auth.py`, `compaction.py`, `progress.py`, `shellenv.py`, `calltrace.py`, `copilot.py`
- **除外したもの**:
  - `desktop/`, `src/freehand/web/`, `src/freehand/integrations/`, `server.py`, `daemon.py`, `workbench.py`, `workbench_state.py`, `terminals.py`, `terminal_child.py`, `terminal_theme.py`, `html_preview.py`

---

## 4. Windows / Hancho 対応の改修仕様

オリジナルの POSIX 依存箇所を Windows で安全に動作するよう置き換える。

### 4.1 ファイルロック（`fcntl.flock` の置換）
- **対象**: `runtime/agent.py`（`_session_lock`）、`runtime/auth.py`、`control.py`、`session.py`、`snapshots.py`
- **方針**:
  - Windows 環境（`os.name == "nt"`）では `msvcrt.locking` を用いた排他/非ブロッキングロック、または共通ヘルパ（`runtime/winlock.py` 等）を用意して統一的に扱う。
  - ロック対象ファイルが空（0 バイト）の場合に `msvcrt.locking` が失敗しないよう、先頭 1 バイトをロックする（必要に応じて 1 バイト書き込む）。

### 4.2 シェル実行とプロセスツリー終了
- **対象**: `runtime/agent.py`（`tool_bash` / `cancel` 時の kill）、`inputs.py`（`stop_shell`）
- **シェル選択**:
  - Windows では `bash`（Git Bash / WSL）を強制せず、PowerShell（`pwsh` があれば優先、なければ `powershell.exe -NoProfile -NonInteractive -Command`）または環境に応じたシェルで実行する。
  - ツール名自体はモデルの学習済み知識と互換性を保つため `bash`（または `shell` 相当の説明で `bash` 名を維持）とし、description で Windows 環境（PowerShell）で動作する旨を明記する。
- **プロセスツリー終了**:
  - `start_new_session=True` / `os.killpg(pid, SIGKILL)` は Windows では使えないため、`creationflags=subprocess.CREATE_NEW_PROCESS_GROUP` で起動し、タイムアウト・キャンセル・`Ctrl+C` 時には `taskkill /F /T /PID <pid>` で子プロセスツリーごと確実に終了させる。

### 4.3 CUI 専用化（`cli.py` / `pyproject.toml`）
- `cli.py` から `web` サブコマンドを無効化（または削除）し、CUI エントリポイント（対話 TUI / `-p` ヘッドレス / `login` / `sessions` / `config` / `mcp` 等）のみを提供する。
- `pyproject.toml` の `package-data` から `"web/*"` を削除し、`Operating System :: Microsoft :: Windows` を追加する。

### 4.4 Supervisor 用プロンプト（`src/freehand/prompt.md`）
FreeHand の約 200 語という最小規模を保ちつつ、Windows + Hancho 前提の記述に更新する：
- ツールは Windows シェル（PowerShell）で実行されること。
- `hancho-cli.exe` が利用可能であり、長時間のビルド/テスト、依存関係付きタスクキュー、Behavior Tree、他エージェントへの委譲（`run_agent`）に使えること（詳細は `hancho-cli.exe help --json` で確認できること）。
- `transcript_path` による自己コンテキスト編集と、毎ターンのメータ行の仕様はオリジナルのまま維持する。

### 4.5 OpenCode Zen API 直叩き対応
OpenCode のハーネス（CLI）を介さず、FreeHand の強みを維持したまま OpenCode Zen API を直接呼び出せるよう、`session.py`（`SERVICES`）、`cli.py`（`KEY_SERVICES`）、`modelmetadata.py`（`HOST_PROVIDERS`）に以下のプリセットを追加する（認証キーは環境変数 `OPENCODE_API_KEY` または `auth.json`）：

| プリセット名 | プロトコル | `api_base` | 用途 |
|---|---|---|---|
| `opencode` | `openai-chat` | `https://opencode.ai/zen/v1` | OpenAI Chat Completions 互換（汎用） |
| `opencode-responses` | `openai-responses` | `https://opencode.ai/zen/v1` | OpenAI Responses API（GPT 系） |
| `opencode-claude` | `anthropic` | `https://opencode.ai/zen` | Anthropic Messages API（Claude 系） |
| `opencode-go` | `openai-chat` | `https://opencode.ai/zen/go/v1` | OpenCode Go（Chat Completions 互換） |
| `opencode-go-responses` | `openai-responses` | `https://opencode.ai/zen/go/v1` | OpenCode Go（Responses API） |
| `opencode-go-claude` | `anthropic` | `https://opencode.ai/zen/go` | OpenCode Go（Anthropic Messages API） |

### 4.6 テスト用 OpenCode CLI プロバイダ（`--provider opencode-cli`）
API キーを持たない環境でのテスト用として、`providers.py` に `OpenCodeCli`（`opencode-cli`）プロバイダを用意する。
- ローカルの `opencode run --format json` を `OPENCODE_PERMISSION='{"*":"deny"}'` 付きで呼び出し、OpenCode 側のツール実行を無効化したうえで推論テキストとトークン使用量を取得する。
- `uv run freehand --provider opencode-cli [-m provider/model] -p "..."` で認証なしに動作テストが可能。

---

## 5. 実行方法（予定）

```powershell
cd D:\wsgit\hancho\tools\freehand
uv sync
uv run freehand --help
uv run freehand login
uv run freehand -p "Inspect the repo status"
```

### 4.7 秘匿情報の伏字（redact）

ツール出力に混ざった鍵・トークンが、モデルの文脈・journal・画面に残り続けるのを防ぐ。

- **設定**: `~/.freehand/config.json` の `redact`
  - `true`（既定）: 下の既定ルール
  - `false`: 無効
  - `[{"pattern": "<正規表現>", "replace": "<置換後>"}]`: 独自ルール（文字列だけ書いた場合は `[redacted]`）
- **既定ルール**（`runtime/redact.py`）

| 対象 | 置換 |
|---|---|
| `sk-…` / `sk-ant-…` | `[redacted-key]` |
| `ghp_…` / `gho_…` / `ghs_…` など GitHub トークン | `[redacted-token]` |
| `AKIA…`（AWS アクセスキー） | `[redacted-key]` |
| `Bearer …` | `Bearer [redacted]` |
| PEM 秘密鍵ブロック | `[redacted-private-key]` |

- **適用箇所**
  - `Agent.tool_bash()` の出力（モデルへ返す直前、journal へ書く前）
  - `Agent.journal()` の全文字列フィールド
  - `!command` の共有文（`ui.shell()`。モデルに渡る方だけ）
- **適用しない箇所**（意図的）
  - `log/outputs/tNNN_cM.txt` の生出力（人が読めるように残す）
  - モデルが組み立てたコマンド文字列、ユーザーの発言
- **実装**: `runtime/redact.py` の `compile_rules` / `apply`、`Agent.redact()`、`DEFAULT_CONFIG["redact"] = True`
- **検証**
  - 単体: 5 ルールの置換、`redact: false` で無効化
  - 実 API: `echo sk-ant-ABCDEFGHIJKLMNOPQRSTUV1234567890` → ツール結果は `[redacted-key]`、journal に生の値は 0 件
- **限界**: パターンに合わない秘密は通る。セキュリティ境界ではなく利便。生出力に秘密が入った場合は `log/outputs` の該当ファイルを削除する

### 4.8 実行中の即時送信（Alt-M）

- **背景**: 実行中の Enter はメッセージを「次のステップ」に積むだけで、Esc は停止のみ。「今すぐ送る」経路が無かった。
- **挙動**: Alt-M で入力中の文を即時送信する。モデルが動いていれば、現在のターンを `interrupt()`（実行中コマンドを kill、応答を abort）してから、その文を次のターンとして送る。
- **実装**: `tui.py` の `escape m` バインド、`ui.py` の `send_now()` と `self.urgent`、ターン終了時の引き継ぎ（`start_turn` の `work()` の終端）。
- **制約**: 画像付きメッセージは不可。実行中ツールの結果は失われる（Claude Code の即時送信と同じ性質）。
