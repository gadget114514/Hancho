# FreeHand Supervisor Edition — Hancho 連携で不足している機能

- 日付: 2026-12-06
- 対象: `tools/freehand`（FreeHand 0.1.2 の Windows / Hancho フォーク）
- 目的: supervisor LLM のうち **プロセス管理と判断** だけを FreeHand に任せ、実行・監視・再試行は Hancho に委譲する構成を成立させるために、いま足りない機能を列挙する。

## 1. 前提とする役割分担

```text
User
  │ 対話 / -p
  ▼
FreeHand（supervisor）      計画・判断・差配・結果の要約・次の一手
  │ hancho-cli.exe / Hancho MCP
  ▼
Hancho                      プロセス、キュー、BT、タイムアウト、再試行、ログ、メモリ
  │
  ▼
worker（LLM CLI / ビルド / テスト）
```

FreeHand には「実行そのもの」を持たせない。軽い調査だけシェルで行い、長い処理は Hancho に投入して待つ。この分担を前提に、現状で足りないものを挙げる。

## 2. 実測で確認できたこと（2026-12-06）

環境: Windows 11 / Python 3.13.14 / OpenCode Go（openai-chat）/ データディレクトリ `D:\wsgit\Hancho\.hancho-fh`。

| 経路 | 結果 | 証跡 |
|---|---|---|
| FreeHand 単体（Windows） | 起動できる（対話 TUI と `-p` の両方） | バナーにモデル・API・作業ディレクトリが出る |
| Hancho CLI | `task create` → `start --wait` → 出力取得まで成功 | task_2 / proc_2 / exit 0 / `hello-from-freehand` |
| Hancho MCP | `task_create` → `start_process`（wait）→ 出力取得まで成功 | task_3 / proc_3 / exit 0 / `hello-from-freehand-mcp` |
| `--model` | `-p`、対話の新規起動、`--resume` のいずれも指定値（`deepseek-v4.1-flash`）で動いた | セッション config とバナーで確認 |
| 既定モデル | `--model` を付けない実行は接続既定の `deepseek-v4-pro` を使い、OpenCode が HTTP 403（Model access is disabled）で拒否 | session 20261206-170938-a0184f |

`--model` を付けた実行が v4-pro に落ちる事象は、上記の 3 経路では再現しなかった。403 が出たのは `--model` なしの実行であり、**接続既定モデルが無効なまま残っていること**が実体である（S-11 参照）。

## 3. 不足している機能

優先度: **P0** = これがないと supervisor として実用にならない / **P1** = 実用になるが毎回痛い / **P2** = あると良い。

