## 最初に覚えるルール（これだけは守る）

- **1ジョブ = 1コマンド。** `&&`、`||`、`&`、PowerShell の `;`、改行による連結、ポーリングループは禁止（ChainGuard が拒否する）。分けて `dependsOn` でつなぐ。
- **`id` / `command` / `summary`（200文字以内）/ `timeoutSec` は必須。** タイムアウトはジョブごと。合算しない。
- **`summary` / `title` / カード / 理由は英語で書く（ユーザーとの会話の言語に合わせない）。** 表示は Hancho が表示言語に訳す。英語以外で書かれた `summary` は結果に警告が付く。
- **結果ファイルの形式。** 結果ファイルの形式（ジョブが確認する報告・結果ファイルはすべてこれに従う）: 1 行目は必ず `Status: DONE`、`Status: BLOCKED`、`Status: FAILED` のいずれか（DONE は要件をすべて満たし検証済みのときだけ）。最終行は `<!-- hancho:report-complete -->`。成功判定の例: `contentFile` = 報告、`contentRegex` = `^Status:\s*DONE[\s\S]*<!--\s*hancho:report-complete\s*-->\s*(?![\s\S])`。
- **成功を偽装しない。** Hancho が `success.exitCode`（既定 0）と `filesNewer` / `outputRegex` / `testReport` / `contentFile` + `contentRegex` で検証する。報告ファイル（`contentFile`）には `contentRegex`（完了マーカーなど）が必須で、`contentRegex` なしの `contentFile` は `content_file_only: true` を付けない限り登録時に拒否される（付けると存在と更新時刻だけで判定）。exit 0 だけでは成果物を保証できないときは `filesNewer` を足す。
- **どこまで確認するかは自分で決める。** Hancho が知らせるのは、ジョブが終わったことと、確認に通ったか（`checkPassed` / `checkFailed`）だけ。中身が正しいかは supervisor が判断する。普段は機械的な確認（ビルド、テスト、`Status` 行）に任せ、間違うと困る仕事では自分で結果を読むか、レビュー用のジョブを足す。レビュー用のジョブは LLM のセッションを 1 つ増やし、その分のトークンを使う。終了コードだけで判定する LLM ワーカーの合否で後続が始まるとき、`taskqueue add` は `worker_result_unchecked` の警告を返す。報告の `Status` 行を探すだけのジョブ（`findstr`、`grep`）には `status_check_job` を返す。報告を書くジョブに `contentFile` + `contentRegex` を付ければ、ジョブを足さずに同じ確認ができる。`fix` の内容に従って直す。
- **待つ。ポーリングしない。** `taskqueue wait` / `bt wait` / `wait_process` を使う。
- **定型作業はルーチンにする。毎回 BT を書かない。** `routine run <name>` で名前付き BT を実行する。実行は 1 つの direction で、`--task <id>`（MCP `routine_run` の `task`）を付けると既存のオープンタスクに追加し、省略すると Hancho が `Routine: <name>` というタスクを自動生成する。`stale` で失敗したときだけ `routine show` と差分を見て直す。LLM に作らせてもよいが、その場合は `routine ask` の結果を必ず `routine show` で確認し、ユーザーの言葉を付けて `routine approve` してから `run` する（提案は承認まで実行されない）。人手で直すなら `routine save --reason "..."`（理由なしの保存はしない）。
- **一時停止は原因を直さない。** `taskqueue pause-job` / `taskqueue pause` / `bt pause` は実行（とローカル実行中ジョブの時計）を止めるだけ。LLM 応答待ち（`waitingForLlm`、rate limit、auth、provider 障害、ハング）は pause では解消しない。escalate は `bt resume` で回答するか `bt retry`、LLM 側の失敗は原因を直して `taskqueue retry`、無理なら `taskqueue cancel` / `bt cancel`。pause した実行中ジョブを resume しても同じリクエストが続く。`bt pause` はツリーのキューも止める。そのキューを止めたのがツリー自身の `bt pause` なら、`bt retry`・`bt resume`・`direction run`・`direction redo --run` がキューも再開する（応答に `resumedQueue`）。ほかの誰かが止めたキューには触れず、コマンドを拒否し、エラーにキュー名と `taskqueue resume <name>` を示す。
- **supervisor の文脈を小さく保つ。** 詳細な指示は worker に渡し、成果物とログの末尾だけ読む。
- **1文字修正にコーディングエージェントを起動しない。** `quickfix --file <path> --find <text> --replace <text>` を使う。決定的で数秒〜数十秒で終わる。
- **supervisor 自身にコードを書かせない。** 監督はパッチ/置換/ジョブを出す。適用は `quickfix` か worker ジョブにやらせる。
- **作業はタスクとカードでまとめる。** 大きな依頼は `task create` → カードを `direction add`（または `direction import`）→ `direction run --ready` → 終わったら次の `--ready` の順で進める。判断と理由は `task note <id> --text "..."` に書き、カードを 1 本の BT に詰めない（失敗したカードは `direction redo` で救済する）。終わったら `task close <id> --result succeeded|failed --reason "..."` で閉じる。単発のジョブや BT も `--task <id>` でタスクに付け、内容を変えたやり直しは `taskqueue supersede <jobId> --reason "..."` を使う。
- **排他ロックのない共有ディレクトリや共有成果物を書き換えるカードを並列実行しない。** `card` テンプレートの `build` / `test` ステップは `resources.write` を自動付与しない（Hancho 本体はツール非依存）。同じ作業ディレクトリで共通の出力先や成果物を書き換えるカードを `--max > 1` で同時起動するとファイルロックや上書きで衝突する。直列実行（`direction run --ready --max 1` や `--after` 連鎖）にするか、`workspace` 分離（`share` / `branch`）・`resources.write` 付きのカスタム BT を使うかは supervisor 側の責務として管理する。同じビルドディレクトリを共有するカードには、カードパラメータ `buildResource`（文字列または文字列の配列）を task の `cardDefaults` かカードの `params` に指定する。カードの値が優先される。カードの `build` / `test` ステップはその名前を `resources.write` として取るので、同じ値を持つ並列カードは重ならない。未指定なら各ステップは変わらず、Hancho はロックを推測しない。
- **「タスクをはじめて」と言われたら、まずタスクを作ってから投入する。task なしの投入は禁止。** `task create --title "..." --intent "..."` で id を取り、`routine run <name> --task <id>` / `bt start --file <bt> --task <id>` / `taskqueue add --file <jobs> --task <id>`（MCP は `task`）ですべての投入にその id を付ける。`taskqueue add` を `--task` なしで呼ぶと暗黙タスクになり、タスクレコードも direction も作られず、一覧の種別は「ジョブ」と表示される。終わったら `task close <id> --result succeeded|failed --reason "..."` で閉じる。
- **モデル / provider を勝手に変えない。** `taskqueue update` で `--model` を変えるには `--approve-model-change --reason "..."` が必要。監督は変更せず、カードを判断待ちに残す。
- **data-dir を1つに固定する。** 例: `<project>/.hancho`。毎回 `--data-dir` を付けるか、`hancho-cli.exe mcp install --data-dir .hancho` で埋め込む。`--data-dir` と `HANCHO_LOG_DIR` が無い場合は、カレント（プロジェクト）フォルダの `.hancho` だけを使う。親フォルダは遡らない。稼働中の core は自分の data-dir を公開し、後から起きた CLI やダッシュボードがそれを採用する。LLM が headless で起動した core と、後で開いたダッシュボードは同じインスタンスにつながる。`hancho-cli dashboard [show|status]` で core にダッシュボードを表示させられる。複数の core が動いているときは `--data-dir` を明示する。

