# ww の知見: Survivors 版からオリジナル（Hancho 同梱版）へ

2026-12-30 作成。Hancho に同梱されている `tools\ww`（以下「同梱版」）に取り込んでほしいことを、Survivors リポジトリの独自版 `Tools\ww`（以下「Survivors 版」）の運用からまとめた。

- 比較した同梱版: `%LOCALAPPDATA%\Programs\Hancho\tools\ww`（hancho-cli 0.12.9）
- 比較方法: スクリプトの差分と本文の確認。同梱版のスクリプトは実行していない。
- 「実測」と書いたもの以外は、コードか過去の運用記録による。

## 1. まとめ

| # | 提案 | 優先度 | 同梱版の現状 |
|---|---|---|---|
| 1 | カードのジョブに、レポートの中身を見る成功条件を付ける | 高 | 指示と README にはあるが、ジョブに付いていない |
| 2 | `ww-enqueue` を同梱する | 高 | README が言及しているが、ファイルがない |
| 3 | opencode の終了時 EPIPE を失敗扱いしない | 中 | 処理がない |
| 4 | 作るツリーは `bt validate --strict` で警告0件にする | 中 | `ww-enqueue` を取り込むときの条件 |
| 5 | テスト実行の手段をプロジェクトごとに指定できるようにする | 中 | Shared / Worktree では「テストを飛ばす」固定 |
| 6 | 時間の見積もりとキュー待ちを分けて扱う | 低 | `ww-enqueue` を取り込むときの注意 |

## 2. 提案の詳細

### 2.1 成功条件でレポートの中身を見る（優先度: 高）

**問題。** `ww-run.lib.ps1` の `New-HanchoCliJob` が作るジョブには `success` がない。ワーカーが終了コード 0 で終われば、レポートが `BLOCKED` でも、レポートがなくても成功になる。`dependsOn`（`on: success`）の後続カードも始まる。

一方で、`ww-run.ps1` の指示文は、1行目の `Status: DONE` などと最終行の `<!-- hancho:report-complete -->` をワーカーに求めている。README は「`ww-enqueue` がこれを成功条件にする」と説明している。書かせているのに、判定に使っていない状態である。

**Survivors での実例。** 終了コードと `filesNewer` だけで判定していたため、`PARTLY`、`BLOCKED`、`DONE (partly ...)` のカードが何度も「成功」と表示され、次のカードが始まった。

**提案。** `New-HanchoCliJob` で、次を付ける。正規表現は `card-sequence` のひな形と同じもの。

```json
"success": {
  "exitCode": 0,
  "engineResult": true,
  "contentFile": "<data>/reports/<card>.md",
  "contentRegex": "^Status:\\s*DONE[ \\t]*(\\r?\\n|(?![\\s\\S]))[\\s\\S]*<!--\\s*hancho:report-complete\\s*-->\\s*(?![\\s\\S])"
}
```

Worktree 実行では、レポートがメイン側へコピーされた後に判定されることを確かめる必要がある。

**Survivors 版の正規表現。** 見出しの後に Status を書く既存レポートが多く、完了の印もないため、緩い形を使う。

```text
(^|\n)Status:[ \t]*DONE\.?[ \t]*(\r?\n|(?![\s\S]))
```

Hancho の小さなジョブでの実測結果（2026-12-30）:

| レポート | 結果 |
|---|---|
| 1行目が `Status: DONE` | 成功 |
| 見出しの後に `Status: DONE`（CRLF） | 成功 |
| 最終行が `Status: DONE`（改行なし） | 成功 |
| 約4000行の後に `Status: DONE` | 成功 |
| `Status: DONE (partly; not run)` | 失敗 |
| `Status: PARTLY` | 失敗 |
| Status の行がない | 失敗 |

**分かったこと。** `contentFile` は、ジョブの開始後に書かれたファイルでないと失敗になる（`content file not newer than attempt start`）。古いレポートを誤って読むことはない。失敗理由には `report status: DONE (partly; not run)` のように実際の Status が出ることがあり、原因を追いやすい。

### 2.2 `ww-enqueue` を同梱する（優先度: 高）

**問題。** 同梱版の README は `ww-enqueue` を説明しているが、同梱フォルダーにファイルがない。

**Survivors 版の `ww-enqueue` がすること。**
- カード番号を並べるだけで、順番に実行する Behavior Tree を作って登録する。
- カードごとに `fallback[実行, sequence[escalate, var]]` の形にする。失敗したら監督役の判断を待ち、`continue` のときだけ次へ進む。
- 承認済みの LLM リストからエンジンの候補を入れ、ハングや利用上限で切り替える。
- カードの本文から、見積もり、レポート名、変更を許可するパス、`Mode:` を読み取り、`timeoutSec`、成功条件、`resources` を作る。
- `-DryRun` で、登録せずに JSON だけを作る。

**取り込むときに直すところ。**
- Unity 専用の部分（既定で付く `@unity-editor` ロックと `-Main`）を、プロジェクトの設定に出す。
- `-NoMain` を付けても `@unity-editor` が `resources` に残る。Editor を使わないカードが、Editor を使うカードの終了を待ってしまう。Survivors では手で消している。
- タスクへの紐づけ（`--task`）の指定がない。今は作った JSON を `bt start --task` で登録している。

### 2.3 opencode の終了時 EPIPE（優先度: 中）

**問題。** opencode は、作業を終えた後、MCP のパイプを閉じるときに `EPIPE: broken pipe, write` を出して終了コード 1 で終わることがある。終わっている作業が失敗扱いになる。

**Survivors 版の対処**（`Resolve-WorkerExitCode`）。次がすべてそろったときだけ 0 とみなす。
- 終了コードが 1
- 最後のイベントが正常な終了
- stderr に EPIPE があり、それ以外の `error:` 行がない