| ID | 区分 | 不足しているもの | いま起きること | 案 |
|---|---|---|---|---|
| S-01 | 常駐・イベント駆動 | Hancho のジョブ／BT 完了や `escalate` で FreeHand を起こす仕組み | FreeHand は 1 メッセージ 1 ターンで終わる。長いジョブを投げたら人がもう一度話しかけるまで何もしない。「supervisor」というより「都度呼ぶ相談役」 | `freehand supervise --data-dir <d> [--task <id>]`: `taskqueue_wait` / `bt wait` を監視し、変化（完了・失敗・escalate・triage 追加）でターンを開始。作業が尽きたら終了。`-p` の単発モードは残す |
| S-02 | 状態の要約 | 毎ターン最初に渡す Hancho の圧縮ダイジェスト | モデルが `task_show` / `taskqueue_list` / `bt list` / `triage_list` を毎回叩き、JSON を読み比べる。ターンとトークンを浪費し、見落としも起きる | FreeHand 側のヘルパー（例: `freehand hancho brief`）が既存の CLI / MCP 出力から open task、running/blocked/failed job、BT の現在ノード、未処理 triage、直近の失敗クラスを 1 ブロックに圧縮し、毎ターン注入する。Hancho の出力形式は変えない |
| S-03 | MCP（Windows） | JSON 引数をそのまま渡せる呼び出し方 | `mcp.note()` は `call <server> <tool> '<JSON>'` を案内するが、PowerShell 5.1 はネイティブコマンドへ渡す二重引用符を落とすため失敗する。さらに PowerShell のパイプは BOM 付き UTF-8 になり `-`（stdin）も JSON エラーになる。実測ではモデルが一時ファイル＋`cmd /c ... - < file` に自力で逃げた | `--arg key=value` の繰り返し、`@file` / `--json-file` の受け付け、BOM の除去（`utf-8-sig`）、`call` の引数なし時の明示エラー。案内文も PowerShell 前提に直す |
| S-04 | MCP | 呼び出しごとのタイムアウト | `mcp.py` の `TIMEOUT_S = 120` 固定。Hancho の `taskqueue_wait`（長ポーリング）、`run_agent`、`wait_process` の `wait_ms` が 120 秒を超えると FreeHand 側で切れる | サーバー設定とツール単位の timeout、`--timeout`、待機系ツールの既定延長。bash 側の `timeout_s`（既定 120、最大 86400）と揃える |
| S-05 | MCP | Windows での常駐接続 | `PersistentClient` は `persistent` かつ `AF_UNIX` がある場合だけ。Windows では毎回 Hancho の MCP サーバー（＝コア）を起動するため遅く、「multiple Hancho cores」状態も作りやすい | Windows は名前付きパイプで常駐、またはセッション中 1 プロセスを保持。少なくとも同一セッション内で MCP サーバーを再利用 |
| S-06 | スコープ | プロジェクト別の MCP サーバー定義 | `mcp_servers` は `~/.freehand/config.json` のユーザー設定のみ（リポジトリからは追加できない）。Hancho は data-dir をプロジェクトごとに固定したいので、プロジェクトをまたぐと別インスタンスを見る | 信頼済みプロジェクトの `.freehand/mcp.json` を許可（`AGENTS.md` と同じ trust 判定）。または `.hancho` を検出して `--data-dir` を自動で埋める |
| S-07 | 安全 | 破壊的操作の承認 | `kill_process` / `taskqueue cancel` / `bt cancel` / `power shutdown` をモデルがそのまま実行できる。`pre_bash_hook` は bash 専用で MCP 呼び出しには効かない | MCP ツール単位の allow/deny と、危険操作だけ確認を挟むポリシー。少なくとも supervisor 用の既定 deny リスト |
| S-08 | コスト | worker の使用量の集約 | `run_agent` が使ったワーカーの tokens / cost は Hancho 側の記録にしかなく、FreeHand のメーターに出ない | ターン末か `freehand status` に `hancho usage` の 1 行サマリを併記 |
| S-09 | プロンプト | Hancho の使い方の規約 | `prompt.md` は「hancho-cli.exe が使える、`help --json` を見ろ」だけ。task を先に作る、1 ジョブ 1 コマンド、待つ（ポーリングしない）、summary は英語、結果は末尾だけ読む、失敗は `why` → `retry`、の手順が無い | `skills/hancho` を FreeHand 用に短縮した supervisor skill を同梱し、`<skills>` として自動で見せる。長い説明は skill 側に置き、prompt は 1 行追加に留める |
| S-10 | コンテキスト | 大きい JSON の扱い | `tool_output_max_chars = 40000` で中央が省略される。`taskqueue_list` や `process list` はすぐ超え、失敗ジョブの必要部分が消えることがある | FreeHand 側で CLI / MCP の JSON を必要なフィールドだけに絞る（brief 変換）。Hancho の出力形式は変えない |
| S-11 | モデル | 既定モデルの検証と `--model` の優先の保証 | 接続既定が無効でも起動でき、最初の API 呼び出しで 403。`--model` を付ければ動くが、付け忘れると毎回失敗する | 起動時に `/v1/models` か保存済みモデル一覧と突き合わせ、無効なら候補を表示して終了（または自動で有効なものへ）。`--model` が接続既定・`model_defaults`・再開セッションのいずれより優先されることをテストで固定 |
| S-12 | エラー | `ok:false` の解釈 | Hancho は `{ok:false, error, hint}` を返すが、FreeHand には exit code と生 JSON が渡るだけ。モデルが毎回読み解く | `ok:false` を「次の一手」に変換する薄いラッパー（`hancho.cmd`）と、失敗クラス別の定型文 |
| S-13 | 記憶 | セッション開始時のメモリ参照 | `memory_search` / `memory_brief` はモデル任せ。同じ失敗を何度も調べ直す | セッション開始時（またはタスク開始時）に `memory_brief` を 1 回だけ自動で引いて context に入れる |
| S-14 | 観測 | MCP サーバーの状態 | 起動失敗や stderr は呼び出しが失敗してからしか見えない | `freehand mcp ping/status`、サーバー stderr のログ保存、起動失敗時の切り分け表示 |
| S-15 | 復旧 | data-dir の固定と表示 | コアが複数あると CLI が曖昧になる。FreeHand 側はどれを見ているか分からない | 起動時に解決後の data-dir を表示し、曖昧なら停止。セッション config に焼き込む |
| S-16 | 並列 | 複数ジョブを投げて 1 回だけ待つ定型 | 1 ターン内で逐次 `start --wait` すると並列化できない | 「N 件を `--no-wait` で投入 → `taskqueue wait` 1 回」を skill とヘルパーで定型化 |
| S-17 | 再開 | 再開時の状態復元 | `--resume` しても Hancho の現在状態は自分で読み直す必要がある | resume 時に S-02 のダイジェストを自動注入 |