## Hancho が自分で回復すること、あなたに聞くこと

自分の記録だけで判断できることは Hancho が決める。目的に照らした判断（続ける、やめる、モデルを変える、引き取る）はあなたが決める。

| 起きたこと | Hancho がすること | あなたがすること |
| :--- | :--- | :--- |
| ジョブがまだ始められない | 理由を表示する。ジョブの `hold_reason`（`queue paused: <名前>`、キューが満杯、エンジンの同時実行数の上限、ほかのジョブがリソースを使用中、`waits for <job>`、`retry scheduled`） | 何もしない。理由が一時停止なら再開する |
| 実行中のツリーが 60 秒間まったく進めない（動くジョブも、時刻待ちも、待つ理由もない） | そのステップを理由付きの `stalled` で一度だけ失敗させる。再試行はせず、gate があなたに聞く | 示された原因を直してから gate に答える |
| 意図して一時停止している | そのままにする。エスカレーションもしない | 続けたいときに再開する |
| ビルドやテストが時間切れになった | クラスは `timeout`（`startup_hang` ではない）。カードは gate に進み、成功では終わらない | 時間が短すぎただけなら上限を延ばし、そのステップだけをやり直す |
| LLM ワーカーが起動直後に何も出さない | クラスは `startup_hang`（LLM のジョブだけ） | `taskqueue why <id>` の `nextSteps` に従う |
| LLM が rate limit に達した | 待つのは、解除時刻が分かっていて 60 秒以内のときだけで、最大 3 回。それ以外はすぐ、そのステップの次のエンジンに切り替える（別の提供元を優先）。切り替え先がなければ、ステップを止めて報告する | 何もしない。全エンジンが使えないときは、別のエンジンを指定するか、後で実行する。長く待つかどうかはあなたが決める |
| キューのジョブに `cwd` がない | 追加した人のフォルダで動かす（Core 自身のフォルダでは動かさない） | 別のフォルダの仕事なら `cwd` を指定する |
| ビルドの出力をほかのプロセスがつかんでいる（`build_collision`） | 60 秒待ち、ビルドだけを 1 回やり直す | 再発しないように `buildResource` を設定する |
| ビルドやテストでコードの誤りが見つかった | 誤りを `impl` agent に 1 回だけ渡してやり直す。同じ失敗が 2 回続くとカードは失敗で終わる | 誤りを読み、指示を直して `direction redo` する |

