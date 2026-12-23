# 2026-12-23 設計レビュー: カード実行停止の分類・処理・リトライ

- 対象: `main`（Hancho 0.12.4 時点のソース）
- 参照: `doc/20261223-review-2.md`（2026-12-23 の調査レポート）
- 方針: **0.11.4 / `stable` には反映しない。** `main` 系のみを修正する。
- 状態: 設計整理（実装前）

---

## 1. 結論

今回の停止は `find /` や `agy-haiku-5-5` という個別の不具合ではなく、Hancho の次の3つの設計上の混同から起きている。

1. **障害の帰属が粗い**: 1ジョブの停止を、共有エンジン/モデル全体の故障と同一視した。
2. **自動切り替えが不可逆で、検証も戻しもない**: 切り替え先の選定・書き換え・復帰時の扱いが場当たり的で、BT の制約も無視する。
3. **終わりがない・見えない**: 回復不能な対象を無期限に probe し続け、ジョブは失敗にならず `pending` のまま隠れる。

整理すると、**「上がってきた問題の分類が正確にできていない」「分類ごとの処理が明確になっていない」「結果として約200回の無意味なリトライが起きている」** に集約される。

---

## 2. 3つの設計上の混同

### 2.1 障害の帰属が粗い（ジョブ障害か、エンジン障害か）

- `idle_stall` は「このジョブの出力・CPU 活動が止まった」という**ジョブ単位の症状**。
- 現行の `engine_health::IsDownWorthyFailure()` は `idle_stall` を down 対象に含め、タスクキューの失敗確定処理が `MarkDown(engine, model)` を呼ぶ。
- その結果、1ジョブのハングが共有の `engine-health.json` 上で `claude/claude-haiku-5-5` の down になり、同じエンジンを使う他の全ジョブが止まる。
- 実際にはワーカーは完了しており、残った子プロセスが終了を妨げただけだった。claude 自体も5分後の probe で正常と確認された。
- 障害の範囲（job / 実行ラッパー / engine-model / 設定ミス）を分類する軸がない。

### 2.2 自動切り替えが不可逆で、検証も戻しもない

- 待機中ジョブの `hold_reason` を見たキューが、BT の `engines` を無視し、グローバルの worker リストから次の候補を選ぶ。
- コマンド文字列を部分文字列置換するため、`claude` → `agy` の置換がモデル名 `claude-haiku-5-5` の中まで壊し、`agy-haiku-5-5` を作る。
- 書き換え後のコマンドを検証せず、切り替え前の engine/model も保存しない。
- 元エンジンが復帰しても戻す処理がなく、一時的な down が恒久的な停止に変わる。
- 切り替えは `notes` にしか残らず、イベントログに残らない。

### 2.3 終わりがない・見えない

- 壊れたモデル `agy/agy-haiku-5-5` は down のまま、probe 間隔を最大60分に延ばしながら無期限に再確認される（13日で199回）。
- 復帰確認は一時的な障害（レート制限・通信障害）を前提にしており、存在しないモデル名のような恒久的な設定ミスを終端状態にできない。
- `reason` は最初の `rate_limited` のまま、`lastProbeFailure` は `probe_failed` になり、待てば直る故障に見える。
- `HoldReason()` の時刻表示は `since` を使わず現在時刻を返すため、`since` が毎回変わる。
- ジョブは `pending` のまま失敗にならないので、escalate も監督役通知も起きず、`taskqueue why` も「No failure was recorded」と返す。

---

## 3. 6つの問題の詳細

### 問題1: ジョブの `idle_timed_out` を `idle_stall` と分類した

- ワーカーは 14:32:56 に `run.ended`（`completed`）で終了していたが、`ww-run` が終了しなかった。
- 14:42:56 に出力なし600秒で `idle_timed_out` となり、`ClassifyTaskQueueFailure()` は活動イベントがあるため `idle_stall` と分類した。
- この分類は「ジョブが止まって見える」症状は捉えているが、原因（残存子プロセスか、モデル無応答か）と範囲（ジョブ内か、エンジンか）を区別していない。
- プロセスツリーの `find.exe` / `head.exe` は記録されていたが、分類に使われていない。