## 4. 優先順位

1. **S-01**（常駐・イベント駆動）: これが無いと「supervisor」にならない。
2. **S-03 / S-04 / S-05**（MCP の Windows 対応）: MCP 経由を実用にする最低条件。
3. **S-02 / S-09 / S-11**（ダイジェスト・規約・既定モデル）: 毎ターンの品質と安定性。
4. **S-06 / S-07 / S-10**（スコープ・安全・出力サイズ）。
5. 残り（S-08, S-12〜S-17）。

## 5. 受け入れ基準（案）

- `freehand -p` の 1 セッションで「タスク作成 → 依存付きジョブ 2 本 → 待機 → 失敗を `why` で確認 → `retry` → 完了 → `task close`」まで到達し、Hancho 側に task / job の記録が残る。
- 5 分を超える `taskqueue_wait` / `run_agent` が FreeHand 側のタイムアウトで切れない。
- PowerShell 5.1 で JSON 引数をそのまま渡せる（一時ファイル・`cmd /c` への回避が不要）。
- ジョブ完了で人が話しかけなくても次のターンが始まる（S-01）。
- 接続既定モデルが無効なとき、最初の API 呼び出しではなく起動時に分かる（S-11）。

## 6. 実装メモ（触る場所）

| 場所 | 関係する項目 |
|---|---|
| `src/freehand/mcp.py`（`TIMEOUT_S`, `open_client`, `note`, `Client.call`） | S-03, S-04, S-05, S-14 |
| `src/freehand/cli.py`（`cmd_mcp`, `run_print`, `run_interactive`） | S-01, S-03, S-11, S-15 |
| `src/freehand/session.py`（`new_config`, `context_block`） | S-02, S-06, S-09, S-13, S-17 |
| `src/freehand/runtime/agent.py`（`tool_bash`, `tool_output_max_chars`） | S-04, S-10 |
| `src/freehand/prompt.md` / `skills/` | S-09, S-16 |
| 新規 `src/freehand/hancho_brief.py` など（FreeHand 側） | S-02, S-10 の圧縮・絞り込み |

## 7. 未決事項

- S-01 の「ターンを起こす」条件をどこまでにするか（完了のみ / 失敗 / escalate / triage 追加 / 一定時間ごと）。
- S-06 でプロジェクト側に MCP 定義を許すか（セキュリティ上与えたくない場合は、data-dir を環境変数で固定する運用にする）。
- S-07 の危険操作を「確認」にするか「禁止」にするか。
- S-05 を名前付きパイプで実装するか、セッション内で 1 プロセスを使い回す方式にするか。
## 8. どちらを直すか（担当の切り分け）

**すべて FreeHand 側で直す。Hancho は変更しない。** Hancho の CLI / MCP / 待機の意味・出力形式・既定値はそのまま使い、FreeHand のアダプタ（引数処理、時間、圧縮、プロンプト、ターン制御）で吸収する。

| ID | 直す場所（FreeHand） | Hancho を変えずにどう実現するか |
|---|---|---|
| S-01 | `cli.py` に `supervise` ループ | 既存の `taskqueue_wait` / `bt wait` を待ち、変化があったらターンを開始する。Hancho 側の拡張は不要 |
| S-02 | 新規ヘルパー（例: `hancho_brief.py`） | 既存の `task_list` / `taskqueue_list` / `bt list` / `triage_list` / `usage` を FreeHand が呼び、1 ブロックに圧縮して注入する |
| S-03 | `mcp.py` の引数処理・BOM 除去・案内文 | Hancho のプロトコルは正しい。クライアント側だけで直せる |
| S-04 | `mcp.py` の `TIMEOUT_S` と呼び出し単位の設定 | Hancho の待機既定値はそのまま。FreeHand の待ち時間を延ばす |
| S-05 | 常駐トランスポート（名前付きパイプ / セッション内再利用） | Hancho は既に stdio MCP サーバー。FreeHand 側の起動方法だけ変える |
| S-06 | プロジェクトスコープの MCP 定義の読み込み | Hancho の data-dir の決め方はそのまま。FreeHand が設定を探す範囲を広げる |
| S-07 | MCP ツール単位の allow/deny と確認 | 呼ぶ前に FreeHand が判断する。Hancho は変更不要 |
| S-08 | `hancho usage` を読んでメーターに併記 | Hancho は既に usage を記録している。読むだけ |
| S-09 | `prompt.md` / `skills/` の Hancho 規約 | Hancho の `help --json` を参照する文章を FreeHand 側に置く |
| S-10 | CLI / MCP の JSON を必要なフィールドだけに絞る | Hancho の出力形式は変えず、FreeHand が受け取った後に絞る |
| S-11 | 既定モデルの検証と `--model` 優先のテスト | Hancho は無関係 |
| S-12 | `ok:false` を次の一手に変換するラッパー | Hancho の JSON 形式はそのまま読む |
| S-13 | セッション開始時の `memory_brief` 呼び出し | 既存の MCP ツールを呼ぶだけ |
| S-14 | `mcp ping` / サーバー stderr の保存 | Hancho 側の変更なし |
| S-15 | data-dir 解決結果の表示と固定 | Hancho の挙動（曖昧ならエラー）は正しい。表示と固定だけ FreeHand 側 |
| S-16 | skill とヘルパー（N 件投入 → 1 回待つ） | 既存の `--no-wait` と `taskqueue wait` の組み合わせ |
| S-17 | resume 時のダイジェスト注入 | 既存のダイジェスト（S-02）を再利用 |