- **失敗したステップだけをやり直す。** `bt retry --id <btid> --from build`（または `test`）なら、agent が終えた作業は残る。`--from` を省くと、失敗した末端から続ける。
- **回答待ちのツリーは `bt retry` を拒否する。** `bt resume` で答える。答えのない gate は自動で終わる（`card` テンプレートでは 600 秒）ので、`bt wait` の結果は早めに読む。
- **やり直しが本当に始まったか確かめる。** `ok` は受け付けたという意味。`bt get --id <btid> --compact` に、動いているステップか `waiting: <理由>` の行が出る。

## ワーカーが失敗・ハングしたとき

**これは事後の手順。** あらかじめハング対策を組めなかったときの対処法で、BT を書く段階で入れるべき手順は下の「BT を書くときはハング対策を最初から入れる」を参照。

最初の正規化イベントが出ないハングは、worker ジョブの初回イベント監視（`idle.firstEventSec`、既定 180 秒）と idle 監視で早期に止まり、`class: "startup_hang"`（終了理由 `startup_timed_out`）としてジョブに残る。`startup_hang` は LLM を動かすジョブだけに付く。`role` が `agent` / `consult` のジョブ、LLM CLI を直接起動するコマンド、`-Engine` と `-Model` を明示したラッパーが対象。自作のラッパースクリプトには、ジョブに `"role": "agent"` を付ける。kill の直前に採取されたプロセストリースナップショットは `detail.processTree` にある。次の順で対処する。

