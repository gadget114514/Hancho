## よくある失敗

- コマンドを連結する（`cmd1 && cmd2`）→ 拒否される。ジョブを分けて `dependsOn`。
- `summary` か `timeoutSec` を忘れる。
- ループでポーリングする → `* wait` を使う。
- リトライや成功判定が必要な仕事を `start` で済ませる → キューを使う。
- 呼び出しごとに data-dir が違う → 毎回同じ `--data-dir` を付ける。
- exit 0 だけで成果物があると決めつける → `success.filesNewer` を足す。
- キュー実行を止めたいのに `kill_process` → `taskqueue_cancel` を使う。
- LLM 応答待ちを pause で直そうとする → pause は実行を止めるだけ。escalate は回答か `bt retry`、LLM 側の失敗は原因を直して `taskqueue retry`、無理なら cancel。resume しても同じリクエストが続く。
- 始まらないからとジョブやカードをもう一度登録する → 先に `hold_reason`（`taskqueue get <id>`）か `task show <taskId> --why` を読む。たいていはキューの一時停止か満杯。
- ビルドやテストの時間切れのあと、カードを最初からやり直す → `buildTimeoutSec` / `testTimeoutSec` を延ばし、`bt retry --id <btid> --from build`（または `test`）を使う。
- 回答待ちのツリーに `bt retry` を使う → 拒否される。`bt resume` で答える。
- `start` で `opencode run` が終わらない → `--close-stdin` を付ける。
- 1文字修正なのにコーディングエージェントを起動して数十分待つ → `quickfix` を使う。
- 監督に直接ファイルを編集させる → 置換・パッチ・ジョブを出させ、適用は Hancho に任せる。
- モデルを勝手に切り替える → `taskqueue update --approve-model-change --reason "..."` で人の承認を記録する。
- BT を書くときにハング対策を入れ忘れる → `bt template resilient-agent` から始め、`bt validate --strict` で警告ゼロにしてから `bt start` する（agent / consult の候補は `llm list --list agent` で選び、未承認なら承認をもらう）。
- ワーカーがハングしたら委任をやめて自分で書く → `taskqueue takeover --id <id> --reason "..."`（BT なら `bt resume --answer takeover --rationale "..."`）で記録してから実装する。
- 流していないカードを自分でやる → `direction takeover <number|dir_id> --reason "..."` で引き取ってから始め、終わったら `direction close <number|dir_id> --result succeeded|failed --reason "..."` で結果を戻す。
- 外部での編集・レビュー後にカード・タスクを読み直すために core を再起動する → 不要。`direction import` で Markdown を取り込み直すか `direction list/show` / `task show/list` で読み直す。`<data-dir>/directions/` と `<data-dir>/tasks/` のレコード変更は稼働中の core が自動で読み込む。
- 実際は終わっているのに古いジョブや残骸の BT 行が勝って失敗表示になる → `direction force-state <number|dir_id> --state succeeded --reason "..."`（戻すときは `--clear`）。
- 「supervisor 自身にコードを書かせない」ルールの例外は、この記録付きの引き取り（`takenOver` / `direction takeover`）だけ。黙って自分で書くのは禁止。

## CI での実行（すべてオプトイン）

CI オプション・環境変数を付けない限り、既定のふるまい（GUI 自動起動、キュー全体待ち、`hancho-cli` 終了後もジョブ継続）は変わりません。詳しくは `doc/ci-ja.md` / `doc/ci.md` を参照してください。

- **使い捨てコア（推奨）**: `hancho-cli run --ephemeral --file jobs.json`（または `--bt plan.json`）。`--seed-from <dir>` で設定を引き継ぎ、`--triage` なしでトリアージ無効。Job Object で包まれるため CI 中止時にコアとジョブが即終了します。
- **共有コア**: `HANCHO_AUTOSTART=off`（または `--no-autostart`）、`HANCHO_NO_DIALOGS=1`、および `--wait-scope direction --cancel-on-exit`。
- **進捗・ログ・レポート・制限時間**: `--follow`（進捗 1 行ずつ + 失敗末尾 20 行）、`--logs-dir <dir>`、`--report <junit.xml>` + `--report-output`（`<system-out>` 出力）、`--timeout <秒>`（超過時はキャンセルして終了コード 2）、`--task <id>`。
- **ヘッドレス自動起動**: `HANCHO_AUTOSTART=headless`（または `off` / `gui`）。
- **リモートコア（`--host <名前>`）**: `run --file` / `run --bt` はそのリモートコアに送られ、`--logs-dir`、`--report-output`、`--follow` はリモートコアからジョブのログを読みます（`taskqueue_log_read`）。読めなかったログは標準エラーに警告を出します。待つコマンド（`wait`、`taskqueue wait`、`bt wait`、`start --wait`）は指定した時間だけ待ち、15 秒の制限は接続するときだけです。要求を送った後に接続が切れたときは、実行済みかもしれないので送り直しません。`--ephemeral`、`--seed-from`、`--triage`、`--cancel-on-exit` はローカルコア専用で、`--host` と併用するとエラーになります。

## 別名（0.9.x まで）

後方互換のため以下の旧名も別名として受け付け続けます:

- BT ノード `type`: `exec` ← `job`、`agent` ← `worker`（`defaults.exec` / `defaults.agent` ← `defaults.job` / `defaults.worker`、テンプレート `resilient-agent` ← `resilient-worker`）
- LLM リスト: `--list agent` ← `--list worker`
- 一覧仮想行: `direction:<id>` ← `group:<id>`
- CLI / MCP: `run_agent` ← `run_worker`、`agent stream/probe/health` ← `worker stream/probe/health`、引数 `engine` ← `agent_type`
- Chat: `chat hosts` ← `chat peers`、`--from-peer` / `--to-peer` / `--audience peer` ← `--from-agent` / `--to-agent` / `--audience agent`、JSON `flow` ← `direction`
