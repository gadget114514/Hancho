# Hancho 障害レポート（2026-12-09〜10）

- 対象: Hancho 0.11.0 → 0.11.2（`C:\Users\gadge\AppData\Local\Programs\Hancho`）、データフォルダ `C:\ws\Survivors\.hancho`
- 書いた人: 監督役セッション（カード 968〜972, 970b/c, 932b/c, 1020 を流したもの）
- 調べた時刻: 2026-12-10 23:25 頃（Core: running, headless, pid 29360）

## 0. 要約

| # | 事象 | 影響 | 種別 | 状態 |
|---|---|---|---|---|
| H1 | escalate に `stop` と答えた後も、direction が約20分 `waitingForLlm` のまま。その間タスクは `running` 表示 | ダッシュボードの「稼働中タスク」が実態より多い | Hancho 不具合 | 自然解消（20分後） |
| H2 | HanchoCore の環境変数 `OPENCODE_PERMISSION`（bash 禁止）が全ジョブに漏れる | opencode ワーカーに bash が出ない（12-04〜12-09 の opencode カードで再発し続けた） | Hancho 不具合 | ww-run 側で回避済み（972） |
| H3 | Hancho のアップデート中に Core が落ち、実行中ジョブが中断。`bt wait` が pipe エラーで即終了 | 968 が3回中断（4回目で完走） | 運用 / Hancho | 再起動で復旧 |
| H4 | `llm list --list worker --json` の行のキーが `worker` → `agent` に変わった | ww-enqueue がワーカー候補を拾えず、全ツリーがワーカー1種類だけ（切り替えなし） | Hancho の非互換変更 | 修正カード 1021 実行中（task_81） |
| H5 | Claude の7日間上限に到達（`rate_limited`） | 970c がコミット直前で失敗。claude-haiku で登録された他カードも同じ失敗の恐れ | 外部（利用上限） | agy / opencode へ移行済み |
| W1 | ww-enqueue がモデル名を引用符で囲まない | agy のモデル名（空白入り）で ww-run の引数が壊れ即失敗 | 自前ツール | 修正済み（1020, d66564f1） |
| W2 | `cards` キューは1件ずつ。Unity を使わないカードも Unity カードの後ろで待つ | 待ち時間 | 運用（仕様） | `cards-shared` キューで回避 |
| W3 | Shared カードでは ww-run が「コミットするな」と指示する | ワーカーの作業がコミットされない（972, 1020） | 自前ツール（仕様） | 監督役がコミット |
| W4 | ww-enqueue が Shared カードにも `@unity-editor` ロックを付けることがある | Unity を使わないのに Unity 待ちになる | 自前ツール | BT JSON から手で削除して回避 |

## 1. 今の状態（2026-12-10 23:25）

- 実行中・待ちのジョブ: **0**（`cards` / `cards-shared` / `main` の各キュー）
- 実行中の BT: 0（task_81 のカード 1021 は direction として running）
- タスク 81 件の内訳: succeeded 53 / closed 16 / cancelled 7 / failed 2 / open 2 / running 1

終わっていないタスク:

| タスク | 状態 | 中身 | 持ち主 |
|---|---|---|---|
| task_81 | running | カード 1021（ww-enqueue のワーカー切り替え修正）、`dir_292` running | 別セッション（このセッションの提案から起動） |
| task_65 | failed | 970c（Claude 上限で失敗）。レポートは手でコミット済み（e52632a8）、932c は task_79 で完了 | このセッション |
| task_55 | failed | Meteo 963 | 別セッション |
| task_15 | open | Card 866: Stage 1 = InfiniteLands（親タスク） | 別セッション |
| task_2 | open | InfiniteLands 配置。`dir_5` / `dir_6` が 2026-11-27 から `planned` のまま | 別セッション |

「稼働中タスク 7 / 稼働中ジョブ 0」と表示されていた時点では、task_79（H1 で running 表示）と上の task_65 / 55 / 15 / 2 が含まれていたと考えられる。残り2件は特定できていない（ダッシュボードの数え方は未確認）。

