# 2026-12-23 トリアージ仕様＆実装レビュー: なぜ「人間が何をすればいいのかわからない」のか

- 対象: `src/triage.h`, `src/triage.cpp`, `src/triage_manager.h`, `src/triage_manager.cpp`, `src/triage_text.cpp`, `src/gui_dashboard.cpp`（トリアージダイアログ）, `doc/terminology.md`, `doc/obsoleted/triage.md`
- 観点: 人間（オペレーター）の判断体験・仕様の一貫性・UI とバックエンドの整合性・再設計案および具体的な修正方法

---

## 1. 結論（なぜ人間が迷子になるのか）

トリアージは本来、**「止まった仕事に対して、人間が最小の判断で次に進めるための受信箱（Inbox）」** であるはずです。
しかし現行の仕様と実装は、次の **5 つの構造的問題** が重なり、人間が画面を開いても「結局、自分は何をすれば終わるのか」が分からない状態になっています。

1. **「押してもエラーになる／何も起きない／説明と違う動作をする」候補とボタンが多すぎる**
   - 画面上に堂々と「★ 推奨」として出てくる候補や、説明に「ログを開きます」「変更してやり直します」と書いてある候補の多くが、バックエンド未実装・UI 入力欄欠落・何もしないダミー実装になっている。
2. **「1 direction = 1 カード」移行（102-10）が中途半端で、実運用で操作不能（デッドロック）に陥る**
   - 既定モード（`semi`）では、`direction_failure` が発生した瞬間に原因を見ず自動で 1 回リトライされ、再失敗しても **新しいカードが作られず「処置済み／要フォロー」になり、全操作ボタンが無効化されて人間が手を出せなくなる**。さらに KPI タイルをクリックすると 0 件になるバグもある。
3. **状態モデルとフィルタが過剰で、「自分の ToDo」が見えない**
   - 1 枚のカードに `state`（4種）× `lifecycle`（7種）× `outcome`（6種）× `handoff`（5種）× `adviceState`（5種）の **5 軸の状態** があり、画面上部に **14 個のチェックボックス＋8 個の KPI タイル＋11 列の一覧** が並ぶ。「処置済」「処置済み」「確認済み」「要フォロー」「対応中」の違いが直感的に分からない。
4. **「その場で実行する処置」「閲覧するだけの動作」「外部で直してから戻る作業」が同じラジオボタンに混在し、出口（完了条件）が見えない**
   - 実行ボタン 1 つ、個別アクションボタン 7 個、一覧全体ボタン 6 個の計 13 ボタンが並び、`fix_spec` ラジオと「🤖 解決させる」ボタンが重複、`ignore` ラジオと「🚫 無視」ボタンと「✔ 判断済みにして全部消す」と「🧹 クリア」が乱立している。
5. **世代の異なる仕様（旧 9 種別カード vs 新 `direction` カード）が 1 画面に混在している**
   - `doc/terminology.md` では「triage card = 失敗した direction。プロセスは通知であってカードではない」と定義しているのに、実装・GUI は旧来の 9 種別（`job_failure`, `direction_failure`, `bt_escalation_failure`, `bt_foreach_failure`, `lineage_repeated_failure`, `process_failure`, `timing_divergence`, `resource_wait`, `routine_stale_failure`）をすべて抱えたまま、新種別の GUI 対応が抜け落ちている。

---

## 2. 人間を詰ませる「致命的な仕様・実装の破綻」

UX の議論以前に、**現行コードの時点で仕様通り動かず人間が行き詰まるバグ**が多数あります。

### 2.1 [致命的] `direction_failure` の自動リトライ→再失敗デッドロック（全ボタン無効化）

現在の通常運用（direction 付きのタスク／BT、`triage_mode = "semi"` 既定）で、次の連鎖が起きます。

