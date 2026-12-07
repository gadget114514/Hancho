# supervisor を designer と manager に分ける（designer = Opus / manager = FreeHand / worker = opencode）

- 日付: 2026-12-07
- 状態: 試行（ダミータスクで確認。結果は末尾の「試行の記録」）
- Hancho 本体は変更しない。役割の分け方と受け渡しの約束だけを決める。

## 1. 役割

```text
User
  │ 何を作りたいか
  ▼
designer LLM（Opus / Claude Code）   設計・カード分割・成功条件。投入はしない
  │ doc/<name>-cards.md と cardDefaults（受け渡しはファイルだけ）
  ▼
manager LLM（FreeHand）              task 作成・カード投入・待機・失敗の処理・完了報告。設計は変えない
  │ hancho-cli（direction import / run --ready / task wait）
  ▼
Hancho                               BT（card テンプレート）、タイムアウト、成功判定、再試行、ログ
  │ 1 job = 1 command
  ▼
worker（opencode）                   カード 1 枚の実装。build / test は Hancho が実行して判定
```

| 役割 | 担当 | やること | やらないこと |
|---|---|---|---|
| designer | Opus（Claude Code） | 要求を読み、方針・決定事項・カード（番号、依存、本文、成功条件）を書く。`cardDefaults`（`cwd` / `build` / `test` / `engines`）を決める。manager からの質問に答え、カードを直す | Hancho への投入、ジョブの監視、コードを書くこと |
| manager | FreeHand（OpenCode Go の安いモデル） | `task create` → `direction import` → `direction run --ready` → `task wait` を繰り返す。失敗は `taskqueue why` → `retry` / `direction redo`。設計の判断が要る場合は止めて designer に返す。最後に `task close` と報告 | カードの内容・成功条件・モデルの変更、コードを書くこと |
| worker | opencode（`engines` で指定） | カード本文どおりに実装する | 範囲外のファイルに触ること |

分ける理由: 設計（高い判断力が要るが一度で済む）と運用（回数が多く、判断は定型）を分け、高いモデルを設計だけに使う。

## 2. 受け渡しの約束

### designer → manager

- **カードファイル** `doc/<name>-cards.md`（`direction import` の形式。英語で書く）。各カード: `## <番号> <タイトル>`、`Depends on: <番号>`、本文に「作るもの」「触ってよいファイル」「成功条件」。
- **cardDefaults**（JSON 1 行）。`cwd`、`build`、`test`、`engines`（worker = opencode とモデル）。カードファイルの冒頭に書き、manager はそのまま `task create --card-defaults` に渡す。
- **完了の定義**: すべてのカードが成功し、build / test が通ること。

### manager → designer（差し戻し）

次のときは manager は自分で直さず、`task note` に質問を書いて `Status: BLOCKED` で終わる。designer がカードを直して（`direction edit` / `direction redo`）、manager を再起動する。

- カードの指示が矛盾している、または成功条件が満たせない。
- 同じカードが `direction redo` 1 回のあとも失敗した。
- モデルやエンジンの変更が必要に見える（manager は変えない）。

一時的な失敗（rate limit、起動の hang、fast exit）は manager が `taskqueue why` の `nextSteps` に従って処理する。

## 3. 起動のしかた

```powershell
# designer: Claude Code（Opus）でカードファイルを書く
# manager:
uv run --project tools/freehand freehand -p (Get-Content tools/agents/hancho-manager-prompt.md -Raw).Replace('{CARDS}', 'doc/roles-trial-cards.md')
```

manager のプロンプトは `tools/agents/hancho-manager-prompt.md`。データディレクトリは FreeHand と同じ `.hancho-fh` に固定する。

## 4. 試行の記録

### 2026-12-07 ダミータスク「textstats」（カード 900-1、900-2）

| 役割 | 実体 | 結果 |
|---|---|---|
| designer | Claude Code（Opus 5.5） | `doc/roles-trial-cards.md` を書いた。`direction import --dry-run` で 2 枚とも読めることを確認 |
| manager | FreeHand `-p`（deepseek-v4.1-flash、`tools/agents/hancho-manager-prompt.md`） | task_6 を作成 → import → `run --ready` → `task wait` → 最終テスト → `task close succeeded` → 報告書 `Status: DONE` |
| worker | `opencode run --model opencode/deepseek-v4.1-flash`（card テンプレートの impl） | 900-1、900-2 とも 1 回目で impl / build / test が成功。retry・redo・designer への質問はなし |