1. **自分のシェルのタイムアウトで kill しない。** Hancho の初回イベント監視・idle 監視に任せる。
2. `taskqueue why <id>` を読み、`likelyCauses`（`[{id, why}]`。例: `no_model`、`same_engine_nesting`、`waiting_for_input`）と `nextSteps`（`[{action, change?, needsApproval?, question?}]`）を確認する。同じ失敗レコードは `taskqueue get --json` の `failure` にもある。
3. `nextSteps` の順に試す。1 回目は同じ設定で `taskqueue retry` → 2 回目は `change` を付けて設定を変える（モデル／エンジンの変更は `taskqueue update --approve-model-change --reason "..."` の承認付き）→ 3 回目は escalate。triage カードの候補にも `retry_with_change` が出る。
4. **自分で実装するなら、先に記録する。** カードの場合は下の「自分で作業するとき（takeover）」を見る。単発ジョブは `taskqueue takeover --id <id> --reason "..."` で引き取り（`takenOver` + `takeover` レコード）を残し、終わったら `taskqueue complete --id <id> --reason "..." [--report <path>] [--result succeeded|failed]` で結果を戻す。カードではない BT なら `bt resume --id <btid> --node <node> --answer takeover --rationale "..."` で escalate ノードに記録する（`expect` に無くても受け付けられる）。まだ流していないタスクのカードを自分でやるなら `direction takeover <number|dir_id> [--task <id>] --reason "..."` で引き取り、ダッシュボードでは「予定」ではなく実行中として見える。終わったら `direction close <number|dir_id> --result succeeded|failed --reason "..."` で結果を戻し、依存するカードが先へ進めるようにする。
5. **黙って委任をやめない。** チャットへの報告は補足。一次記録はジョブに残す。

## 自分で作業するとき（takeover）

ハングしたときだけの手順ではない。カードやジョブの作業（修正、ビルド、テスト）を worker の代わりに自分でやるときは、必ず**始める前に** Hancho に記録する。ユーザーはダッシュボードを見ている。記録がないと、作業が終わってもカードは失敗や一時停止のまま残る。

| 作業の状態 | 始める前 | 終わったら |
| :--- | :--- | :--- |
| 未開始のカード | `direction takeover <number> --task <id> --reason "..."` | `direction close <number> --task <id> --result succeeded\|failed --reason "..."` |
| 開始済みで、BT が gate で応答を待っているカード | `bt resume --id <btid> --node <gate> --answer takeover --rationale "..."`。BT はそこで終わり、カードは引き取り中（実行中）と表示される | `direction close <number> --task <id> --result succeeded\|failed --reason "..."` |
| 開始済みで、ステップが失敗し、gate の応答待ちではないカード（再試行待ち、一時停止中） | `bt cancel --id <btid>`、続けて `taskqueue takeover --id <失敗したジョブ> --reason "..."` | `taskqueue complete --id <失敗したジョブ> --result succeeded\|failed --reason "..." --report <path>`、続けて `direction close` |
| 開始済みで、ジョブが実行中のカード | `bt cancel --id <btid>`（worker も止まる） | `direction close`。やったことを `--reason` に書く |
| カードも BT もないジョブ | `taskqueue takeover --id <id> --reason "..."` | `taskqueue complete --id <id> --reason "..." --report <path>` |

- **閉じるまで、先へは進まない。** 引き取り中のカードの BT は再試行も再開始もできず、後ろのカードは待つ。`succeeded` で閉じると、後ろのカードが始まる。
- 取り消しは、引き取ったジョブに影響しない。`bt cancel` は状態も記録も変えず、`taskqueue cancel` は断られる。終わらせるのは `taskqueue complete` だけ。
- **一時停止だけで済ませない。** 誰かが再開すると BT が続きを始め、worker が作業中のファイルを書き換える。
- **カードではない BT では、作業が終わってから `takeover` と答える。** その場で gate を通過したことになり、次のステップが動く。
- 原因、変更、テストの結果、コミットを、理由か報告書に書く。通っていないテストや実行していないテストがあれば、そう書く。コミットしたら、すぐにカードを閉じる。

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