## 2. 詳細

### H1: escalate 回答後も direction が waitingForLlm のまま（task_79）

経緯（`task show task_79` のログ）:

```
23:00:59 job cards-932c-20261210-225152-c932c-1 failed (exit 1, exit_nonzero)   ← W1 が原因
23:00:59 bt_node_failed c932c
23:01:21 bt_finished bt=cards-932c-20261210-225152 failed
23:01:21 direction_finished ... failed
23:01:21 escalate_answered ... stop
23:01:27 direction_started bt=cards-932c-agy-20261210        ← 作り直したツリー
23:17:33 bt_finished bt=cards-932c-agy-20261210 succeeded
23:21:28 bt_finished bt=cards-932c-20261210-225152 failed     ← 同じ BT の終了が2回目
23:21:28 direction_finished ... failed
```

- 23:01:21 に BT 終了・direction 終了・escalate 回答が記録されたのに、`dir_288` は `waitingForLlm` のまま残った。その間、task_79 は `running`（ダッシュボードでは稼働中タスク）。
- 約20分後の 23:21:28 に、同じ BT の `bt_finished` がもう一度出て、ようやく `dir_288 failed`、task_79 `succeeded` になった。
- 推測: `bt resume` で escalate に答えたときの direction の状態更新が、20分周期の見回り（タイムアウト処理など）まで遅れている。`bt_finished` が2回出ているので、終了処理が2回走っている可能性もある。
- 再現手順の候補: ①ジョブが失敗して escalate で止まる BT を作る、②`bt resume --node <esc> --answer stop`、③`direction list` と `task show` を見続ける。

### H2: HanchoCore の OPENCODE_PERMISSION が全ジョブに漏れる

- ジョブの中から見た環境変数: `OPENCODE_PERMISSION={"bash":{"*":"deny"},"edit":{},"external_directory":{"*":"deny"},"read":{"*.env":"deny","*.env.*":"deny"},"webfetch":{"*":"deny"}}`
- ユーザー設定・システム設定には無い（プロセスから引き継いだだけ）。ジョブの `env` も `{}`。
- Hancho の資料（`doc/20261206-freehand-review.md` 4.6）には、Hancho が opencode を推論だけに使うとき、この変数でツールを止めるとある。その設定が Core のプロセス環境に残り、子プロセスであるすべてのジョブ（ww-run → opencode）に渡っていると考えられる。
- この変数はプロジェクトの `opencode.json` や `OPENCODE_CONFIG` より強く効くので、設定ファイルでは打ち消せない（カード 972 で確認）。
- 影響: 2026-12-04（903〜913）、12-07（924, 924b, 930）の opencode カードで、コンパイル・テスト・Unity 操作が一切できなかった。Hancho はそれでも「成功」と表示していた。
- 回避（972, 59129714）: `Tools/ww/ww-run.lib.ps1` で、opencode を起動する直前に `Remove-Item Env:\OPENCODE_PERMISSION`。
- Hancho 側への要望: opencode を推論だけに使うときの変数は、その子プロセスにだけ渡し、Core のプロセス環境には設定しない。

### H3: アップデート中に Core が停止

- 2026-12-09 18:45 頃、ユーザーが `Hancho-v0.11.2-win64-setup.exe` を実行中に Core が停止した。
- `bt wait` は `Named Pipe read returned empty response (GetLastError=109)` で13秒で終了した。`core status` は「GUI daemon is not running」。
- 968 のジョブは attempt 1〜3 が `interrupted`（"Hancho restarted while the attempt was running"）。`core restart` 後の attempt 4（18:46:44 開始）で完走した。
- 要望: インストーラーが実行中のジョブを確認・警告する。アップデート後に Core を自動で起動する。

### H4: llm list の JSON キー変更

- `hancho-cli llm list --list worker --json` の行が `agent` キーの下に入るようになった（以前は `worker`）。
- `Tools/ww/ww-enqueue.ps1` の `Get-EngineCandidates` が候補を0件と判断し、「no usable engines」を出して、指定したワーカー1種類だけでツリーを作っていた。そのため、ワーカーが失敗したときに別のワーカーへ切り替わらない。
- 修正中: カード 1021（task_81）。