どれかが欠けたら元の終了コードを残すので、本当の失敗を成功に変えない。同梱版には EPIPE の処理がない。

### 2.4 警告0件のツリーを作る（優先度: 中）

Survivors 版が作るツリーは、毎回3つの警告を出していた。カード 1447 で直す予定（この文書の作成時点では未実装）。

| 警告 | 直し方 |
|---|---|
| `deprecated_defaults_key` | `defaults.worker` → `defaults.agent` |
| `deprecated_node_type` | ノードの種類 `job` → `exec` |
| `escalate_without_takeover` | `expect` に `takeover` を加える |

**提案。** `ww-enqueue` が登録の前に `bt validate --strict` を通し、警告があれば止まるか、画面に出す。監督役の LLM は `valid: true` だけを見て、警告を見落とすことがある。実際に `missing-success-check` を見落とした。

### 2.5 テスト実行の手段を指定できるようにする（優先度: 中）

**問題。** 同梱版は Shared / Worktree の指示文で「コンパイルとテストは飛ばし、`Verification pending` に書く」と固定している。Unity Editor のように1つしかない環境では正しいが、並列に使えるテスト手段があるプロジェクトでは、確認しないまま終わる。

**Survivors 版。** 指示文で、ヘッドレスのテスト用コマンドだけを許可している。ワーカーが自分のカードのテストまで終えられる。

**提案。** 使ってよいテストコマンドをプロジェクトの設定に書けるようにし、書いてあれば指示文に入れる。なければ今の動作のままにする。

### 2.6 時間の見積もりとキュー待ち（優先度: 低）

- `maxWallSec` にはキューで待つ時間も含まれる。Survivors 版は見積もりの2倍にしているが、長いカードの後ろに並ぶと、始まる前に打ち切られることがある。待ち時間の分を足すか、登録時に前のカードの見積もりを加える。
- キュー `cards` は同時に1件なので、「前の処理が終わったら次を始める」だけの短いジョブも、同じキューに置く必要があった。別のキューのジョブを `dependsOn` に書くと `unknown-dependency` で拒否される（実測）。

## 3. 同梱版のほうが進んでいるもの

Survivors 版が、逆に取り込むとよいもの。

| 同梱版にあるもの | Survivors 版の現状 |
|---|---|
| レポートの書式の指示（1行目の Status と最終行の印） | 指示がなく、カードの本文に頼っている |
| Shared 実行で、許可されたパスだけをコミットする | 「コミットしない」。監督役がコミットする |
| 残った子プロセスを専用の関数で終わらせる（`New-EngineJob` / `Stop-EngineJob`） | 終了後に片付ける処理はあるが、この関数はない |
| 利用上限のとき、`ww-run` の中で次のエンジンへ切り替える | ツリーの `switchEngineOn` に頼っている |
| `OPENCODE_PERMISSION` を毎回組み立てる（`bash` は許可） | 親から受け継いだ値を消すだけ。以前は `bash` が拒否され、ワーカーがシェルを使えなかった |
| カードの `Depends on:` から依存を作る | 並べた順に実行するだけ |
| `-Resume`、`-Provider`、`-Agent` | ない |

`ww-status.ps1` は両版で同じ（行末の違いを除く）。

## 4. 進め方の案

1. 同梱版の `New-HanchoCliJob` に成功条件を付ける（2.1）。変更が小さく、効果が大きい。
2. EPIPE の処理を移す（2.3）。独立した関数なので、そのまま移しやすい。
3. `ww-enqueue` を、Unity 専用の部分を設定に出してから同梱する（2.2、2.4、2.6）。
4. 同梱版が十分になったら、Survivors は独自版をやめて同梱版に戻す。二重に直す手間がなくなる。

## 5. 参照

- Survivors 版: `Tools/ww/ww-enqueue.ps1`、`Tools/ww/ww-run.lib.ps1`（`Resolve-WorkerExitCode`）、テストは `Tools/ww/tests/ww-enqueue.tests.ps1`
- 関係するカード: 473（EPIPE）、972（opencode の `bash`）、1020（モデル名の引用符）、1021（LLM リストの `agent` キー）、1447（警告と `Status: DONE`）
- Hancho の説明: `skills\hancho\reference\02-supervisor-rules.md`（レポートの書式、成功条件）、`hancho-cli bt template card-sequence`

## 6. 実装状況（2026-12-30）

`tools/ww` に取り込んだ。

| # | 実装 |
|---|---|
| 2.1 | `New-HanchoCliJob` が `success`（`New-CardSuccess`）と `maxAttempts: 1` を付ける。レポート名は `Get-CardReportName` で決め、`ww-run` の指示文にも同じパスを書く。Worktree では、今回の実行で書かれたレポートだけをコピーする。新しい Worktree では、git が取り出した古いレポートの更新時刻が開始後になり、判定を通ってしまうため |
| 2.2 | `ww-enqueue.ps1` / `.cmd`。Unity のロックと `-Main` は `config.json` の `editorLock` に出した。`-NoMain` でロックも外れる。タスクは `-HanchoTask` で指定し、省略時は作成する。`-Plain` は `ww-run -Jobs` と重なるので移していない |
| 2.3 | `Resolve-WorkerExitCode`。stderr は `.stderr.log` に残す。`TypeError:` などの行も「別のエラー」とみなす |
| 2.4 | 登録前に `bt validate --strict` を通し、警告があれば登録しない |
| 2.5 | `config.json` の `testCommands` |
| 2.6 | `maxWallSec` = 見積もりの2倍 + キューに残るジョブの制限時間 + カードごとの回答待ち（`-AnswerWaitMin`、既定60分）。別のキューへの `dependsOn` は README に注意を書いた |