1. `BuildDirectionFailureCard()`（`src/triage.cpp:823, 919-922`）は、**失敗原因（ビルドエラー／テスト失敗／認証エラー等）を一切見ずに一律 `candidateId: "retry"`, `confidence: "high"`, `safe: true` を設定**し、キーを試行回数なしの **`"dir:" + dir.id`** にする。
2. 既定の `triage_mode = "semi"` により、`TriageAutoChoice()`（`src/triage.cpp:1737-1770`）が自動で `retry` を即実行する。
3. `DecideInternal()` が direction をリトライし、カードの `state` を **`"acted"`** に変える（`src/triage_manager.cpp:1395`）。
4. リトライ後に再び失敗すると、`BuildDirectionFailureCard()` が再び同じキー `"dir:" + dir.id` を生成するが、`MergeTriageCards()`（`src/triage.cpp:1563-1575`）は既存カードが `state == "acted"` のため **完全に無視する**（再オープンも新カード生成もされない）。
5. `TriageOutcome()`（`src/triage.cpp:1999, 2020`）は `state == "acted"` かつ `failed` のため **`outcome.state = "not_rerun"`（「再実行されていない」という誤表示）** を返し、`lifecycle = "follow_up"`（「要フォロー」）になる。
6. GUI（`src/gui_dashboard.cpp:24472-24520`）は `const bool pending = state == "pending";` で操作可否を決めているため、**`acted` + `要フォロー` のカードではラジオボタン・実行・無視・LLM 相談・解決させる・手動処置のすべてが無効（disabled）になる**。

**人間から見える現象**: 画面に赤字で「要フォロー (1)」と出ているのに、開いても押せるボタンが 1 つもない。

### 2.2 [致命的] `direction_failure` に対する GUI の対応漏れ（KPI クリックで 0 件・ログ開けない・名前が出ない）

- **KPI カウントとフィルタの不一致**:
  - Core 側（`src/triage_manager.cpp:917`）は `pendingTask` に `direction_failure` を加算している。
  - GUI 側（`src/gui_dashboard.cpp:24628`）は `if (key == L"pendingTask") return state == "pending" && (kind == "job_failure" || kind == "bt_escalation_failure");` となっており **`direction_failure` が抜けている**。
  - 結果: KPI タイル「タスク判断待ち」が赤字で `3` と出ているのに、クリックすると一覧が **0 件** になる。
- **「📄 ログを開く」が無言で動かない**（`src/gui_dashboard.cpp:25651`）:
  - `target.value("jobId", "")` のみ見ており、`direction_failure` が持つ `failedJobIds` 配列を参照していないため、ボタンを押しても何も起きない。
- **一覧の表示が壊れている**（`src/gui_dashboard.cpp:24059, 24075, 24124`, `src/triage_text.cpp`）:
  - `TriageKindLabel()` に `direction_failure` がなく生の `"direction_failure"` が出る。
  - `TriageTargetText()` は `directionId` を参照しないため、対象列がキュー名だけになる（または `dir:...` の生キー）。
  - `TriageRowKeyFor()` も未対応。

### 2.3 [致命的] 選んでもエラーになる／説明と違う挙動をする「壊れた候補」一覧

UI に表示される候補のうち、**半数近くが実装と食い違っています**。人間が画面の説明を信じて押すほど裏切られる状態です。

