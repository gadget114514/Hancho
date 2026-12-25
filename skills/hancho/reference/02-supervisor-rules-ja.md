## 最初に覚えるルール（これだけは守る）

- **1ジョブ = 1コマンド。** `&&`、`||`、`&`、PowerShell の `;`、改行による連結、ポーリングループは禁止（ChainGuard が拒否する）。分けて `dependsOn` でつなぐ。
- **`id` / `command` / `summary`（200文字以内）/ `timeoutSec` は必須。** タイムアウトはジョブごと。合算しない。
- **`summary` / `title` / カード / 理由は英語で書く（ユーザーとの会話の言語に合わせない）。** 表示は Hancho が表示言語に訳す。英語以外で書かれた `summary` は結果に警告が付く。
- **結果ファイルの形式。** 結果ファイルの形式（ジョブが確認する報告・結果ファイルはすべてこれに従う）: 1 行目は必ず `Status: DONE`、`Status: BLOCKED`、`Status: FAILED` のいずれか（DONE は要件をすべて満たし検証済みのときだけ）。最終行は `<!-- hancho:report-complete -->`。成功判定の例: `contentFile` = 報告、`contentRegex` = `^Status:\s*DONE[\s\S]*<!--\s*hancho:report-complete\s*-->\s*(?![\s\S])`。
- **成功を偽装しない。** Hancho が `success.exitCode`（既定 0）と `filesNewer` / `outputRegex` / `testReport` / `contentFile` + `contentRegex` で検証する。報告ファイル（`contentFile`）には `contentRegex`（完了マーカーなど）が必須で、`contentRegex` なしの `contentFile` は `content_file_only: true` を付けない限り登録時に拒否される（付けると存在と更新時刻だけで判定）。exit 0 だけでは成果物を保証できないときは `filesNewer` を足す。
- **待つ。ポーリングしない。** `taskqueue wait` / `bt wait` / `wait_process` を使う。
- **定型作業はルーチンにする。毎回 BT を書かない。** `routine run <name>` で名前付き BT を実行する。実行は 1 つの direction で、`--task <id>`（MCP `routine_run` の `task`）を付けると既存のオープンタスクに追加し、省略すると Hancho が `Routine: <name>` というタスクを自動生成する。`stale` で失敗したときだけ `routine show` と差分を見て直す。LLM に作らせてもよいが、その場合は `routine ask` の結果を必ず `routine show` で確認し、ユーザーの言葉を付けて `routine approve` してから `run` する（提案は承認まで実行されない）。人手で直すなら `routine save --reason "..."`（理由なしの保存はしない）。
- **一時停止は原因を直さない。** `taskqueue pause-job` / `taskqueue pause` / `bt pause` は実行（とローカル実行中ジョブの時計）を止めるだけ。LLM 応答待ち（`waitingForLlm`、rate limit、auth、provider 障害、ハング）は pause では解消しない。escalate は `bt resume` で回答するか `bt retry`、LLM 側の失敗は原因を直して `taskqueue retry`、無理なら `taskqueue cancel` / `bt cancel`。pause した実行中ジョブを resume しても同じリクエストが続く。
- **supervisor の文脈を小さく保つ。** 詳細な指示は worker に渡し、成果物とログの末尾だけ読む。
- **1文字修正にコーディングエージェントを起動しない。** `quickfix --file <path> --find <text> --replace <text>` を使う。決定的で数秒〜数十秒で終わる。
- **supervisor 自身にコードを書かせない。** 監督はパッチ/置換/ジョブを出す。適用は `quickfix` か worker ジョブにやらせる。
- **作業はタスクとカードでまとめる。** 大きな依頼は `task create` → カードを `direction add`（または `direction import`）→ `direction run --ready` → 終わったら次の `--ready` の順で進める。判断と理由は `task note <id> --text "..."` に書き、カードを 1 本の BT に詰めない（失敗したカードは `direction redo` で救済する）。終わったら `task close <id> --result succeeded|failed --reason "..."` で閉じる。単発のジョブや BT も `--task <id>` でタスクに付け、内容を変えたやり直しは `taskqueue supersede <jobId> --reason "..."` を使う。
- **排他ロックのない共有ディレクトリや共有成果物を書き換えるカードを並列実行しない。** `card` テンプレートの `build` / `test` ステップは `resources.write` を自動付与しない（Hancho 本体はツール非依存）。同じ作業ディレクトリで共通の出力先や成果物を書き換えるカードを `--max > 1` で同時起動するとファイルロックや上書きで衝突する。直列実行（`direction run --ready --max 1` や `--after` 連鎖）にするか、`workspace` 分離（`share` / `branch`）・`resources.write` 付きのカスタム BT を使うかは supervisor 側の責務として管理する。同じビルドディレクトリを共有するカードには、カードパラメータ `buildResource`（文字列または文字列の配列）を task の `cardDefaults` かカードの `params` に指定する。カードの値が優先される。カードの `build` / `test` ステップはその名前を `resources.write` として取るので、同じ値を持つ並列カードは重ならない。未指定なら各ステップは変わらず、Hancho はロックを推測しない。
- **「タスクをはじめて」と言われたら、まずタスクを作ってから投入する。task なしの投入は禁止。** `task create --title "..." --intent "..."` で id を取り、`routine run <name> --task <id>` / `bt start --file <bt> --task <id>` / `taskqueue add --file <jobs> --task <id>`（MCP は `task`）ですべての投入にその id を付ける。`taskqueue add` を `--task` なしで呼ぶと暗黙タスクになり、タスクレコードも direction も作られず、一覧の種別は「ジョブ」と表示される。終わったら `task close <id> --result succeeded|failed --reason "..."` で閉じる。
- **モデル / provider を勝手に変えない。** `taskqueue update` で `--model` を変えるには `--approve-model-change --reason "..."` が必要。監督は変更せず、カードを判断待ちに残す。
- **data-dir を1つに固定する。** 例: `<project>/.hancho`。毎回 `--data-dir` を付けるか、`hancho-cli.exe mcp install --data-dir .hancho` で埋め込む。`--data-dir` と `HANCHO_LOG_DIR` が無い場合は、カレント（プロジェクト）フォルダの `.hancho` だけを使う。親フォルダは遡らない。稼働中の core は自分の data-dir を公開し、後から起きた CLI やダッシュボードがそれを採用する。LLM が headless で起動した core と、後で開いたダッシュボードは同じインスタンスにつながる。`hancho-cli dashboard [show|status]` で core にダッシュボードを表示させられる。複数の core が動いているときは `--data-dir` を明示する。