### 問題2: `idle_stall` を「エンジン全体が死んだ」扱いにして down にした

- `IsDownWorthyFailure()` が `idle_stall` を true とし、失敗確定処理が `MarkDown()` を呼ぶ。
- 1回の失敗で即時 down。回数閾値も、複数ジョブでの再現確認も、ワーカー活動の有無による区別もない。
- `idle_stall` は「このジョブが止まった」であって「このエンジン/モデルが新しいジョブを処理できない」証明ではない。
- ジョブ1件のローカルな異常を、共有リソース全体の故障と同一視した。

### 問題3: 待機中の5枚を、BT の `engines` を無視してグローバル worker リストで書き換えた

- スケジューラは `pending` かつ `hold_reason` ありのジョブに `TryEngineSwitchLocked()` を呼ぶ。
- この関数は `llm::Usable(cfg, kWorker)` を rank 順に取り、現在の engine/model より**後ろ**の候補だけを試す。
- BT の `engines` / `switchEngineOn` は参照しない。BT が作るジョブ JSON にも `engine_switch: false` は入らない。
- そのため claude のみを許可した BT のジョブも書き換えられた。
- 1番目の `opencode` が healthy でも飛ばされたのは、`claude` より前の rank で、`currentIndex + 1` 以降しか見ないため。
- 試行0回の待機ジョブを、他ジョブの down を理由に書き換えている。
- 切り替えは `notes` にだけ書かれ、タスクキューのイベント列に残らない。

### 問題4: 切り替え時にコマンド文字列を壊し、存在しないモデル名にした

- 旧実装は `job.command` に対して `claude` → `agy` を全文置換した後、`claude-haiku-5-5` → 候補モデルを置換していた。
- 1回目の置換でモデル名中の `claude` も `agy` になり、2回目は一致しない。
- 結果は `-Engine agy -Model "agy-haiku-5-5"`。`notes` は候補モデル `Gemini 4 Hydrogen (Medium)` のままなので記録とコマンドが食い違う。
- 書き換え後のコマンドを再パースして検証していない。
- エンジン名・モデル名を自由文字列のコマンドに埋め込み、部分文字列置換で書き換えていることが根本原因。

### 問題5: 元のエンジンが復帰しても、切り替え済みジョブが戻らない

- claude は 14:48:01 に probe 成功で healthy に戻ったが、5枚のコマンドは `agy/agy-haiku-5-5` のまま。
- `JobHoldReasonLocked()` は現在のコマンドから読んだ engine/model の health だけを見る。
- `TryEngineSwitchLocked()` も現在のエンジンより後ろの候補を探すだけ。
- 切り替え前の engine/model を保存するフィールドも、復帰時に戻す処理もない。
- 一時的な5分の down が、壊れたモデルの恒久的な down にすり替わり、期限なしの停止になった。

### 問題6: 壊れたモデルの復帰確認を約200回繰り返し、ジョブも `pending` のまま放置した

- `RecordFailedProbe()` は失敗ごとに `probeCount` を増やし、間隔を 5分 → 10分 → 20分 → 40分 → 60分（上限）と延ばす。
- 上限回数も、成功実績がないモデルを打ち切る条件もない。`status` は `healthy` / `down` の2値だけ。
- 13日間で199回、成功の見込みがない probe を続けた。
- 表示される `reason` は最初の `rate_limited` のまま。`lastProbeFailure` は `probe_failed` に更新されるが、主表示は待てば直る故障に見える。
- `HoldReason()` の時刻表示が `sinceMs` を使わず現在時刻を返すため、`since` が毎回変わる。
- ジョブは `pending` のまま `hold_reason` で止まり、失敗にならないので escalate も監督役通知も起きない。
- 一時的な障害と恒久的な設定ミスを同じ「down → probe で復帰待ち」に流している。

---