| 候補 ID | 画面の表示・説明 | 実際に起きること | 該当箇所 |
|---|---|---|---|
| `retry_with_change` | 「Retry with changes — モデルやエンジンを変えて再実行」（`startup_hang` 等で **★ 推奨** に出る） | `DecideInternal` に分岐がなく **`unsupported candidate: retry_with_change` エラー** | `src/triage.cpp:527,551,593` / `src/triage_manager.cpp:1132-1350` |
| `recover_workspace` | 「Recover from existing workspace」（後続 2 件以上ブロック時に出現） | `DecideInternal` に分岐がなく **`unsupported candidate: recover_workspace` エラー** | `src/triage.cpp:697` / `src/triage_manager.cpp:1132-1350` |
| `bt_resume` | 「ツリーを再開 — 回答を指定して手続を再開します」 | GUI に回答（`params.answer`）の入力欄がなく、実行すると必ず **`bt_resume requires params.answer` エラー** | `src/triage_manager.cpp:1299` / `src/gui_dashboard.cpp:25596-25610` |
| `investigate` | 「原因を調査 — **ログを開いて原因を調べます。**」 | **ログを一切開かない。** `state = "acted"` とメモ記録だけが行われ、カードが「要フォロー」に変わってボタンが死ぬ | `src/triage_text.cpp:365` / `src/triage_manager.cpp:1318` |
| `show_holder` | 「保持ジョブを表示 — リソースを保持しているジョブを表示します」 | **何も表示しない。** `"Recorded show_holder for the dashboard to handle."` を記録して `acted` になるだけ | `src/triage_manager.cpp:1346` |
| `redo`（`direction_failure`） | 「Rescue with changes — **変更した指示で**後続 direction を作る」 | GUI に変更内容の入力欄がない。既存の失敗ジョブ／カードを **変更なしのまま** 再投入する（`retry` との違いが不明） | `src/triage.cpp:891` / `src/triage_manager.cpp:1148-1216` |
| `retry` / `cancel`（`bt_foreach_failure`） | 「Retry failed forEach items」「Cancel BT」 | `target` に `jobId` も `directionId` もないのに `DecideInternal` が `jobId` を参照するため、**どちらも `job target is missing` 等で必ずエラー** | `src/triage.cpp:1191-1197` / `src/triage_manager.cpp:1234,1273` |
| `retry`（`routine_stale_failure`） | 「Retry — Run the same routine again」 | `target` に `jobId` がないため **`job target is missing` エラー** | `src/triage.cpp:1490` / `src/triage_manager.cpp:1234` |

### 2.4 [重大] ボタン・要約・LLM 相談の裏のバグ（説明と動作の食い違い）

1. **「🧹 クリア」ボタンがツールチップと逆の動作をする**（`src/gui_dashboard.cpp:25335, 25676`）
   - ツールチップ: 「確認済み・判断済みのカードを一覧から消します。**判断待ちのカードは残ります。**」
   - 実コード: `for (const auto& card : ds->rows) ds->dash->hiddenTriageCards.insert(...)` — **判断待ちも含めて表示中の全行を非表示にする**。KPI は赤字のまま残るのに一覧から消えるため混乱する。
2. **「迷うときだけ (`uncertain`)」が実質「毎回 (`always`)」になっており、`process_failure` 除外ガードが死んでいる**（`src/triage.cpp:1675, 1691`）
   - L1675 で `if (Array(info, "summary").empty()) return true;` が先頭に置かれているため、初期状態で `info.summary` を持たない全カード（`process_failure` を含む）が即座に `true` になり、L1691 の `if (String(card, "kind") == "process_failure") return false;` が到達不能（デッドコード）になっている。
3. **LLM 助言にログダイジェストが一度も渡っていない**（`src/triage.cpp:1787-1792`）
   - `BuildTriageCardLogDigests()` が `String(item, "type")` と `item["value"]` を探しているが、実際の `info` 配列は `"k"` と `"v"` を使っているため、常に空になる。
4. **自動処置されたカードに LLM 要約が表示されない**（`src/triage.cpp:1592-1597`, `src/triage_manager.cpp:635-652`）
   - `advice.summary` を `info.summary` に昇格させる処理が `MergeTriageCards()` の `state == "pending"` 分岐にしかない。そのため、`PumpAdvice()` で助言完了直後に `TriageAutoChoice()` で `acted` になると、情報ペイン先頭の「要約」はずっと `—` のままになる。

---

## 3. UX・仕様設計レベルの問題（バグを直しても残る「わかりにくさ」）

仮に第 2 章のバグをすべて修正しても、現行のトリアージ仕様には **「人間が何をすればいいか」を分かりにくくする設計上の問題** が残ります。

### 3.1 状態が 5 軸に分かれすぎていて、今やるべきことが読めない

現在の画面には以下の要素が同時に存在します。
- **フィルタチェックボックス 14 個**: 判断待ち / プロセス判断待ち / タスク判断待ち / 自動処置・未確認 / 対応中 / 再実行中 / 完了待ち / 要フォロー / 処置済 / 未完了 / すべて / 処置済み / 無視 / 自然解消
- **KPI タイル 8 枚**: タスク判断待ち / プロセス判断待ち / 対応中 / 再実行中 / 完了待ち / 要フォロー / 自動・未確認 / 処置済
- **一覧テーブル 11 列**: 発生 / ライフサイクル / 種別 / 対象 / 推奨 / LLM 相談 / 対応 / 判断 / 結果 / 確認 / 更新