## ワーカーが失敗・ハングしたとき

**これは事後の手順。** あらかじめハング対策を組めなかったときの対処法で、BT を書く段階で入れるべき手順は下の「BT を書くときはハング対策を最初から入れる」を参照。

最初の正規化イベントが出ないハングは、worker ジョブの初回イベント監視（`idle.firstEventSec`、既定 180 秒）と idle 監視で早期に止まり、`class: "startup_hang"`（終了理由 `startup_timed_out`）としてジョブに残る。kill の直前に採取されたプロセストリースナップショットは `detail.processTree` にある。次の順で対処する。

1. **自分のシェルのタイムアウトで kill しない。** Hancho の初回イベント監視・idle 監視に任せる。
2. `taskqueue why <id>` を読み、`likelyCauses`（`[{id, why}]`。例: `no_model`、`same_engine_nesting`、`waiting_for_input`）と `nextSteps`（`[{action, change?, needsApproval?, question?}]`）を確認する。同じ失敗レコードは `taskqueue get --json` の `failure` にもある。
3. `nextSteps` の順に試す。1 回目は同じ設定で `taskqueue retry` → 2 回目は `change` を付けて設定を変える（モデル／エンジンの変更は `taskqueue update --approve-model-change --reason "..."` の承認付き）→ 3 回目は escalate。triage カードの候補にも `retry_with_change` が出る。
4. **自分で実装するなら、先に記録する。** 単発ジョブは `taskqueue takeover --id <id> --reason "..."` で引き取り（`takenOver` + `takeover` レコード）を残し、終わったら `taskqueue complete --id <id> --reason "..." [--report <path>] [--result succeeded|failed]` で結果を戻す。BT なら `bt resume --id <btid> --node <node> --answer takeover --rationale "..."` で escalate ノードに記録する（`expect` に無くても受け付けられる）。まだ流していないタスクのカードを自分でやるなら `direction takeover <number|dir_id> [--task <id>] --reason "..."` で引き取り、ダッシュボードでは「予定」ではなく実行中として見える。終わったら `direction close <number|dir_id> --result succeeded|failed --reason "..."` で結果を戻し、依存するカードが先へ進めるようにする。
5. **黙って委任をやめない。** チャットへの報告は補足。一次記録はジョブに残す。

## supervisor 側のコツ

- 成功条件を先に決める（「ビルドが通る」ではなく「`build/Release/app.exe` が更新される」）。
- worker への指示は具体的に。`instructionsFile` に長い指示を置き、ジョブにはファイルパスを渡す。
- 結果は `taskqueue get --digest` / `logs --id <n> --digest`（必要な行範囲は `logs --id <n> --lines A-B`） / `worker stream --summary` で読む。全文を supervisor に貼らない。
- 失敗したら原因を直してから `taskqueue retry`。依存先を直すと blocked の後続は自動で再キューされる。
- BT の機械的判定（exit code、ファイル存在、正規表現）は conditions に任せる。supervisor を起こすのは `escalate` だけ。
- escalate の `include` は最小限にする（`logs`、`vars`、`files`、`lines`、`maxBytes`）。判断に必要な分だけ渡す。

## worker の書き方

Hancho は `claude` / `opencode` / `codex` / `agy` を自動検出し、JSON ストリームを解析する。BT の `worker` ノードでは engine 名を指定するだけでよい（コマンドを手書きしない）。

```json
{ "type": "agent", "id": "fixer", "engine": "claude", "model": "sonnet",
  "prompt": "Fix the build error using ${build.logFile}. Write JSON to PC_BT_RESULT_FILE.",
  "summary": "Fix compiler errors", "timeoutSec": 900 }
```

- 組み込み engine の起動コマンドは `<data-dir>/engines.json` で上書き・追加できる（例: `claude -p {prompt} --output-format stream-json --verbose --model {model} {permissionArgs}`）。
- 権限フラグ（`--dangerously-skip-permissions` など）は **`engines.json` の `permissionArgs`** に置く。ノードの `prompt` に入れない。
- `outputSchema` を付けると、worker が `PC_BT_RESULT_FILE` に書いた JSON を検証し、不正ならノードを失敗させる。`${<worker>.output.<path>}` で取り出せる。
- `start` で直接 worker CLI を動かす場合は `--close-stdin` を忘れない（`opencode run` などは EOF を待って止まる）。対話 TUI は `WinConsoleServer.exe` ＋ `HanchoTerm.exe` / `wct.exe` を使う（`--pty` は廃止）。
- ストリームは `hancho-cli agent stream <id> --tail 50 --summary`、プローブは `agent probe`、ヘルスは `agent health`、状態は `worker status <id>`。