- 所要時間: カード 900-1 は 30 秒弱（00:23:30〜00:23:59）。manager の起動から報告まで数分。
- 成果物は別途確認した: `python -m unittest` で 9 件成功、CLI は JSON を出し、ファイルがないときは終了コード 2。
- 気づいた点:
  - manager は最初の 1 回、`cd /d/...`（bash の書き方）を PowerShell で実行して失敗し、自分で直した。プロンプトに「`cd` しない、パスは Windows 形式」と書くとよい。
  - `task wait` はカード 1 枚目のジョブが終わった時点で返る（次のカードはまだ planned）。manager は `direction list` を見てもう一度 `run --ready` したので問題なかったが、手順 4 のループが必要な理由はここにある。
  - 失敗の経路（retry、redo、designer への差し戻し）は今回は通っていない。次は、わざと満たせない成功条件のカードで差し戻しを確認する。
  - designer はまだ手作業（Claude Code の会話）。`claude -p --model opus` で呼ぶ designer プロンプトは未作成。
  - manager がしたことはすべて決まった手順で、LLM の判断は 1 度も使っていない。

### 2026-12-07 manager を LLM から ww に置き換えた試行（カード 901、902）

上の試行で manager の仕事が機械的だったので、`tools/ww` の `-Jobs` を manager にした。ww に次の 3 つを足した（Hancho 本体は変更なし）。

| 変更 | 理由 |
|---|---|
| カードの `Depends on: <id>` を読み、ジョブの `dependsOn` にする | 以前の `-Jobs` はカード間の依存を持たず、同じファイルを触るカードは「1 つずつ」流れるだけで順番の保証がなかった |
| `-HanchoTask <id>` でジョブを `taskqueue add --task <id>` で投入する | task に属さない「Job」行にならないように |
| `-HanchoTask` のとき最後に `ww-close`（`task close --result succeeded`）を足す | 全カードと `ww-verify` の成功で task を閉じる。失敗したら止まり、task は開いたまま残る |

selftest（`ww-run.selftest.ps1`）は 205 件すべて成功（新しい 8 件を含む）。

| 役割 | 実体 | 結果 |
|---|---|---|
| designer | Claude Code（Opus 5.5） | ww 形式のカード `ww-data/tasks/901-*.md`、`902-*.md`（`Depends on: 901`、`## Authorised edits`）を書いた |
| manager | `ww-run -Jobs 901,902 -Verify ... -Queue ww-trial -HanchoTask task_7`（LLM なし） | 4 ジョブ（ww-901 → ww-902 → ww-verify → ww-close）を投入しただけで、あとは Hancho が進めた |
| worker | `opencode` / `opencode/deepseek-v4.1-flash`（ww-run の `-Shared`） | 901 は 42 秒、902 は 52 秒。どちらも終了コード 0、`EditViolations` なし |

- task_7 は 00:35:43 に作成し、00:37:21 に `ww-close` が `succeeded` で閉じた（合計約 1 分 40 秒）。manager の LLM のトークンはゼロ。
- 成果物は別に確認した: `python -m unittest` 成功、CLI は JSON を出し、ファイルがないときは終了コード 2。
- 注意: `taskqueue wait ww-trial` は最初の変化ですぐ返った（変化があれば返す作り）。完了を待つなら `task show` を見るか、`taskqueue wait` を繰り返す。
- まだ通していない経路: カードの失敗、ww-watch の止まり検知（終了コード 3・4）から designer への差し戻し。今回の `-Jobs` は `ww-run` を直接使い、`ww-watch` は使っていない。

結論（現時点）: manager は LLM でなくてよい。designer（Opus）→ ww（`-Jobs -HanchoTask`）→ Hancho → opencode の 3 段で回る。失敗したときに designer を起こす仕組みは、次に決める。