**何が問題か**:
- 「**処置済**（`done` = lifecycle）」と「**処置済み**（`acted` = state）」と「**確認済み**（`reviewed` = decision）」が別フィルタ・別列として併存しており、作成者以外には違いが判別できない。
- 「判断待ち」「対応中」「再実行中」「完了待ち」「要フォロー」のうち、**人間が今クリックすべきなのはどれで、放置して待つべきなのはどれか**が視覚的に分かれていない。

### 3.2 「今あなたがすること」がカードに書かれていない

カードを選んだときに目に入るのは、左の 7 区分テーブル（要約・目的・原因・背景・環境・条件・理由）と、右の 4 ブロックテキスト（助言・判断・ライフサイクル・結果）＋最大 8 個のラジオボタン＋理由欄＋最大 7 個の個別ボタン＋6 個の一覧ボタン（**計 13 ボタン**）です。

- **「📋 プロンプトをコピー（手動で処置）」を押した後のゴールが不明**:
  - コピーした瞬間にカードが「対応中 (`handling`)」になるが、別アプリ（Claude 等）で直したあと、**人間がこの画面に戻って「どのボタンを押せば完了になるのか」が一切書かれていない**（ジョブを自分で再実行すれば自然解消するのか、ここで `retry` か `ignore` を押すのかが分からない）。
- **「要フォロー (`follow_up`)」の出口が不明**:
  - 「再実行されていない」と出ても、カードが既に `acted` なので何も押せない。人間は「タスク一覧に戻って探して手動リトライするのか？放置していいのか？」と迷う。
- **「LLM に相談」「解決させる（バッチ）」「プロンプトをコピー」の役割差が初見で分からない**:
  - ボタン名だけでは「相談＝読むだけ／解決させる＝自動でコードや設定を直して実行までやる／プロンプトコピー＝自分の別チャットでやる」という責任範囲の違いが伝わらない。

### 3.3 同じアクションへの入口が重複している

- **Supervisor に任せる**: ラジオボタン「仕様を修正 (`fix_spec`)」＋「▶ 実行」 と 「🤖 解決させる（バッチ）」ボタンが内部的に全く同じ `Handoff()` を呼ぶ。
- **対応不要で閉じる**: ラジオボタン「無視 (`ignore`)」＋「▶ 実行」 と 「🚫 無視」ボタン と 「✔ 判断済みにして全部消す」 と 「🧹 クリア（非表示）」の 4 つがあり、しかも `クリア` だけは判断を記録しない見た目隠し。
- **ログを見る**: ラジオボタン「原因を調査 (`investigate`)」と「📄 ログを開く」ボタンが並んでいる（前者は実はログを開かない）。

### 3.4 そもそもトリアージに「人の判断が不要なもの」が混ざっている

- `timing_divergence`（見積もり乖離）や `resource_wait`（リソース待ち）は、失敗でも障害でもなく通常運用上の情報であり、「失敗の対処（トリアージ）」に混ぜるとノイズになる。
- `process_failure` は `doc/terminology.md` で「通知であってカードではない」と再定義されたにもかかわらず、KPI の 1 枠とカード群を占め続けている。
- なお Web UI（`src/webui/`）にはトリアージ画面自体が存在せず、ダッシュボード（Win32 GUI）と CLI/MCP に機能が偏っている。

---

## 4. あるべきトリアージ仕様の再設計案（人間が迷わないモデル）

### 4.1 設計原則: 「トリアージ = 人間の受信箱（Inbox）」

トリアージ画面の役割を **「止まった仕事に対して、人間が次の 1 手を決める場所」** に徹底して絞ります。

#### 状態は「人間の ToDo」基準の 4 つだけに見せる

内部の細かい状態（`outcome`, `handoff`, `branch` 等）は詳細テキストに回し、人間が見る分類（タブ／フィルタ／KPI）は **4 つだけ** に圧縮します。