### H5: Claude の7日間上限

- 2026-12-09 のワーカーログで7日間の利用量が 95%。12-09 23:50 に 970c が `rate_limited`（seven_day）で失敗した。
- 970c はコミットの直前で止まったが、レポートは完成していたので監督役がコミットした。
- 12-10 以降は、Unity カードを agy（`Gemini 4 Hydrogen (Medium)`）、それ以外を opencode/deepseek で流している。別セッションが claude-haiku で登録したカードは、同じ理由で失敗する可能性がある。

### W1〜W4（自前ツール）

- W1: `-Model {model}` が引用符なしだったため、`Gemini 4 Hydrogen (Medium)` が4つの引数に割れ、ww-run が `Set-Location : パス 'C:\ws\Survivors\(Medium)' が存在しない` で即終了した（`cards-932c-20261210-225152-c932c-1`）。1020 で `-Model "{model}"` に修正し、agy の既定モデルも承認済みのものに変更した。
- W2: `cards` キューは同時に1件。Unity を使わないカード（972, 1020）は BT の `taskqueue` を `cards-shared` に書き換えて並行で流した。
- W3: Shared カードのワーカーはコミットしない（ww-run の指示）。カード本文の「Commit」とぶつかり、レポートが `DONE (partly: commit skipped)` になる。
- W4: カード本文に `uloop.cmd` の文字があるだけで `@unity-editor` が付く。972, 1020 で手で削除した。

## 3. お願い・次の対応

1. Hancho 側: H1（direction の状態更新の遅れ、`bt_finished` が2回出る）と H2（`OPENCODE_PERMISSION` の漏れ）を直す。
2. このセッションで閉じてよいもの: task_65（中身は完了済み）。
3. 別セッション持ち: task_55 / task_15 / task_2 の扱いは各持ち主が判断する。`dir_5` / `dir_6` は 11-27 から `planned` のまま。
4. 自前ツール: W3 / W4 をカードにするか検討する。

## 4. 対応（stable-0.10 / v0.10.17）

- **H1**: `stop` 回答時に残りの実行中ジョブをキャンセルし、同じ処理でツリーを `failed` に終了させるようにした（`retry` / `forceSuccess` の wrapper も貫通する）。終了済みのツリーは遅延した `bt_resume` を拒否し、タイマーで `btFinished` が二重に出ないようにした。再構築した BT が既存 direction を使う場合は、direction の `btId` を新しいツリーへ rebind し、前回実行のキャッシュ状態（`waitingForLlm`）を引きずらないようにした。
- **H2**: `OPENCODE_PERMISSION` は直接 opencode を起動するジョブにだけ設定する。`ww-run` などの wrapper ジョブには渡さず、Core の環境から継承した値もジョブ起動時に除外する（ジョブが明示的に設定した場合はその値を優先）。
- **H4**: `llm list --list worker --json` は正規の `agent` キーに加えて `worker` キーにも同じ行を返すようにした。`ww-enqueue` など旧来の `worker` キーを読む consumer がワーカー候補を拾える。
- **W3**: Shared 実行のワーカーに「コミットするな」と指示するのをやめ、Authorised edits とレポートだけを狭い `git add` でコミットさせる（`git add -A` 禁止、index lock は再試行）。
- **W4**: `ww-enqueue` は `Mode: unity` / `editor` か、スコープが `Assets/` を書くカードだけに `@unity-editor` を付ける。`Mode: none` と、本文に `uloop.cmd` が出てくるだけの非 Unity カードは Unity 待ちにならない。
- 回帰テスト: `bt_regression_smoke` R16、`taskqueue_smoke` 103-1（direction rebind）、`llm_stream_smoke`（直接起動判定）、`data_dir_smoke`（継承環境の除外）、`worker_engines_smoke`（`worker` キー）。
