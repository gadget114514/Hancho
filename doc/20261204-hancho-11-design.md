# Hancho 拡張ギャップ分析・詳細設計書（案 A 対応）

> **文書の位置づけ**: [doc/20261204-hancho-11.md](./20261204-hancho-11.md) の要件と、現行 Hancho ソースコード（`src/`）との**ギャップ分析**を行い、Phase 0〜3 の実装にそのまま落とせるレベルの**詳細設計**を定義する。
>
> **記述方針**: 現行実装の事実（ファイルパス・構造体名・関数名）はすべて実コード確認結果に基づき、未実装部分は拡張設計として明確に区別する。

---

## 1. 現行実装とのギャップ分析（Gap Analysis）

現行コードベースにはすでに、シリアル／排他実行の強力な基盤（`resources` ロック、`idle` ハング検知、`defer` (exit 75)、`engine_health`、glob ベース `foreach`、`PC_BT_RESULT_FILE`）が実装されている。一方で、**並列開発チーム（`worktree` 分離・JSON 配列 `forEach`・ノードマクロ `template`・グローバル同時実行制御・`agy-swarm` 有界実行）** には明確なギャップが存在する。

### 1.1 ギャップ一覧マトリクス

| # | 領域 | 要件（20261204-hancho-11.md） | 現行 Hancho 実装の正確な状態 | ギャップ・課題 | 優先度 |
| :-: | :--- | :--- | :--- | :--- | :---: |
| **G1** | **動的ファンアウト (`forEach`)** | JSON 配列入力 (`items` / `itemsFile`)、`keyExpr`、`concurrency`、`maxItems`、`emptyBehavior`、`onItemFailure`、`resultsFile`、親単位 `triage` 集約、途中再開 (`bt retry --from`) | [behavior_tree_parse.cpp](file:///D:/wsgit/Hancho/src/behavior_tree_parse.cpp#L532-L590) / [behavior_tree_exec.cpp](file:///D:/wsgit/Hancho/src/behavior_tree_exec.cpp#L255-L319) に **`type: "foreach"`（小文字）** が存在。ただし **`glob` ベースのみ**（`glob`, `as`, `mode: "sequence"\|"parallel"\|"all"`, `exclude`, `minMatches`, `do`）。 | ・JSON 配列入力 (`items` / `itemsFile`) 未対応<br>・`concurrency` 数値上限・`maxItems` ガードなし<br>・`keyExpr` / `resultsFile` / `onItemFailure` なし<br>・`foreach`（小文字）と `forEach`（CamelCase）の命名統一・互換維持が必要<br>・親 `forEach` 単位での `triage` 集約なし | **Phase 1** |
| **G2** | **前処理 `job` の JSON 出力 (`outputJsonFile`)** | `job` (`exec`) ノードが生成した JSON ファイルをロードし `${<job.id>.output.<path>}` として参照可能にする | `agent` (`worker`) ノードのみ `PC_BT_RESULT_FILE` + `outputSchema` 経由で `StoreWorkerOutputs` が `${<node>.output.*}` を格納（[bt_manager.cpp](file:///D:/wsgit/Hancho/src/bt_manager.cpp#L426-L440)）。`exec` (`job`) には `outputJsonFile` が存在しない。 | ・`BtNode` / `BtJobSpec` / `RunningJobInfo` に `outputJsonFile` が未実装<br>・`exec` 完了時の JSON パース・サイズ上限チェック・変数展開登録が未実装 | **Phase 1** |
| **G3** | **BT テンプレート機構 (`type: "template"`)** | BT ノードとしての 1 階層マクロ展開、パラメータ置換、自動名前空間化、`expanded.json` 保存、`bt expand`、`bt templates list --json`、組み込み 3 種追加 | [bt_templates.h](file:///D:/wsgit/Hancho/src/bt_templates.h#L355-L390) は「トップレベル BT ひな形文字列を `bt template <name>` で返す」静的機能のみ（`resilient-agent`, `card-sequence`, `test-suite`, `card` の 4 種）。 | ・BT ノード `type: "template"` が存在しない<br>・ノード ID 名前空間化 (`<id>/<childId>`) と内部変数参照リライト機構がない<br>・`<data-dir>/bt-templates/` 等のファイル探索機構がない<br>・`expanded.json` 保存・`bt expand` がない | **Phase 1** |
| **G4** | **`resources` ロック計測分離・`callerId`** | `lockWaitMs` / `lockHeldMs` の分離計測と `.events.jsonl` 出力、長時間保持警告、`--caller` / `callerId` タグ | [taskqueue.h](file:///D:/wsgit/Hancho/src/taskqueue.h#L137-L160) / [taskqueue.cpp](file:///D:/wsgit/Hancho/src/taskqueue.cpp#L8270-L8350) に `TaskQueueResources`（`write`/`read`、`{cwd}`/`{root}` 展開、`ResourceWaitLocked`）が実装済み。`TaskQueueAttempt` は `start` / `end` と `startFiletime` のみ保持。 | ・依存充足時刻・ロック待ち開始時刻から実行開始までの `lockWaitMs` と、実行中の `lockHeldMs` の分離記録・イベント出力がない<br>・`callerId` フィールドおよび CLI/MCP `--caller` 引数がない | **Phase 1** |
| **G5** | **ワークスペース隔離 (`workspace`) と Windows 対策** | `mode: "inherit"\|"worktree"\|"copy"`、`baseRef`、`branch`、`cleanup: "onSuccess"\|"always"\|"never"`、`sharedLinks`、Windows `.pending-prune` 退避、`workspace list/prune`、引き継ぎ変数出力 | `cwd` 文字列指定のみ。worktree 操作・`pending-prune`・`hancho-cli workspace` サブコマンドは一切未実装。 | ・Git worktree 作成／削除／`sharedLinks` ジャンクション作成が未実装<br>・Windows ファイルロック対策（Job Object 終了待ち → 指数バックオフリトライ → `.pending-prune` 退避）が未実装<br>・`${<node>.workspacePath}` / `${<node>.workspaceBranch}` 出力が未実装 | **Phase 2** |
| **G6** | **エンジン並列上限・429 AIMD (`engines.json`)** | `engines.json` に `maxConcurrent`（グローバルセマフォ）、429 検知時の `defer` 扱い（`maxAttempts` 非消費）と AIMD 並列数半減・回復 | [taskqueue.h](file:///D:/wsgit/Hancho/src/taskqueue.h#L396-L412) に `TaskQueueDefer` (exit 75) と `TaskQueueRetry::waitForRateLimit`、[behavior_tree.h](file:///D:/wsgit/Hancho/src/behavior_tree.h#L143-L147) に `IBtEngineHealth` (`rate_limited` / `quota` 検知) が実装済み。一方 [worker_engines.h](file:///D:/wsgit/Hancho/src/worker_engines.h#L40-L57) の `WorkerEngineDef` には `maxConcurrent` がない。 | ・エンジン単位のグローバル同時実行数制限 (`maxConcurrent`) が未実装<br>・429 / `rate_limited` 時の実効並列数 AIMD 制御（半減・段階回復）が未実装 | **Phase 2** |
| **G7** | **Bounded Swarm Worker (`agy-swarm`)** | `engines.json` の専用プロファイル `agy-swarm` (`maxConcurrent: 1`, `idleTimeoutSec`, `softTimeoutRatio`, `resultContract`)、完了契約自動ラップ、`.git/index.lock` 後検査 | [worker_engines.cpp](file:///D:/wsgit/Hancho/src/worker_engines.cpp#L204-L210) に `agy` 定義はあるが、`agy-swarm` は未定義。`idleTimeoutSec`（ハング検知）は [taskqueue.cpp](file:///D:/wsgit/Hancho/src/taskqueue.cpp#L8114-L8123) に既定 600s で実装済み。 | ・`agy-swarm` 組み込み定義／プロファイル項目が未実装<br>・Swarm 完了契約プロンプト自動付与・`softTimeoutRatio` 通知（またはタイムアウト管理）・終了後 `.git/index.lock` チェックが未実装 | **Phase 2** |
| **G8** | **`triage` 集約・`blockingCount`・`memory` 昇格ヒント** | `forEach` 単位 `triage` 集約、依存ブロッカー `blockingCount` 強調＆既存 worktree リカバリ提案、2 回目失敗時の `instructionsFile` 昇格フラグ | [triage_text.cpp](file:///D:/wsgit/Hancho/src/triage_text.cpp#L453-L454) に `blockedDependents` 表示あり（`triage.cpp` で依存カウント計算済み）。一方 `forEach` 集約カードや `memory` の 2 回目失敗自動フラグは未実装。 | ・`forEach` 配下失敗の親単位集約カード化<br>・`blockingCount` に基づく優先強調・worktree 引き継ぎ候補提示<br>・`memory` 同一シグネチャ 2 回以上での昇格ヒント付与 | **Phase 3**（一部 Phase 1） |

### 1.2 既存強みとの統合上の重要発見

1. **ノードタイプのエイリアス設計はすでに存在する**:
   [behavior_tree_parse.cpp](file:///D:/wsgit/Hancho/src/behavior_tree_parse.cpp#L393-L397) にて `"job" -> "exec"`、`"worker" -> "agent"`、`"selector" -> "fallback"` の正規化がすでに行われている。本設計でも、新規 `forEach` は既存の `"foreach"` と同一パーサ／実行系へ統合し、**`"foreach"` と `"forEach"` の両方を同等に受理**する。
2. **既存の `idle` 監視と `defer` 基盤がそのまま流用できる**:
   - `TaskQueueIdle`（[taskqueue.cpp](file:///D:/wsgit/Hancho/src/taskqueue.cpp#L8114-L8123)）と `ProcessManager` の無出力・無 CPU ハング検知（`ProcState::IdleTimedOut`）はすでに稼働している。`agy-swarm` 等のエンジンプロファイルは `idleTimeoutSec` をこの既存機構へ流し込むだけでよい。
   - `TaskQueueDefer` と `TaskQueueRetryAction::WaitForRateLimit`（[taskqueue.h](file:///D:/wsgit/Hancho/src/taskqueue.h#L396-L418)）により、`maxAttempts` を消費せずにペンディングへ戻す仕組みがすでにある。429 AIMD 制御はこれを拡張して実現する。

---

## 2. Explicit Non-Goals（実装禁止事項の再確認）

[doc/20261204-hancho-11.md](./20261204-hancho-11.md) 第 2 章の原則をコードレベルで強制する。

1. **BT 内汎用式言語の禁止**: `forEach.items` や `${...}` 内にフィルタ・マップ・比較式を追加しない。グルー処理はすべて前段 `exec` (`job`) ＋ `outputJsonFile` へ逃がす。
2. **`forEach` および `template` の多段ネスト禁止**: `behavior_tree_parse.cpp` の `bt validate` 段階でネストを検出し、明確なエラーメッセージで拒否する。
3. **バイナリ／GUID アセットの並列マージ禁止**: `workspace.mode: "worktree"` はテキスト主体案件向けとし、Unity シーン／Prefab 等は従来通り `mode: "inherit"` ＋ `resources` ロックでシリアル実行する。

---

## 3. 詳細設計（実装仕様）

### 3.1 Phase 0：無改造 Hancho 2 並列 PoC パッケージ設計

本体改造前に、現行 Hancho（`resources: { write: ["repo:main"] }` + `exec` / `agent` ノード）のみで 2 並列統合フローを実測検証する。

#### 3.1.1 外付けスクリプト群（PoC 用：`scripts/poc/` 等）
1. `setup-worktree.ps1 -RepoDir <dir> -WorktreeDir <wt> -Branch <br> -BaseRef origin/main`
   - `git fetch origin main` → `git worktree add -b <br> <wt> <baseRef>` を実行し、終了コード 0/1 を返す。
2. `land.ps1 -RepoDir <dir> -WorktreeDir <wt> -Branch <br> -TargetBranch main -SmokeCmd <cmd>`
   - **必ず Hancho 上で `resources: { write: ["repo:main"] }` を付与して実行する。**
   - 終了コード契約（厳守）:
     - `0`: `git fetch` → `git rebase origin/<TargetBranch>` → 高速スモーク (`SmokeCmd`) → `git push origin HEAD:<TargetBranch>` すべて成功。
     - `1`: `SmokeCmd`（ロック内高速チェック）失敗（push せず終了）。
     - `4`: `git rebase` でコンフリクト発生 → **即座に `git rebase --abort` を実行**してクリーン状態に戻し、終了コード `4` で終了（ロックを解放）。
     - その他非 0: 予期しない Git エラー（push せず終了）。
3. `cleanup-worktree.ps1 -RepoDir <dir> -WorktreeDir <wt> -Branch <br>`
   - `git worktree remove --force <wt>`（失敗時はリトライし、実測ログを残す）→ `git branch -D <br>`。

#### 3.1.2 PoC BT 構成（無改造 Hancho で動作する形）
- `parallel` ノード配下に 2 ブランチ（`item_a`, `item_b`）を配置（各ブランチに別 `cwd` となる worktree パスを指定）。
- 各ブランチ内で: `setup-worktree` (`job`) → `impl` (`worker`) → `test-in-wt` (`job`) → `review` (`worker`, 別プロセス Fresh Eyes) → `land` (`job`, `resources: { write: ["repo:main"] }`)。
- `land` が `exit 4` を返した場合、`catch` または `if`（`${land.exitCode} == 4`）でロック外の `resolve-conflict` (`worker`, 「`--ours`/`--theirs` 禁止、両側の変更意図を保持せよ」指示付き) → `test-in-wt` → `land` を最大 2 回までリトライし、超過時は `escalate`。
- `land` が `exit 0` の後、ロック外で `post-land-verify` (`job`, `origin/main` をチェックアウトしてフルテスト) → `cleanup-worktree` (`job`)。

---

### 3.2 Phase 1：動的ファンアウト `forEach` 拡張設計

#### 3.2.1 既存 `foreach` との統合方針
- **ノードタイプ**: `"foreach"` と `"forEach"` の両方を `ParseNode` で `"foreach"` に正規化する。
- **2 つの入力モード（排他）**:
  - **モード A（既存・維持）**: `glob` + `as`（例: `"glob": "tests/*_smoke.cpp"`, `"as": "t"`）。`do`（または `body`）を使用。
  - **モード B（新規・追加）**: `items` または `itemsFile` + `itemVar`（既定 `"item"`）+ `indexVar`（既定 `"index"`）。`body`（または `do`）を使用。
  - `glob` と `items`/`itemsFile` の同時指定は `bt validate` エラーとする。

#### 3.2.2 `BtNode` 拡張フィールド（[src/behavior_tree_internal.h](file:///D:/wsgit/Hancho/src/behavior_tree_internal.h)）

```cpp
// 既存 foreach フィールドに追加
bool foreachIsArrayMode = false;          // true: items/itemsFile, false: legacy glob
std::string foreachItemsExpr;             // 例: "${prepare.output.items}" (JSON配列文字列または生配列)
std::string foreachItemsFile;             // 例: "${prepare.output.itemsFile}" (JSON配列ファイルパス)
std::string foreachItemVar = "item";      // 既定 "item"
std::string foreachIndexVar = "index";    // 既定 "index"
std::string foreachKeyExpr = "${index}";  // 安定キー式
int foreachConcurrency = 1;               // 既定 1 (明示オプトインで並列)
int foreachMaxItems = 30;                 // 暴走ガード上限
std::string foreachEmptyBehavior = "succeed"; // "succeed" | "fail"
std::string foreachOnItemFailure = "failFast"; // "failFast" | "continue" (Phase 3 で "allowPartial" 追加)
double foreachMinSuccessRatio = 1.0;      // Phase 3 用

// 実行時出力・集計用
std::string foreachResultsFile;           // <data-dir>/bt/<btid>/<nodeKey>.results.json
int foreachTotalCount = 0;
int foreachSucceededCount = 0;
int foreachFailedCount = 0;
std::vector<std::string> foreachItemKeys; // children と同順のサニタイズ済みキー
```

#### 3.2.3 バリデーション規則（[src/behavior_tree_parse.cpp](file:///D:/wsgit/Hancho/src/behavior_tree_parse.cpp)）
1. **ネスト禁止**: `ParseContext` に `bool insideForeach = false` を追加。`insideForeach == true` の状態で `t == "foreach"` に遭遇した場合、`ctx.AddError(path, "nested 'forEach' is not allowed")` を返し `bt validate` で拒否する。
2. **式言語禁止**: `items` は `${<node>.output.<path>}` 形式の単一変数参照、またはリテラル JSON 配列のみ許可。パイプ・フィルタ・三項演算子等の式構文を検知した場合はエラーにする。
3. **範囲チェック**:
   - `concurrency`: `>= 1` の整数。
   - `maxItems`: `>= 1` の整数（上限例: `1000`）。
   - `emptyBehavior`: `"succeed"` または `"fail"`。
   - `onItemFailure`: Phase 1 では `"failFast"` または `"continue"`。
4. **`body` / `do` の検証**: プレースホルダ構文エラー（未閉じ `${item.` 等）のみ事前チェックし、展開後ノードの型・必須項目 (`summary`, `timeoutSec` 等) はテンプレート展開時（`ExpandForeachNode` 内）にも `ParseSingleNodeJson` で必ず検証する。さらに静的検証可能な範囲は `ParseNode` 時点でもチェックする。

#### 3.2.4 実行時展開・キー生成・並列制御（[src/behavior_tree_exec.cpp](file:///D:/wsgit/Hancho/src/behavior_tree_exec.cpp)）
1. **配列ロード（`ExpandForeachNode`）**:
   - `items` 指定時: `ExpandString` で展開した文字列を `nlohmann::json::parse` し、JSON 配列であることを検証（元 JSON が直接配列リテラルの場合はそのまま使用）。
   - `itemsFile` 指定時: パスを展開し、`ResolveBtPathWide(bt.cwd_, path)` からファイルを読み込み JSON 配列としてパース。
   - 空配列 `[]` の場合: `emptyBehavior == "fail"` ならノード即失敗、`"succeed"` なら `children` 空のまま `succeeded` として完了し、`resultsFile` に空配列のサマリを書き出す。
   - `items.size() > foreachMaxItems` の場合: **1 件も起動せず**即座に `failed` (`"foreach: items count (" + N + ") exceeds maxItems (" + maxItems + ")"`) として終了。
2. **安定キー生成 (`keyExpr`)**:
   - 各要素 `i` について、`itemVar`（例: `${item.id}`, `${item.title}`）および `indexVar`（`${index}`）を置換してキー文字列を生成。
   - ファイル名・ノードキーに安全な文字集合 `[A-Za-z0-9_-]` 以外を `_` にサニタイズし、最大 48 文字に切り詰める。
   - 同一 `forEach` 内でキーが重複した場合は `_<index>` を末尾に付与して一意性を保証する。
   - 展開後子ノードの `nodeKey` / `id` 名前空間は `<forEach.id>[<key>]` とする（`BtNode::FindNode` がブラケット表記をそのまま解決できることを確認・調整する）。
3. **並列度制御 (`concurrency`)**:
   - 現行の `foreachMode == "parallel"` は無制限に全子ノードを同時 Tick する。配列モード（および `concurrency` 指定時）では、`TickNode` 内で `children` のうち `state == "running"` の数を数え、`< foreachConcurrency` の間だけ次の `idle` 子ノードを Tick する。
   - さらに各子ノードに独立したキュー名 `<queueBase>.f<hash>.<index>` を割り当て、`TaskQueue` 側の `queue.concurrency == 1` で互いにブロックされないようにする（グローバルの同時実行制限は後述 `engines.json` の `maxConcurrent` が担う）。
4. **失敗ポリシー (`onItemFailure`)**:
   - `"failFast"`: いずれかの子ノードが `failed` になった時点で、他の未着手 `idle` 子ノードを `skipped`、実行中子ノードを `CancelSubtreeJobs` でキャンセルし、親 `forEach` を `failed` にする。
   - `"continue"`: 他の子ノードの完了まで継続実行し、全子ノード終了後に `failedCount > 0` であれば親 `forEach` を `failed` にする（すべて成功なら `succeeded`）。
5. **結果集約ファイル (`resultsFile`) と変数出力**:
   - 親 `forEach` 完了時（成功・失敗問わず）に `<data-dir>/bt/<btid>/<nodeKey>.results.json` を原子的書き込みする。
   - フォーマット:
     ```json
     {
       "nodeId": "process-issues",
       "totalCount": 5,
       "succeededCount": 3,
       "failedCount": 2,
       "items": [
         {
           "index": 0,
           "key": "issue_41",
           "state": "succeeded",
           "nodeKey": "process-issues[issue_41]",
           "workspacePath": "...",
           "workspaceBranch": "...",
           "detail": ""
         }
       ]
     }
     ```
   - `behavior_tree_vars.cpp` で `${<id>.resultsFile}`, `${<id>.totalCount}`, `${<id>.succeededCount}`, `${<id>.failedCount}` を解決可能にする。
6. **途中再開 (`bt retry --from`)**:
   - [behavior_tree_runtime.cpp](file:///D:/wsgit/Hancho/src/behavior_tree_runtime.cpp) の `Retry` において、`target` が `forEach` ノードの場合：
     - `foreachExpanded == true` のまま維持し、`children` のうち **`state == "succeeded"` の子ノードはリセットせずスキップ**し、`failed` / `cancelled` / `idle` / `skipped` の子ノードのみ `ResetSubtreeForRun` で再実行対象に戻す。
   - `target` が特定アイテム（例: `process-issues[issue_42]`）の場合：
     - 既存の `ReopenAncestorsToTarget` と連携し、当該子ノードのみリセットして親 `forEach` を `running` に戻す（他の `succeeded` 兄弟はそのまま保持）。

---

### 3.3 Phase 1：前処理 `job` (`exec`) からの JSON 受け渡し (`outputJsonFile`)

#### 3.3.1 スキーマ・構造体変更
- JSON (`type: "job"` / `"exec"`):
  - 任意文字列フィールド `"outputJsonFile": "artifacts/items.json"` を追加。
- [src/behavior_tree_internal.h](file:///D:/wsgit/Hancho/src/behavior_tree_internal.h):
  - `BtNode` に `std::string outputJsonFile;` と `json parsedOutput;`（または既存の `workerOutput` と同等の変数ストア領域）を追加。
  - `RunningJobInfo` に `std::string expandedOutputJsonFile;` を追加。

#### 3.3.2 実行時ロードと失敗条件
1. `exec` ノード起動時に `ExpandString(bt, node.outputJsonFile, false, expOutJson, undefVar)` で展開し、`ResolveBtPathWide(expCwd, expOutJson)` を `RunningJobInfo::expandedOutputJsonFile` に保持。
2. ジョブが成功条件（exitCode / filesNewer 等）を満たして終了した際、`expandedOutputJsonFile` が非空ならファイルを読み込む：
   - ファイルが存在しない／読み取り不能／JSON パース失敗の場合 → **ノードを `failed` (`failureClass: "output_invalid"`)** に倒す。
   - ファイルサイズ上限（例: `4 MB`）を設けて巨大 JSON によるメモリ圧迫を防止する。
   - 正常パースできた場合、`FlattenJsonRecursive(vars, node.nodeKey + ".output", parsed)`（[behavior_tree_vars.cpp](file:///D:/wsgit/Hancho/src/behavior_tree_vars.cpp#L26-L40) の既存ヘルパをそのまま再利用！）を呼び、`${<job.id>.output.<path>}` として後続の `forEach.items` や `if` 条件から参照可能にする。

---

### 3.4 Phase 1：BT テンプレート / マクロ機構（`type: "template"`）

#### 3.4.1 ノード仕様と探索順
```json
{
  "type": "template",
  "id": "impl-task-1",
  "template": "implement-review-land",
  "workspace": { "mode": "worktree", "baseRef": "origin/main", "cleanup": "onSuccess" },
  "with": {
    "taskPrompt": "${item.prompt}",
    "testCommand": "ctest --output-on-failure"
  }
}
```
- **テンプレート探索順**:
  1. `<data-dir>/bt-templates/<name>.json`
  2. `<user-config>/hancho/bt-templates/<name>.json`（Windows: `%APPDATA%/hancho/bt-templates/`）
  3. 組み込み定義（[bt_templates.h](file:///D:/wsgit/Hancho/src/bt_templates.h) 内の新規マクロテンプレート群）

#### 3.4.2 テンプレート定義ファイル形式（例）
```json
{
  "schemaVersion": 1,
  "name": "implement-review-land",
  "description": "Implement in worktree, Fresh-Eyes review, short-lock land with off-lock conflict resolution",
  "params": {
    "taskPrompt": { "type": "string", "required": true },
    "testCommand": { "type": "string", "required": true },
    "smokeCommand": { "type": "string", "default": "" },
    "maxConflictRetries": { "type": "integer", "default": 2 }
  },
  "root": {
    "type": "sequence",
    "children": [ ... ]
  }
}
```

#### 3.4.3 1 階層マクロ展開アルゴリズム（透明性・安全性担保）
新規ヘルパ `ExpandBtTemplates(const json& btDoc, const std::wstring& dataDir, json& outExpandedDoc, std::string& outErr)` を `bt_templates.cpp`（新設）または `behavior_tree_parse.cpp` の前段に実装する。

1. **1 階層制限**: 展開後の `template.root` 内にさらに `"type": "template"` が含まれていた場合、展開を拒否しエラーを返す（多段ネスト禁止）。
2. **パラメータ検証・置換**:
   - `params` の `required` チェックと `default` 値補完。
   - `template.root` 内の `${params.<key>}` を `with.<key>` の値で置換する（`with` の値自体は `${item.prompt}` 等の BT 実行時変数をそのまま残せる）。
3. **自動名前空間化 & 内部参照リライト**:
   - テンプレート内の全ノード `id`（例: `"impl"`, `"review"`, `"land"`）を `"<templateNode.id>/impl"` 等へプレフィックス付与する。
   - テンプレート内の以下の参照フィールドを自動リライトする：
     - `${<localId>.*}`（例: `${impl.logFile}` → `${<templateNode.id>/impl.logFile}`）
     - `blame: "<localId>"` → `"<templateNode.id>/<localId>"`
     - `include.logs: ["<localId>"]` → `["<templateNode.id>/<localId>"]`
     - `if` / `condition` の `node: "<localId>"` / `source: "<localId>"` → `"<templateNode.id>/<localId>"`
4. **`workspace` の継承**: `template` ノードに `workspace` が指定されていれば、展開されたルートノードへ `workspace` フィールドを引き継ぐ。
5. **永続化と `bt validate`**:
   - `bt start` 実行時、展開後の完全な標準 BT JSON を `<data-dir>/bt/<btid>/expanded.json` として必ず保存し、**この展開済み JSON に対して通常の `ParseAndValidateBehaviorTree`（ChainGuard・`summary`・`timeoutSec` チェック）を実行**する。
   - CLI / IPC / MCP に `bt expand --file <plan.json>` および `bt templates list --json`（パラメータスキーマ付き）を追加する。

#### 3.4.4 組み込みテンプレート 3 種（Phase 1）
既存の `bt template`（トップレベル BT 用 4 種）とは別に、ノードマクロ用組み込みテンプレートとして以下 3 種を提供する：
1. **`test-fix-retest`**: `test` (`job`) → 失敗時 `repeat` (`fix` `worker` → `build` `job` → `test` `job`) → 上限超過で `escalate`。
2. **`implement-review-verify`**: `impl` (`worker`) → `verify` (`job`, `resources` 指定可) → `review` (`worker`, 別プロセス Fresh Eyes 指示固定) → `smoke` (`job`)。
3. **`implement-review-land`**: `impl` (`worker`) → `verify` (`job`, ロック外フル検証) → `review` (`worker`, Fresh Eyes) → `land` (`job`, `resources: { write: ["repo:main"] }`) → `exit 4` 分岐（ロック外 `resolve-conflict` `worker` に「`--ours`/`--theirs` 禁止」を固定埋め込み → `verify` → 再 `land`、最大 `maxConflictRetries` 回）→ `post-land-verify` (`job`, ロック外再検証)。

---

### 3.5 Phase 1：`resources` ロック計測分離（`lockWaitMs` / `lockHeldMs`）と `callerId`

#### 3.5.1 データモデル拡張（[src/taskqueue.h](file:///D:/wsgit/Hancho/src/taskqueue.h)）
- `TaskQueueJob` に以下を追加：
  - `std::string callerId;`（`--caller` または MCP/IPC `callerId` で指定）
  - `int64_t readySinceMs = 0;`（依存関係がすべて満たされ、`pending` でスケジュール待ちになった時刻）
- `TaskQueueAttempt` に以下を追加：
  - `int64_t lockWaitMs = 0;`（`readySinceMs` 〜 ジョブ起動時刻の差分。ただし `defer` や `engineWaiting` の純待機を除外するため、リソース競合待ちに入っていた時間、または `resourceWaitEnteredMs` からの差分として正確に計測）
  - `int64_t lockHeldMs = 0;`（`resources` が非空のジョブについて、起動時刻 〜 終了時刻の経過時間）

#### 3.5.2 計測ロジック（[src/taskqueue.cpp](file:///D:/wsgit/Hancho/src/taskqueue.cpp)）
1. スケジューラティック（L8295 付近）で、`IsReadyLocked(j, now)` が真かつ `!j.resources.empty()` のジョブが `wait == true`（`FindRunningResourceConflictLocked` または先行 `waiters` と競合）となった初回に `j.resourceWaitStartMs = now` を記録する。
2. 当該ジョブが実際にロックを取得して起動する瞬間（`jobStarted`）に、`a.lockWaitMs = (j.resourceWaitStartMs > 0) ? (now - j.resourceWaitStartMs) : 0` を算出・リセットする。
3. ジョブ完了時（`jobFinished` / `jobFailed` / `jobCancelled`）に、`!job.resources.empty()` であれば `a.lockHeldMs = now - a.startEpochMs` を算出する。
4. `EmitEventLocked` の `jobStarted` に `lockWaitMs`・`callerId` を、`jobFinished` 等に `lockHeldMs`・`callerId` を出力する（`.events.jsonl` へ自動記録）。
5. 閾値警告: `lockHeldMs > 180000`（3 分超過、設定変更可）の場合、監査ログおよびダッシュボード表示に「long lock hold warning」フラグを付与する。

---

### 3.6 Phase 2：ワークスペース隔離（`workspace`）と Windows 耐障害削除

#### 3.6.1 JSON スキーマと `BtNode` 拡張
BT ルート、`sequence`、`parallel`、`forEach.body`、`template` に配置可能：
```cpp
struct BtWorkspacePolicy {
    std::string mode = "inherit";        // "inherit" | "worktree" | "copy"
    std::string baseRef = "HEAD";        // worktree 作成元 ref
    std::string branch;                  // テンプレート可 (既定 "hancho/${bt.id}/${nodeKey}")
    std::string cleanup = "onSuccess";   // "onSuccess" | "always" | "never"
    std::vector<std::string> sharedLinks;
    bool configured = false;
};
```

#### 3.6.2 ライフサイクルと Windows 対策（新設 `src/workspace_manager.h/.cpp`）
1. **作成 (`AcquireWorkspace`)**:
   - 配置先: `<data-dir>/worktrees/<btId>/<sanitizedNodeKey>/`
   - `mode == "worktree"`: `git -C <repoRoot> worktree add -B <branch> <wtPath> <baseRef>` を実行。
   - `sharedLinks`: 指定された相対パス（例: `.cache/readonly-assets`）に対し、Windows では `CreateSymbolicLinkW` またはディレクトリジャンクション (`mklink /J`) を作成。書き込み競合しうるビルド出力ディレクトリが指定された場合は警告を出す。
   - 変数登録: `${<node>.workspacePath}` と `${<node>.workspaceBranch}` を即座に登録し、配下すべての `exec` / `agent` ノードのデフォルト `cwd` を `<wtPath>` に差し替える（明示的な子 `cwd` がない限り）。
2. **削除と Windows ファイルロック耐障害 (`ReleaseWorkspace`)**:
   - サブツリー完了後、`cleanup == "always"` または (`cleanup == "onSuccess"` かつサブツリー `succeeded`) の場合のみ削除を実行。失敗時（`cleanup == "onSuccess"`）は **削除せず残置**し、`${<node>.workspacePath}` / `${<node>.workspaceBranch}` を残す。
   - **安全な削除手順（Phase 0 実測知見反映）**:
     1. 当該サブツリーに紐づく Hancho 所有プロセスツリー（Job Object）の完全終了を確認・待機する。
     2. `git -C <repoRoot> worktree remove --force <wtPath>` を実行。失敗（`Invalid argument` / `Permission denied` 等）した場合、**Git が `.git/worktrees/<name>` の管理登録だけを削除してディレクトリ本体を残置し、2 回目以降が `fatal: '...' is not a working tree` (exit 128) になる**ため（Phase 0 で実測確認済み）、ディレクトリが残存している場合はリトライ時に `std::filesystem::remove_all`（直接再帰削除）＋ `git -C <repoRoot> worktree prune` へのフォールバックを併用しつつ指数バックオフ（1s, 3s, 5s）で最大 3 回試行する。
     3. 3 回とも失敗した場合、当該 worktree メタデータを `<data-dir>/worktrees/.pending-prune.json` に追記し、**ジョブおよび BT ノード自体は成功扱い（`succeeded`）のまま維持**し、警告イベントのみ出す。
3. **CLI / GC (`hancho-cli workspace`)**:
   - `hancho-cli workspace list [--json]`: アクティブ・残存（失敗時保持）・`pending-prune` 状態の worktree 一覧と経過時間を表示。
   - `hancho-cli workspace prune [--older-than 24h] [--force]`: `pending-prune` 対象および指定時間以上経過した孤立 worktree に対し、`git worktree remove --force` 失敗・`exit 128` 時は `std::filesystem::remove_all` ＋ `git worktree prune` で安全回収する。Hancho デーモン起動時にも `pending-prune` の自動回収を試行する。

---

### 3.7 Phase 2：`engines.json` 拡張（`maxConcurrent`, 429 AIMD, `agy-swarm`）

#### 3.7.1 `WorkerEngineDef` 拡張（[src/worker_engines.h](file:///D:/wsgit/Hancho/src/worker_engines.h)）
```cpp
struct WorkerEngineDef {
    // ... 既存フィールド ...
    int maxConcurrent = 0;          // 0 = 無制限。>0 でエンジン単位グローバルセマフォ
    int defaultTimeoutSec = 0;      // 0 = 既存既定 (1800)
    int idleTimeoutSec = 0;         // 0 = 既存既定 (600)
    double softTimeoutRatio = 0.0;  // 例: 0.8 (agy-swarm 用)
    std::string resultContract;     // 例: "bounded-swarm-v1"
};
```
`WorkerEngineRegistry::LoadFromJson`（[src/worker_engines.cpp](file:///D:/wsgit/Hancho/src/worker_engines.cpp#L255)）で上記 5 フィールドをパース・検証する。

#### 3.7.2 グローバル同時実行制限と 429 AIMD スロットリング（`TaskQueueManager`）
- `TaskQueueManager` にエンジン別の動的セマフォ状態 `EngineConcurrencyState` を持たせる：
  - `configuredMax`（`engines.json` の `maxConcurrent`）
  - `effectiveMax`（初期値 = `configuredMax`）
  - `consecutiveSuccesses`（連続成功回数）
- **スケジューラ判定**: 起動候補が `agent` ジョブ（エンジン `E`）の場合、全キュー横断で `E` を実行中のジョブ数が `effectiveMax` 以上であれば、キューの `concurrency` に空きがあっても起動を保留する（`holdReason = "engine_concurrency_limit"`）。
- **429 / クォータ検知時の AIMD 動作**:
  - 既存の `rate_limited` / `quota` 診断結果（`llm_stream_*.cpp` または stderr 429 検知）を受けた場合：
    1. 通常の `failed` とせず `TaskQueueRetryAction::WaitForRateLimit`（`defer` 相当）で `maxAttempts` を消費せず `pending` へ戻す。
    2. **Multiplicative Decrease**: `effectiveMax = std::max(1, effectiveMax / 2)`、`consecutiveSuccesses = 0` に更新。
  - **Additive Increase**: エンジン `E` のジョブが正常終了するたびに `consecutiveSuccesses++`。一定回数（例: 5 回）連続成功したら `effectiveMax = std::min(configuredMax, effectiveMax + 1)`、`consecutiveSuccesses = 0` に回復する。

#### 3.7.3 Bounded Swarm Worker (`agy-swarm`) 詳細仕様
1. **プロファイル定義**:
   `ResetToBuiltins()` または `engines.json` で `"agy-swarm"` を定義（`maxConcurrent: 1`, `defaultTimeoutSec: 3600`, `idleTimeoutSec: 600`, `softTimeoutRatio: 0.8`, `resultContract: "bounded-swarm-v1"`）。
   ※起動フラグ（非対話 `/swarm` 起動オプション等）は Phase 2 着手前の実機疎通で確定し、プレースホルダ `{prompt}` 等へマッピングする。
2. **プロンプト自動ラップ（[src/bt_manager.cpp](file:///D:/wsgit/Hancho/src/bt_manager.cpp#L430-L445) `StartWorker` 内）**:
   `resultContract == "bounded-swarm-v1"` の場合、`instructions` 末尾に以下を自動追記する：
   - 有界スコープと強制終了ルール（タスク完了後は追加スイープを止め即座にセッションを閉じること）
   - 時間予算ルール（`softTimeoutSec = timeoutSec * softTimeoutRatio` を超えたら新規着手停止し着地すること）
   - 対話待ち禁止ルール（判断不能時は `status: "blocked"` と `blockedQuestion` を `PC_BT_RESULT_FILE` に書いて即終了すること）
   - `outputSchema` が未指定の場合、第 13.3 節の標準 JSON Schema（`status`, `completedItems`, `failedItems`, `blockedQuestion`, `touchedFiles`, `summary`）を自動適用する。
3. **後始末保護**:
   `agy-swarm` がタイムアウト・`IdleTimedOut`・キャンセルで強制終了（tree kill）された場合、対象 `cwd` 配下の `.git/index.lock` の存在をチェックし、残留していれば `triage` カードおよび BT の `detail` へ警告を記録する（自動削除は危険なため警告＋リカバリ手順提示に留める）。

---

### 3.8 Phase 3：`triage` 集約・`blockingCount`・`memory` 昇格ヒント

1. **`forEach` 単位 `triage` 集約カード（Phase 1〜3）**:
   - [src/triage.cpp](file:///D:/wsgit/Hancho/src/triage.cpp) でジョブが BT の `forEach` 子ノード（`isForeachChild` または `nodeKey` に `[` を含むパターン、もしくは `bt_ref` メタデータで判定）である場合、個別ジョブごとのカード生成を抑止し、親 `forEach` ノード単位で 1 枚の集約カード（`kind: "bt_foreach_failure"`）を生成する。
   - カード内には失敗アイテム一覧（`key`, `jobId`, `failureClass`, `logFile`）、残存 `workspacePath`、および一括 `bt retry --from <forEach.id>` 候補を格納する。
2. **依存ブロッカー強調 (`blockingCount`)**:
   - `triage.cpp` 既存の `blockedDependents` 計算を拡張し、保留中・失敗・`waitingForLlm` ジョブについて `blockingCount`（当該ジョブを直接・間接に待っている後続ジョブ数）を付与。`blockingCount >= 2` のカードは重要度を `high` へ引き上げ、残存 `workspacePath` がある場合は「既存 worktree 引き継ぎリカバリ」を推奨候補先頭に配置する。
3. **`memory` 2 回目失敗昇格ヒント**:
   - `memory_record.cpp` / `triage.cpp` にて、同一 `failureClass` ＋ 同一エラーシグネチャ（または同一 `jobName` / コマンドパターン）の失敗記録が直近で 2 件以上存在する場合、`triage show` および `memory brief` のレスポンス JSON に `"promoteToInstructionsHint": true` と該当失敗サマリを付与する。

---

## 4. 変更対象ファイルとモジュール対応表

| ファイルパス | 主な変更内容 | 対象 Phase |
| :--- | :--- | :---: |
| `scripts/poc/*`（新規） | PoC 用 `setup-worktree.ps1`, `land.ps1`, `cleanup-worktree.ps1`, PoC BT サンプル | Phase 0 |
| [src/behavior_tree_internal.h](file:///D:/wsgit/Hancho/src/behavior_tree_internal.h) | `BtNode` への配列 `forEach` / `outputJsonFile` / `BtWorkspacePolicy` フィールド追加、`RunningJobInfo` 拡張 | Phase 1, 2 |
| [src/behavior_tree_parse.cpp](file:///D:/wsgit/Hancho/src/behavior_tree_parse.cpp) | `"forEach"` 正規化、ネスト禁止・式禁止検証、`outputJsonFile`・`workspace` パース | Phase 1, 2 |
| [src/behavior_tree_exec.cpp](file:///D:/wsgit/Hancho/src/behavior_tree_exec.cpp) | `ExpandForeachNode` 配列モード・`keyExpr`・`concurrency` 制御・`resultsFile` 生成、`outputJsonFile` ロード、`workspace` 取得/解放呼び出し | Phase 1, 2 |
| [src/behavior_tree_vars.cpp](file:///D:/wsgit/Hancho/src/behavior_tree_vars.cpp) | `${<id>.resultsFile}`, `${<id>.totalCount}`, `${<id>.output.*}`, `${<id>.workspacePath/Branch}` 解決 | Phase 1, 2 |
| [src/behavior_tree_runtime.cpp](file:///D:/wsgit/Hancho/src/behavior_tree_runtime.cpp) | `bt retry --from <forEach.id>` 部分スキップ再開 | Phase 1 |
| [src/bt_templates.h](file:///D:/wsgit/Hancho/src/bt_templates.h) / `src/bt_templates.cpp` | `type: "template"` 1 階層展開・名前空間化・`expanded.json` 保存・組み込み 3 テンプレート定義 | Phase 1 |
| [src/taskqueue.h](file:///D:/wsgit/Hancho/src/taskqueue.h) / [src/taskqueue.cpp](file:///D:/wsgit/Hancho/src/taskqueue.cpp) | `lockWaitMs` / `lockHeldMs` 計測・`.events.jsonl` 出力、`callerId`、エンジン別 `maxConcurrent` セマフォ & 429 AIMD | Phase 1, 2 |
| `src/workspace_manager.h` / `.cpp`（新規） | Git worktree 作成・`sharedLinks`・Windows 安全削除・`.pending-prune.json` 退避と回収 | Phase 2 |
| [src/worker_engines.h](file:///D:/wsgit/Hancho/src/worker_engines.h) / [src/worker_engines.cpp](file:///D:/wsgit/Hancho/src/worker_engines.cpp) | `WorkerEngineDef` 拡張、`agy-swarm` 定義読み込み | Phase 2 |
| [src/bt_manager.cpp](file:///D:/wsgit/Hancho/src/bt_manager.cpp) | `agy-swarm` 完了契約プロンプト付与、強制終了後 `.git/index.lock` チェック | Phase 2 |
| [src/cli.cpp](file:///D:/wsgit/Hancho/src/cli.cpp) / [src/ipc_server.cpp](file:///D:/wsgit/Hancho/src/ipc_server.cpp) / [src/mcp_server.cpp](file:///D:/wsgit/Hancho/src/mcp_server.cpp) | `bt expand`, `bt templates list`, `workspace list/prune`, `--caller` 引数追加 | Phase 1, 2 |
| [src/triage.cpp](file:///D:/wsgit/Hancho/src/triage.cpp) / [src/memory_record.cpp](file:///D:/wsgit/Hancho/src/memory_record.cpp) | `forEach` 集約カード、`blockingCount` 強調、2 回目失敗昇格ヒント | Phase 1, 3 |

---

## 5. 検証・テスト計画（Phase 0〜3）

1. **Phase 0（PoC 実測）**:
   - テスト用小規模 Git リポジトリで 2 並列ブランチを実行し、`land.ps1` で意図的に `exit 4` を発生させ、ロック外コンフリクト解消→再検証→`exit 0` が通ることを確認。
   - Windows 上での `git worktree remove` 失敗率とプロセス終了直後の挙動を実測し、Phase 2 のリトライ間隔（1s, 3s, 5s）の妥当性を検証。
2. **単体テスト（C++ テストスイート拡張）**:
   - `forEach` パーサ：ネスト拒否、式構文拒否、`maxItems` 超過時の未起動失敗、`keyExpr` 重複時の `_<index>` サニタイズ。
   - `forEach` ランタイム：`bt retry --from` で `succeeded` アイテムがスキップされること、`resultsFile` 生成。
   - `template` 展開：2 階層ネスト拒否、ノード ID と `${...}` 参照の名前空間化、展開後 `bt validate` による ChainGuard 検出。
   - `TaskQueue`：`lockWaitMs` と `lockHeldMs` の分離算出、429 時の `maxAttempts` 非消費と `effectiveMax` 半減・回復。
3. **統合テスト（Windows 実機）**:
   - 別プロセスが worktree 内ファイルをオープンしてロックしている状態でジョブ完了 → ジョブは `succeeded` となり `.pending-prune.json` に退避され、ロック解放後に `hancho-cli workspace prune` で削除できること。
   - `agy /swarm` 非対話起動・終了コード・`PC_BT_RESULT_FILE` 出力の実機疎通確認（第 13.7 節の先行確認）。