| タブ（人間向け状態） | 意味 | 人間がすること |
|---|---|---|
| **1. 要判断**（Action Required） | 失敗・停止して人の判断を待っている（再失敗も含む） | **ここで 1 つ選んで実行する** |
| **2. 進行中**（In Progress） | 再実行中 / バッチ AI 対応中 / 手動対応中 / 後続待ち | **待つだけ**（手動対応中なら作業後に「完了/再実行」を押す） |
| **3. 自動処理・要確認**（Auto-handled） | Hancho が自動で再試行・調整したもの | **結果を見て「OK（確認）」を押す**（不服ならやり直す） |
| **4. 完了**（Done） | 成功 / キャンセル / 対応不要で閉じたもの | **なし**（履歴閲覧のみ） |

- 14 個のチェックボックスと 8 枚の KPI タイルを、この **4 タブ（＋種別フィルタが必要ならドロップダウン 1 個）** に整理する。
- 「要判断 = 0 かつ 自動・要確認 = 0」なら **人間がやることはゼロ** だと一目で分かる。

### 4.2 カード最上部に「今あなたがすること（1 ブロック）」を固定表示する

情報テーブル 7 区分より上に、**誰でも 3 秒で状況と自分の役割を把握できるヘッダーカード** を置きます。

```text
[要判断] カード #1210c / ビルド＆テスト失敗（2回目）
■ 何が起きたか: build ジョブが exit 1 で失敗（リンクエラー: foo.obj 未解決）
■ なぜ止まったか: 1回目の自動リトライでも同じエラーで失敗したため停止
■ あなたに決めてほしいこと:
   コード修正が必要そうです。「AIに直して再実行させる」か、自分で直してから「再実行」を押してください。
```

- どの状態でも必ず **「あなたに決めてほしいこと / いま必要な操作」** を 1〜2 文で表示する。
  - `進行中（手動対応中）` なら: 「手元のチャットで修正が終わったら、ここで『再実行』または『対応不要で閉じる』を押してください。」
  - `自動・要確認` なら: 「Hancho がタイムアウトを 2 倍にして自動再実行し、成功しました。問題なければ『確認OK』を押してください。」

### 4.3 人間の選択肢（処置）を「本当に動く 4 系統」だけに絞る

**ルール: 「候補（Decision）」には、実行したら確実に状態が前に進む処置だけを入れる。閲覧やメモだけの候補は作らない。**

| 系統 | 具体的な操作 | 実行時に起きること | 必要な追加入力 |
|---|---|---|---|
| **① やり直す** | そのまま再実行 / タイムアウト延長して再実行 / エンジン・モデルを変えて再実行 / 指示を変えてやり直し（`redo`） | 実際にジョブ／BT／direction を再起動し、カードは「進行中」へ移る | 延長時は倍率、変更時は変更先エンジン/モデル、やり直し時は修正指示テキスト（ダイアログまたは入力欄） |
| **② AI に任せて直す** | バッチ AI に修正＋再実行を任せる（旧 `fix_spec`＋`解決させる` を 1 本化） | 非対話 Supervisor を起動し、カードは「進行中（AI 対応中）」へ移る | 任意の補足メモ |
| **③ 自分で直す／答える** | 対話用プロンプトをコピーして自分で直す / （escalate なら）回答を選んで再開する | コピーして「進行中（手動対応中）」へ移る（**ボタンは無効化せず、修正後に再実行／閉じるが押せる**）。escalate なら回答を送って再開 | escalate 再開時は `expect` 選択肢コンボ or 回答欄＋理由 |
| **④ 閉じる（終わらせる）** | キャンセル / 対応不要（無視） | 対象をキャンセルまたはクローズし、カードは「完了」へ移る | 理由（必須） |

**候補から削除して独立したツールボタン（カード状態を変えない閲覧操作）に分離するもの**:
- `investigate` → 候補から削除。「📄 ログを見る」ボタンに一本化（`direction_failure` や `process_failure` でも確実にログを開く）。
- `show_holder` → 候補から削除。「🔒 保持ジョブを見る」ボタンで該当ジョブ詳細を開く。

**右ペインのボタン数を 7 個 → 実質 3〜4 個に削減する**:
- 主操作（選んだ処置を実行する 1 ボタン、例: `▶ 実行: AI に直して再実行させる`）
- 補助閲覧（`📄 ログを見る`、`🤖 AI に助言を求める` ※未相談/失敗時のみ）
- クイック終了（`🚫 対応不要で閉じる`）
- 自動処置カードのみ `✓ 確認OK` を表示
- 重複していた `fix_spec` ラジオと「🤖 解決させる」ボタンを統合し、「🧹 クリア（判断待ちまで隠す）」は **「完了済みを非表示」** に改名・限定する。