まとめ: 17 件すべて FreeHand 側。`--model` と MCP の Windows 問題も FreeHand 側。Hancho のリポジトリには手を入れない（ビルド・リリースも不要）。

## 9. PowerShell の扱い（2026-12-06）

- **PowerShell 7 以上を必須**にした。`wincompat.find_pwsh()` が `pwsh` を PATH、`%LOCALAPPDATA%\Programs\pwsh`、`%ProgramFiles%\PowerShell\7` の順に探し、`$PSVersionTable.PSVersion.Major` が 7 以上かを確認する（1 プロセス 1 回だけ）。見つからなければ bash ツールは理由付きのメッセージを返す。PowerShell 5.1 は使わない。
- **`>` / `>>` は UTF-8（BOM なし）に固定**した。シェル起動時に `$PSDefaultParameterValues['Out-File:Encoding'] = 'utf8NoBOM'`（Set-Content / Add-Content も同様）と `[Console]::OutputEncoding` / `$OutputEncoding` を設定する。実測で `echo hello > file` が `68 65 6c 6c 6f 0d 0a` になることを確認。
- ツール出力の読み取りは BOM を見て UTF-16 / UTF-8 を切り替え、改行は LF に正規化する（`runtime/agent.py` の `decode_shell_output`）。PS7 では UTF-8 なので通常はそのまま。
- インライン JSON は PS7 ならそのまま渡せる。`--json-file` はシェルが引用符を壊す場合の保険として残す。
- `true` / `false` / `tail` など POSIX コマンドは無いため、それ前提の上流テストは Windows では skip。
- テストでは `TERM` / `COLORTERM` / `FORCE_COLOR` / `CLICOLOR_FORCE` / `CLICOLOR` を外す（prompt_toolkit の Win32 判定と Rich の色付けを安定させるため）。
- MCP の常駐は Windows では名前付きパイプ。`multiprocessing.connection` は `\\.\pipe\...` の完全なパスを要求するため、`mcp._pipe_address()` をその形式にした。

## 10. MCP クライアントの追加機能（2026-12-06）

1〜5, 8, 9 を FreeHand 側に実装した（Hancho は未変更）。

| # | 機能 | 実装 |
|---|---|---|
| 1 | 進捗とキャンセル | `tools/call` に `progressToken` を付け、`notifications/progress` を `--progress` で表示。待機が切れた／Ctrl+C では `notifications/cancelled` を送る |
| 2 | 並列呼び出し | `freehand mcp call-many --file calls.json --parallel N`。呼び出しごとに新しいサーバープロセスを使う（常駐の直列化を避ける） |
| 3 | イベント購読 | 通知を `Client._notification` で処理（progress / tools/list_changed / その他は stderr へ） |
| 4 | 結果の整形 | `--json`、`--fields a,b.c`、`--max-bytes N` |
| 5 | リトライ | `call --retries N`（既定 2）。トランスポート失敗のみ再試行し、指数バックオフ |
| 8 | ツール一覧のキャッシュ | `~/.freehand/mcp/tools-<name>-<sig>.json` に 5 分キャッシュ。`tools --refresh` で取り直し、`notifications/tools/list_changed` で無効化 |
| 9 | プロジェクト別サーバー | `<project>/.freehand/mcp.json`（`{"mcp_servers": {...}}` またはマップそのもの）。信頼済みフォルダのみ有効で、ユーザー設定より優先 |

| 6 | resources / prompts / roots / sampling | `mcp resources` / `templates` / `read` / `prompts` を追加。`roots/list` には作業ディレクトリを返し、`sampling/createMessage` はハンドラがある場合だけ応答（CLI では未設定なので -32601） |

残り: 7（HTTP の GET ストリーム・再開・OAuth）は未対応。