## 4. あるべき分類と処理

| 分類 | 例 | 範囲 | 処理 |
|---|---|---|---|
| ジョブ内ハング | 残存子プロセス、ワーカー完了後の終了不全 | ジョブ | エンジンを down にしない。ジョブの再試行・escalate・triage へ |
| 一時的なエンジン障害 | レート制限、通信障害、probe 失敗 | engine/model | down にして間隔を空けて probe。復帰したら未開始ジョブを元に戻す |
| 恒久的な設定ミス | 存在しないモデル名、誤ったエンジン指定 | engine/model | 一定回数で `unusable` の終端状態。probe を止め、切り替え先から外す。ジョブを次候補へ移すか escalate |
| 切り替え | 許可された候補への退避 | ジョブ | ジョブ/BT の許可候補だけを使う。書き換え後を検証。元 engine/model を保存し、復帰時に戻す。イベントに残す |

### 4.1 分類ルール

- `idle_stall` は down 対象から外す。ジョブ単位の失敗として扱う。
- エンジンを down にできるのは、`startup_hang`（イベント0件）、`probe_failed`、レート制限など、エンジン側の異常を示す証拠がある場合に限る。
- `unusable` は通常の down と区別する。probe 対象外で、切り替え先にも使わない。手動 reset / 設定修正でのみ復帰させる。

### 4.2 切り替えルール

- BT ジョブは BT の `engines` に従う。BT が許可した候補以外へキューが切り替えない。
- ジョブに `engine_switch: false`（および互換のため `engineSwitch: false`）があれば切り替えない。
- 切り替えは `-Engine` / `-Model` / `--model` / `-m` の値と `{engine}` / `{model}` プレースホルダだけを書き換える。
- 書き換え後にパースし、意図した engine/model になったことを検証する。
- 切り替え前の engine/model をジョブに保存し、元エンジン復帰時に未開始の pending ジョブだけ戻す。
- 切り替え・復元をイベントと `notes` の両方に残す。

### 4.3 リトライ・終端ルール

- probe 回数に上限を設ける（既定5回）。
- 上限に達した engine/model は `unusable` にし、`nextProbeAt` を無効化して probe を止める。
- `HoldReason()` は `sinceMs` を正しく整形し、`unusable` では「復帰確認を打ち切った」ことと最後の失敗を明示する。
- `taskqueue why` / ダッシュボードで、失敗はないが `hold_reason` で止まっていることを見せる。

---

## 5. 修正対象（実装予定）

- `src/taskqueue.cpp`
  - `engine_switch` / `engineSwitch` の解釈
  - BT 許可候補のジョブへの引き渡しと、キュー切り替えの候補制限
  - コマンド書き換えの構造化・検証
  - 切り替え状態の保存、元エンジン復帰時の戻し
  - 切り替え・復元イベントの記録
  - `idle_stall` で `MarkDown` しない
- `src/engine_health.cpp` / `src/engine_health.h`
  - `idle_stall` を down 対象から除外
  - `unusable` 状態と probe 上限
  - `HoldReason()` の時刻修正と理由表示
  - `ProbeDue` / `IsDown` / イベントの整理
- `src/bt_manager.cpp` / `src/behavior_tree.h` / `src/behavior_tree_exec.cpp`
  - BT の `engines` をジョブへ伝える
- `src/cli.cpp` / `src/gui_dashboard.cpp`
  - `unusable` の表示、長時間待機の可視化
- `tests/taskqueue_smoke.cpp` ほか
  - `idle_stall` で down にならない
  - モデル名が壊れない
  - BT が許可しないエンジンへ切り替わらない
  - 元エンジン復帰で戻る
  - probe 上限で `unusable` になり probe が止まる
  - `since` の表示が変わらない

---

## 6. スコープ外

- 5枚のカードの再登録・再実行（このリポジトリには対象データがない）
- `stable` / 0.11.4 へのバックポート
- ワーカーへの `find /` 禁止ルール追加（症状対策であり、今回の主因ではない）