### 4.4 `direction_failure` のライフサイクルを破綻しない仕様に直す

1. **再失敗しても手詰まりにしない**:
   - リトライした direction（またはジョブ）が再び失敗したら、既存カードを **`state = "pending"` にリオープン**（過去の処置履歴は `history[]` 配列に積む）するか、試行回数付きキー（`dir:<dirId>#<failedRevision>`）で新しい `pending` カードを作る。
   - **「失敗して止まっているのに全ボタンが disabled」という状態を仕様上あり得なくする**。
2. **原因を見ずに自動リトライしない**:
   - `BuildDirectionFailureCard()` は内部の `failedJobs` の `failureClass` / `suggestedAction` を集約する。
   - 全失敗ジョブが明確な一時障害（`killed`, `crash`, `timeout(progressing)` 等）のときだけ `retry (high)` を推奨し、それ以外（`nonzero_exit`, `check_failed`, `auth_error`, `permission_denied`, 複数原因混在など）は `confidence: "medium"` または `"low"` にして **勝手に自動リトライさせない**。

---

## 5. 詳細な修正方法（段階的実装計画）

### Phase 1: 即効バグ修正（詰み・エラー・嘘の表示をゼロにする）

#### 1-1. `direction_failure` のデッドロックと自動リトライ暴走を止める
- **`src/triage.cpp:823-925` (`BuildDirectionFailureCard`)**:
  - 失敗ジョブの `failureClass` / `suggestedAction` を集約して推奨を決める：
    - 全失敗ジョブが一時的障害（`crash` / `killed`）なら `candidateId = "retry"`, `confidence = "high"`。
    - タイムアウト進行中（`progressing`）なら `retry`（`medium`）。
    - それ以外（通常のビルド／テスト失敗、`auth_error`, `permission_denied`, `unknown` 等）は `candidateId = ""` または `"redo"`（`confidence = "low"`〜`"medium"`、`needsHuman` 判定も引き継ぐ）にし、`semi` モードでの無条件自動リトライを止める。
  - キーに最新失敗の世代（例: 失敗ジョブ群の最大試行回数合計や最新終了時刻ハッシュ `dir:<dirId>#<gen>`）を含めるか、`MergeTriageCards()`（`src/triage.cpp:1563`）で `kind == "direction_failure"` かつ前回決定後に新たな失敗が起きた場合は `state = "pending"` に再オープンし、直前の `decision` を `decisionHistory` 配列に退避する。
- **`src/triage.cpp:1987-2031` (`TriageOutcome` の `direction_failure`)**:
  - 決定時刻（`decision.at`）以降に失敗ジョブの試行回数が増えている場合は `"not_rerun"` ではなく `"failed_again"` を返すようにする。

#### 1-2. `direction_failure` の GUI 断絶を直す
- **`src/gui_dashboard.cpp:24628` (`TriageCardMatchesFilter`)**:
  ```cpp
  if (key == L"pendingTask")
      return state == "pending" &&
             (kind == "job_failure" || kind == "bt_escalation_failure" ||
              kind == "direction_failure" || kind == "bt_foreach_failure" ||
              kind == "lineage_repeated_failure");
  ```
- **`src/gui_dashboard.cpp:24059` (`TriageKindLabel`) & `24075` (`TriageRowKeyFor`) & `24124` (`TriageTargetText`)**:
  - `direction_failure`, `bt_foreach_failure`, `lineage_repeated_failure`, `routine_stale_failure` を `TriageLabel(..., "kind", kind)` 経由で日本語表示し、`TriageRowKeyFor` では `ListRowKey::TriageFailure` にマップする。
  - `TriageTargetText` の参照キー先頭に `"directionId"`, `"routine"` を追加し、`direction_failure` では `info.background.directionTitle`（または `directionId`）＋失敗件数（例: `card-1210c (2 failed)`）を表示する。
- **`src/gui_dashboard.cpp:25651` (`btnLog`)**:
  - `target.jobId` が空のとき、`target.failedJobIds` の先頭ジョブ ID、または `target.btId`、または `process_failure` の `info.cause.logFile` をフォールバックで開くようにし、`process_failure` でも `logFile` があれば「📄 ログを開く」を有効にする。
- **`src/triage_text.cpp`**:
  - `TranslateToken("kind", ...)` に `direction_failure`（指示の失敗）, `bt_foreach_failure`（forEach 失敗）, `routine_stale_failure`（古いルーチン失敗）を追加。
  - `TriageCandidateLabel` / `TriageCandidateEffect` に `redo`, `retry_with_change`, `recover_workspace`, `update_routine` の日本語・英語・スペイン語訳を追加。

#### 1-3. 壊れた候補をすべて直す（実行可能にするか閲覧ボタンへ分離）
- **`investigate` と `show_holder`**:
  - `src/triage.cpp` の候補配列から削除する（あるいは残す場合でも GUI の「▶ 実行」で `triage_decide` を呼ばず、ログを開く／保持ジョブ詳細を開く純粋な閲覧動作にする）。
- **`retry_with_change`** (`src/triage_manager.cpp:1234` 付近):
  - `DecideInternal` に実装を追加する：`params.engine` / `params.model`（または `params.command`）を受け取り、モデル変更承認チェックの上で `TaskQueueUpdate` → `TaskQueueRetry` を実行する。GUI で `retry_with_change` が選ばれたときは承認済み worker 候補コンボボックスを表示する（入力 UI が間に合うまでは `Handoff` へ誘導するか候補から外し、`unsupported candidate` を絶対に出さない）。
- **`recover_workspace`** (`src/triage.cpp:697`):
  - 実態が「Supervisor に既存 worktree 上で修正させる」なら `Decide()` で `fix_spec` 同様に既存 `cwd` 指定付き `Handoff` に繋ぐ。実装しないなら候補に追加しない。
- **`bt_resume`** (`src/gui_dashboard.cpp:25130, 25596`):
  - `bt_resume` ラジオ選択時に、カードの `info.background.options`（`expect` 一覧）を並べた回答コンボボックス（または自由入力欄）を表示し、`params["answer"]` として `triage_decide` へ渡す。
- **`redo`** (`src/gui_dashboard.cpp`, `src/triage_manager.cpp:1148-1216`):
  - `redo` 選択時は「変更する指示／補足」入力欄を表示し、空なら確認または `CardRedo` / 新ジョブの `instructions`・`summary` に反映する。何も変えないなら `retry` との差を UI 上で明示する。
- **`bt_foreach_failure` / `routine_stale_failure`** (`src/triage_manager.cpp:1234, 1273`):
  - `bt_foreach_failure`: 候補 ID を `bt_retry` / `bt_cancel` に統一し、`target` に `nodeId`（`g.parentKey`）を入れる（既存の `bt_retry` / `bt_cancel` 分岐がそのまま動く）。
  - `routine_stale_failure`: `candidateId == "retry"` で `target.routine` が非空なら `RoutineRun` ハンドラを呼ぶ分岐を追加する。

#### 1-4. ボタン・要約・LLM 相談の裏バグを直す
- **`btnClear`** (`src/gui_dashboard.cpp:25676`):
  - ツールチップの記載通り、`if (card.value("state", "") == "pending") continue;` を入れて判断待ちカードは絶対に隠さないようにする。
- **`BuildTriageCardLogDigests`** (`src/triage.cpp:1787-1792`):
  - `"type"` → `"k"`、`"value"` → `"v"` に修正する。
- **`TriageNeedsLlm`** (`src/triage.cpp:1675-1691`):
  - `if (String(card, "kind") == "process_failure") return false;` を L1675 より前に移動する。
  - また `uncertain` モードで本当に迷うときだけ相談するなら、`Array(info, "summary").empty()` を無条件 `true` にする条件を見直す（例: 確信度が `high` かつ決定論的要約が十分なら LLM を呼ばない、または `triage_llm_mode` の説明を「要約未生成カードは 1 回相談」に合わせる）。
- **`PumpAdvice`** (`src/triage_manager.cpp:635-652`):
  - `ParseTriageAdvice` 成功直後に、その場で `(*found)["info"]["summary"]` にも `advice["summary"]` を書き込む（次回 `MergeTriageCards` 待ちにせず、直後に自動処置されても要約が残るようにする）。

---

### Phase 2: UI と状態モデルの簡素化（人間が 3 秒で次の一手を判断できる画面へ）

1. **上部フィルタ＆KPI の 4 タブ化**（`src/gui_dashboard.cpp`）:
   - 14 チェックボックス＋8 KPI タイルを、**「要判断」「進行中」「自動・要確認」「完了」** の 4 タブ（件数バッジ付き）に集約する。
   - 一覧テーブルの 11 列を **6 列**（状態 / 発生時刻 / 対象 / 何が起きたか / AI・Hancho の推奨 / 対応状況）に圧縮し、重複列（ライフサイクル・判断・結果・確認）を整理する。
2. **「今あなたがすること」バナーの追加**:
   - 詳細ペイン最上部に、カード状態と推奨から生成した **1〜2 行の行動ガイド** を強調表示する。
   - 手動対応中（`manual.state == "working"`）のカードには「修正が終わったら下の『再実行』または『対応不要で閉じる』を押してください」を明示し、全ボタンを有効のままにする。
3. **重複ボタンの統合**:
   - `fix_spec` ラジオを廃止して「🤖 AI に直して再実行させる（バッチ）」に一本化（またはラジオ側に統一して単独ボタンを廃止）。
   - `ignore` ラジオと「🚫 無視」ボタンの重複を整理（主操作＝選んだ処置を実行、副操作＝「🚫 対応不要で閉じる」）。
   - 「🤖 LLM に相談」は「💡 AI に分析してもらう（読み取り専用・変更なし）」、「🤖 解決させる」は「🛠 AI に修正＋再実行を任せる（バッチ）」のように、**ファイル変更・実行を伴うかどうか**をラベルだけで判別できるようにする。

---

### Phase 3: トリアージ対象の整理と仕様の一本化

- `doc/terminology.md` の定義（`triage card = 失敗した direction`）と実装（9 種別）のズレを解消する。
  - `timing_divergence` と `resource_wait` はトリアージカードから外し、ダッシュボードの「情報／監査」枠へ移す（または既定オフ＋トリアージ KPI 対象外を徹底）。
  - `process_failure` は `terminology.md` 通り「単発プロセスの通知」として扱うか、残すなら「再起動」「ログを見る」「確認済み」の 3 操作だけに割り切った軽量表示にする。
  - `doc/obsoleted/triage.md` ではなく現行の正式仕様書（例: `doc/triage-spec.md`）を 1 本にまとめ、Web UI にも最低限の一覧・判断操作を追加して操作経路を揃える。

---

## 6. 確認用テスト観点（Phase 1 完了時に最低限通すべきケース）

1. **`direction_failure` 自動リトライ＆再失敗**:
   - ビルドエラー（`nonzero_exit`）の direction が `semi` モードで勝手に自動リトライされないこと。
   - 人が `retry` を選んで再失敗したとき、カードが再び `pending`（または新規 `pending` カード）になり、全操作ボタンが有効なままであること。
2. **GUI フィルタ＆ログ一致**:
   - `direction_failure` が 1 件 `pending` のとき、KPI「タスク判断待ち」が `1` になり、クリックして開いた一覧にも 1 件表示され、「📄 ログを開く」で失敗ジョブのログが開くこと。
3. **全候補の実行疎通テスト**:
   - `BuildTriageCandidates` / `BuildProcessTriageCandidates` / `BuildRoutineStaleFailureCard` が生成する **すべての候補 ID** に対して `Decide()` が `unsupported candidate` や `job target is missing` を返さないことを自動テスト（`tests/triage_smoke.cpp`）で網羅検証すること。
4. **`btnClear` と `TriageNeedsLlm` と `LogDigests`**:
   - `クリア` で `pending` カードが消えないこと。
   - `uncertain` モードで `process_failure` が勝手に LLM 相談に送られないこと。
   - `BuildTriageAdvicePacket` に `logDigests` が正しく添付されること。
