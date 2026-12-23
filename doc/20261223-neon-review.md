# 2026-12-23 コード＆設計レビュー（未コミット変更一式・詳細修正方法付き）

- 対象: `main`（`7c6bfc9`）からの未コミット変更一式（ソース・テスト 29 ファイル + 新規 `src/bt_state.h` + MCP golden 58 ファイル + `doc/20261223-design-review.md` / `doc/20261223-review-2.md`）
- レビュー観点: 正確性、状態遷移のバグ、互換性・呼び出し元の更新漏れ、2026-12-23 設計レビューとの整合性、テスト網羅性

---

## 1. サマリー（結論）

現在のワーキングツリーには、**性質の異なる 2 つの変更トラック**が混在しています。

1. **トラック A（`engine_health` / `taskqueue` / `bt_manager`）**: `doc/20261223-design-review.md` に基づく `idle_stall` 除外、`unusable` 終端状態、`HoldReason()` の時刻修正の一部実装。
2. **トラック B（BT 状態分割）**: `waitingForLlm` を `waitForLLM(SV)` / `waitForLLM(Auto)` に分割する変更（`src/bt_state.h` 新設と各レイヤへの波及）。

**このままマージ／コミットするのは危険**です。両トラックともに **Critical / High の実バグと重大な更新漏れ** が複数確認されました。

### 最優先で修正すべき項目（Top 5）

| 重要度 | トラック | 要約 | 主な該当箇所 |
|---|---|---|---|
| **Critical** | A | 2026-12-23 障害の**直接原因（コマンド文字列破壊・BT `engines` 無視・元エンジン復元なし）が未修正のまま残存** | `src/taskqueue.cpp:4529-4574`, `src/bt_manager.cpp:415-530` |
| **Critical** | A | `ProbeEngineIfDue()` が `unusable` に対して `true`（＝healthy）を返す契約違反（テストも誤仕様を固定化） | `src/engine_health.cpp:452,461`, `tests/taskqueue_smoke.cpp:4121` |
| **Critical** | B | `HasWaitingEscalation()` が `!fallbackCandidates.empty()` を見ているため、fallback 全滅・起動拒否後も永遠に `waitForLLM(Auto)` に張り付く | `src/behavior_tree.cpp:495-498`, `src/behavior_tree_escalate.cpp:506-537` |
| **High** | A | `unusable` 導入により、①一時的レート制限（例: 5時間枠）でも約2時間15分で恒久 `unusable` 化、②BT/Queue が 1 秒ポーリング無限ループ＆無期限待機になる | `src/engine_health.cpp:375`, `src/behavior_tree_exec.cpp:579-620`, `src/taskqueue.cpp:8645-8653` |
| **High** | B | `tools/freehand/src/freehand/hancho_brief.py` と `src/webui/app.js`（5 箇所）の更新漏れにより、FreeHand 監督役が escalate 待ち BT を見落とし、Web UI の Cancel ボタン・バッジ・フィルタ・開閉が壊れる | `tools/freehand/src/freehand/hancho_brief.py:34-35`, `src/webui/app.js:793,978,1093,1381,1434` |

---

## 2. トラック A: `engine_health` / 2026-12-23 設計レビュー対応

### [Critical] A-1. 2026-12-23 インシデントの直接原因がすべて未実装のまま残存

#### 問題の詳細
`doc/20261223-design-review.md` §5 のうち、今回実装されたのは `engine_health` 側の 3 点（`idle_stall` 除外、`unusable` 状態、`Timestamp()` 修正）のみ。以下がそのまま残存しており、`idle_stall` 以外の down（`rate_limited`, `startup_hang` 等）で同一インシデントが再発します。

- **コマンド文字列の部分置換によるモデル名破壊** (`src/taskqueue.cpp:4562-4563`):
  `ReplaceTextAll(job.command, oldEngine, candidate.engine)` の後に `oldModel` を置換するため、`claude` → `agy` で `claude-haiku-5-5` が `agy-haiku-5-5` に壊れる。
- **BT の `engines` 無視と上位 rank のスキップ** (`src/taskqueue.cpp:4541-4557`, `src/bt_manager.cpp:415-530`):
  `BtManager::StartJob` / `StartWorker` がジョブ JSON に許可候補も `engine_switch: false` も渡しておらず、キューはグローバル `llm::kWorker` の `currentIndex + 1` 以降だけを見て勝手に書き換える。
- **元エンジン復帰時の復元欠落・イベント未記録・`engineSwitch` 互換キー未対応** (`src/taskqueue.cpp:2668, 4566-4571, 4937`)。
- **`taskqueue why` の待機理由表示欠落** (`src/cli.cpp:4631-4633`)。

#### 詳細な修正方法

##### 1. `TaskQueueJob` に切り替え制御・復元用フィールドを追加（`src/taskqueue.h:699` 付近）
```cpp
struct TaskQueueEngineCandidate {
    std::string engine;
    std::string model;
};

// TaskQueueJob に追加
bool engineSwitch = true;                                      // engine_switch / engineSwitch
std::vector<TaskQueueEngineCandidate> allowedEngines;          // 非空ならこの候補内のみ切り替え許可
bool engineSwitched = false;                                   // 現在退避中か
std::string originalCommand;                                   // 退避前の完全なコマンド
std::string originalEngine;                                    // 退避前の engine
std::string originalModel;                                     // 退避前の model
```
- **パース (`src/taskqueue.cpp:2668, 4937` 付近)**:
  - `engine_switch` と `engineSwitch` の両方を解釈する（どちらも未指定なら `true`、どちらか明示的に `false` なら `false`）：
    ```cpp
    bool sw = true;
    if (HasJsonKey(j, "engine_switch")) sw = JsonFieldBool(j, "engine_switch", true);
    else if (HasJsonKey(j, "engineSwitch")) sw = JsonFieldBool(j, "engineSwitch", true);
    job.engineSwitch = sw;
    ```
  - `allowed_engines`（`[{"engine":"claude","model":"claude-haiku-5-5"}, ...]`）および永続化フィールド `engine_switched`, `original_command`, `original_engine`, `original_model` の読み込み・保存（`BuildJobJson` `src/taskqueue.cpp:3894` 付近とロード処理）を追加する。

##### 2. BT からのジョブ投入時に許可候補を引き渡す（`src/behavior_tree.h`, `src/behavior_tree_exec.cpp`, `src/bt_manager.cpp`）
- `BtJobSpec`（`src/behavior_tree.h:58`）と `BtWorkerSpec`（`src/behavior_tree.h:83`）に以下を追加：
  ```cpp
  bool engineSwitch = true;
  std::vector<std::pair<std::string, std::string>> allowedEngines;
  ```
- `src/behavior_tree_exec.cpp:1084-1091`（`exec` leaf）および `1177-1183`（`agent` leaf）で、`node.engineCandidates` が設定されている場合は：
  - `spec.allowedEngines` に `node.engineCandidates` の `(engine, model)` 一覧を詰める。
  - **方針の選択（推奨: B案）**:
    - **A案**: `allowedEngines` が 1 件以下なら `spec.engineSwitch = false`、2 件以上なら `allowedEngines` 内に限定してキュー切り替えを許可。
    - **B案（より安全・推奨）**: BT ノードは BT 自身が `TrySwitchEngine` / `TrySwitchFromDownEngine` / `HoldForEngine` と `switchLimits` を管理しているため、**BT が生成するジョブは原則 `engine_switch: false` とするか、少なくとも `allowedEngines` を必ず渡して範囲外切り替えを物理的に禁止**する（`engines` が claude のみなら候補 1 件なので絶対に切り替わらない）。
- `src/bt_manager.cpp:415-450`（`StartJob`）と `505-530`（`StartWorker`）で `jobJson["engine_switch"] = spec.engineSwitch;` と `jobJson["allowed_engines"] = ...;` を設定して `tqm_.AddBtJob(...)` に渡す。

##### 3. コマンドのトークン単位での構造化書き換え＋再パース検証（`src/taskqueue.cpp:716-750, 4529-4574`）
`ReplaceTextAll` を廃止し、コマンドをクォート対応トークン列に分解してオプション値とプレースホルダのみを書き換えるヘルパーを実装する。

```cpp
// クォート付きトークンの (開始オフセット, 長さ, 非クォート値) を抽出
struct CmdToken {
    size_t start = 0;
    size_t len = 0;
    std::string value;
};

static std::vector<CmdToken> TokenizeCommandWithSpans(const std::string& cmd);

static std::string QuoteArgIfNeeded(const std::string& s) {
    if (s.empty() || s.find_first_of(" \t\"") != std::string::npos) {
        std::string out = "\"";
        for (char c : s) {
            if (c == '"') out += "\\\"";
            else out.push_back(c);
        }
        out.push_back('"');
        return out;
    }
    return s;
}

static bool RewriteCommandEngineModel(const std::string& originalCmd,
                                      const std::string& jobName,
                                      const std::string& newEngine,
                                      const std::string& newModel,
                                      std::string& outCmd) {
    // 1. まず {engine} / {model} プレースホルダを置換対象とする
    // 2. トークン列を走査し、以下のフラグ値だけを置換する:
    //    -Engine <val> / -Engine=<val>
    //    -Model <val>  / -Model=<val>
    //    --model <val> / --model=<val>
    //    -m <val>      / -m=<val>
    //    ※ 値に空白が含まれる場合は QuoteArgIfNeeded(newModel) でクォートする
    //    ※ フラグ名は大小区別 / 既存 ParseCommandNamedValue と仕様を揃える
    //    ※ 値トークン置換は後ろの span から replace するとオフセットがずれない
    //
    // 3. 書き換え後に再パース検証を行う:
    std::string verifyEngine, verifyModel;
    if (!ParseCommandEngineModel(candidateCmd, jobName, verifyEngine, verifyModel)) return false;
    if (verifyEngine != newEngine) return false;
    if (!newModel.empty() && verifyModel != newModel) return false;
    outCmd = std::move(candidateCmd);
    return true;
}
```
- ついでに既存 `ParseCommandNamedValue()` (`src/taskqueue.cpp:730`) のバグも修正する：
  - 現在 `for (size_t i = 0; i + 1 < tokens.size(); ++i)` になっており、末尾トークンが `-Model=foo` 形式だと見逃す。`for (size_t i = 0; i < tokens.size(); ++i)` に変更し、`tokens[i] == flag` のときのみ `i + 1 < tokens.size()` をチェックする。

##### 4. 候補選定ルールの改善（`src/taskqueue.cpp:4529-4574`）
- `job.allowedEngines` が非空なら、グローバル worker リストではなく **`job.allowedEngines` のみを候補母集団**とする（さらに `llm::HasUsable(cfg, llm::kWorker, c.engine, c.model)` で承認済み確認）。
- `job.allowedEngines` が空（通常の非 BT ジョブ）のときだけ `llm::Usable(cfg, llm::kWorker)` を使う。
- 走査順を `currentIndex + 1` 限定ではなく **先頭（rank 1）から走査して「現在と異なり、かつ `!IsDown(health, c.engine, c.model)` である最上位候補」**を選ぶ（これにより rank 1 の healthy な `opencode` を飛ばして rank 3 に行くバグも解消される）。
- 書き換え成功時：
  - 初回退避なら `job.engineSwitched = true; job.originalCommand = job.command; job.originalEngine = oldEngine; job.originalModel = oldModel;` を保存してから `job.command = rewrittenCmd;` を適用。
  - `EmitEventLocked(tq, "jobEngineSwitched", job.id, ...)` でイベントログにも記録する（`job.notes` への追記も維持）。
  - `MarkJobChangedLocked(job)` と `SaveAllLocked()` を忘れずに呼ぶ（現行実装は `TryEngineSwitchLocked` の呼び出し後に保存漏れが起きうる）。

##### 5. 元エンジン復帰時の自動復元（`src/taskqueue.cpp:9097-9111` のスケジューラティック内）
`ProcessSchedulerTick()` の pending ジョブ走査ループの先頭で、未開始（`job.attempts.empty()` かつ `job.state == "pending"`）かつ `job.engineSwitched` のジョブを確認する：
```cpp
if (j.state == "pending" && j.engineSwitched && j.attempts.empty() &&
    !j.originalCommand.empty() && !j.originalEngine.empty()) {
    if (!engine_health::IsDown(healthSnapshot, j.originalEngine, j.originalModel)) {
        std::string curEng, curMod;
        JobEngineModel(j, curEng, curMod);
        j.command = j.originalCommand;
        j.engineSwitched = false;
        j.holdReason.clear();
        std::string note = "[engineSwitch] restored original " + j.originalEngine + "/" +
                           j.originalModel + " (from " + curEng + "/" + curMod + "; original recovered)";
        j.notes = j.notes.empty() ? note : (j.notes + "\n" + note);
        j.updatedAt = GetCurrentTimestampStr();
        EmitEventLocked(tq, "jobEngineRestored", j.id, 0);
        MarkJobChangedLocked(j);
        healthChanged = true;
    }
}
```
※ ループ前に `engine-health.json` を 1 回ロードした `healthSnapshot` を使い回せば、ジョブ数分のディスク I/O も削減できます。

##### 6. `taskqueue why` で `hold_reason` / `resource_wait` / `blocked_by` を表示（`src/cli.cpp:4595-4642`）
- `PrintTaskQueueWhy()` で `job` から `hold_reason` / `resource_wait` / `blocked_by` を取得する。
- JSON 出力に `out["holdReason"]`, `out["resourceWait"]`, `out["blockedBy"]` を含める。
- 人間向け出力で `!lastFailure.is_object()` の場合：
  ```cpp
  const std::string holdReason = job.value("hold_reason", std::string());
  const std::string resWait = job.value("resource_wait", std::string());
  const std::string blockedBy = job.value("blocked_by", std::string());
  if (!holdReason.empty()) {
      std::cout << "Held: " << holdReason << "\n";
  } else if (!resWait.empty()) {
      std::cout << "Waiting for resource: " << resWait << "\n";
  } else if (!blockedBy.empty()) {
      std::cout << "Blocked by: " << blockedBy << "\n";
  } else {
      std::cout << "No failure was recorded for this job.\n";
  }
  ```

##### 追加すべきテスト（`tests/taskqueue_smoke.cpp`）
1. `claude/claude-haiku-5-5` → `agy/Gemini 4 Hydrogen (Medium)` の切り替え後、コマンドが `-Engine agy -Model "Gemini 4 Hydrogen (Medium)"` になり、`agy-haiku-5-5` が生成されないこと。
2. `allowed_engines` に `claude` のみ指定したジョブ（および `engineSwitch: false` 指定ジョブ）は、`claude` が down でも他エンジンへ書き換わらないこと。
3. `claude` が `MarkHealthy` で復帰したとき、未開始の退避済み `pending` ジョブが自動で `claude/claude-haiku-5-5` に戻り、`jobEngineRestored` イベントが出ること（既に試行済みジョブは戻らないこと）。
4. `PrintTaskQueueWhy` が `hold_reason` 付き試行 0 回ジョブに対して `Held: engine ...` を表示すること。

---

### [Critical] A-2. `ProbeEngineIfDue()` が `unusable` に対して `true`（healthy）を返す契約違反

#### 詳細な修正方法
1. **`src/engine_health.cpp:452` と `461`** を修正：
   ```cpp
   // 修正前:
   // if (!e || e->status != "down") return true;

   // 修正後:
   if (!e) return true;
   if (e->status == "unusable") return false;
   if (e->status != "down") return true;
   ```
2. **`src/engine_health.h:124-127`** のコメントも明文化：
   ```cpp
   // Returns true if the engine is now healthy (was not down/unusable, or probe succeeded);
   // false if still down or unusable.
   ```
3. **`tests/taskqueue_smoke.cpp:4121-4122`** を修正：
   ```cpp
   Check(!eh::ProbeEngineIfDue(healthPath, "hangdummy", "m1", t0 + 86400000, settings),
         "1223: ProbeEngineIfDue returns false and does not auto-probe unusable");
   ```
   併せて、`probeCount` や `lastProbeAtMs` が `ProbeEngineIfDue` 呼び出し前後で変化していないこともアサートする。

---

### [High] A-3. `RecordFailedProbe()` が一時障害・レート制限でも 5 回で恒久 `unusable` にしてしまう

#### 詳細な修正方法

##### 1. 恒久エラー判定ヘルパーを `src/engine_health.cpp` に追加
```cpp
bool IsPermanentProbeFailure(const std::string& failureClass, const std::string& detail) {
    const std::string cls = ToLowerAscii(failureClass);
    const std::string det = ToLowerAscii(detail);
    if (cls == "invalid_model" || cls == "model_not_found" || cls == "config_error" ||
        cls == "engine_not_found" || cls == "invalid_command") {
        return true;
    }
    if (det.find("model not found") != std::string::npos ||
        det.find("unknown model") != std::string::npos ||
        det.find("does not exist") != std::string::npos ||
        det.find("not supported") != std::string::npos) {
        return true;
    }
    return false;
}

bool ShouldBecomeUnusable(const Entry& e, const std::string& lastProbeCls,
                          const std::string& detail, const Settings& settings) {
    // 1. 明確な恒久エラー（モデル不在など）は少ない回数（例: 2回、または maxProbeFailures の小さい方）で即打ち切り
    if (IsPermanentProbeFailure(lastProbeCls, detail)) {
        return e.probeCount >= std::min(2, std::max(1, settings.maxProbeFailures));
    }
    // 2. レート制限・クォータ超過は時間経過で回復する一時障害なので自動打ち切りしない
    if (IsRateLimitedClass(e.reason) || IsRateLimitedClass(lastProbeCls)) {
        return false;
    }
    // 3. 過去に成功実績がない（一度も動いたことがない設定/モデル）場合のみ、上限回数で打ち切り
    if (e.lastSuccessMs == 0) {
        return e.probeCount >= std::max(1, settings.maxProbeFailures);
    }
    // 4. 過去に成功実績があるモデルの一時障害は、自動復帰の可能性を残す（backoff 上限で継続）
    return false;
}
```
##### 2. `RecordFailedProbe()` (`src/engine_health.cpp:375`) を差し替え
```cpp
if (ShouldBecomeUnusable(*e, lastProbeCls, detail, settings)) {
    e->status = "unusable";
    e->nextProbeAtMs = 0;
    e->retryAtMs = 0;
    becameUnusable = true;
} else {
    int64_t delayMs = NextProbeDelayMs(settings, e->probeCount);
    if (IsRateLimitedClass(e->reason) && e->retryAtMs > 0 && nowMs >= e->retryAtMs) {
        delayMs = std::min<int64_t>(delayMs, 15 * 60 * 1000);
    }
    e->nextProbeAtMs = nowMs + delayMs;
    if (e->retryAtMs > e->nextProbeAtMs) e->nextProbeAtMs = e->retryAtMs;
}
```
##### 3. `doc/20261223-design-review.md` §4.3 も合わせて更新
- 「成功実績なし (`lastSuccessMs == 0`) または恒久設定エラーの場合に上限で `unusable` とし、成功実績あり・レート制限は低頻度 probe を継続する」旨を明記する。

##### 追加すべきテスト（`tests/taskqueue_smoke.cpp`）
1. `lastSuccessMs > 0`（事前に `MarkSuccess` 済み）のモデルで `probe_failed` が `maxProbeFailures` 回続いても `status == "down"` のまま（`unusable` にならない）。
2. `reason == "rate_limited"` のモデルで `probe_failed` が `maxProbeFailures` 回続いても `status == "down"` のまま（ただし `detail` が `"model not found"` のような恒久エラーなら `unusable` に遷移する）。
3. `lastSuccessMs == 0` のモデルで非レート制限の `probe_failed` が `maxProbeFailures` 回続くと `status == "unusable"` になる。

---

### [High] A-4. `unusable` 状態の BT / TaskQueue の 1 秒ポーリング無限ループと無期限放置の解消

#### 詳細な修正方法

##### 1. `IBtEngineHealth` に `IsUnusable` を追加（`src/behavior_tree.h`, `src/bt_manager.h`, `src/bt_manager.cpp`）
- `src/behavior_tree.h:142` (`IBtEngineHealth`):
  ```cpp
  virtual bool IsUnusable(const std::string& /*engine*/, const std::string& /*model*/) const { return false; }
  ```
- `src/bt_manager.h:65` / `src/bt_manager.cpp:300`:
  ```cpp
  bool BtManager::IsUnusable(const std::string& engine, const std::string& model) const {
      engine_health::Store store;
      std::string err;
      if (!engine_health::Load(engine_health::DefaultPath(), store, err)) return false;
      const engine_health::Entry* e = engine_health::Find(store, engine, model);
      return e && e->status == "unusable";
  }
  ```

##### 2. BT 側の `TryRecoverDownEngine` / `HoldForEngine` / `StartAgentLeaf` / `CheckTimers` を修正
- **`src/behavior_tree_exec.cpp:579-600` (`TryRecoverDownEngine`)**:
  - 入口で `if (bt.health_->IsUnusable(engine, model)) return false;` を即返す（`ProbeUncached` も `RecordFailedProbe` も一切呼ばない）。
  - 防御的に `pr.failureClass == "engine_unusable"` も `probe_in_flight` / `probe_not_due` と同様に `RecordFailedProbe` をスキップする。
- **`src/behavior_tree_exec.cpp:603-619` (`HoldForEngine`)**:
  - 入口で `if (bt.health_->IsUnusable(engine, model)) return false;` とする。`unusable` は自動復帰しないため `waitingForEngine = true` には入れない。
- **`src/behavior_tree_exec.cpp:1084` (`exec` leaf) と `1170` (`agent` leaf)**:
  - `HoldForEngine(...)` の直前で `IsUnusable` を確認し、unusable ならノードを即失敗させて `catch` / `escalate` へ流す：
    ```cpp
    if (bt.health_ && !effEng.empty() && bt.health_->IsUnusable(effEng, effMod)) {
        node.state = "failed";
        node.lastEngine = effEng;
        node.lastModel = effMod;
        node.detail = "engine_unusable: " + effEng + "/" + effMod +
                      " (probing stopped; reset with 'hancho-cli agent health --reset " +
                      effEng + "/" + effMod + "')";
        json diag = {{"class", "engine_unusable"}, {"summary", node.detail}};
        ApplyFailureDiagnostic(bt, node, diag.dump(), false, nowMs);
        bt.EmitEvent(nowMs, "nodeFinished", node.nodeKey, node.state, node.detail, node.runs);
        return;
    }
    ```
  - また `agent` leaf の候補ループ（`src/behavior_tree_exec.cpp:1121-1131`）では、`IsUnusable` な候補は `TryRecoverDownEngine` を呼ばず `"engineUnusable"` 理由でスキップする。
- **`src/behavior_tree_runtime.cpp:350-375` (`CheckTimers`)**:
  - `node.waitingForEngine` 中にバックグラウンド probe 失敗で対象エンジンが `down` → `unusable` へ昇格したケースを検出する：
    ```cpp
    if (bt.health_ && bt.health_->IsUnusable(node.lastEngine, node.lastModel)) {
        node.waitingForEngine = false;
        node.engineWaitUntilMs = 0;
        node.state = "failed";
        node.detail = "engine_unusable: " + node.lastEngine + "/" + node.lastModel;
        json diag = {{"class", "engine_unusable"}, {"summary", node.detail}};
        ApplyFailureDiagnostic(bt, node, diag.dump(), false, nowMs);
        bt.EmitEvent(nowMs, "nodeFinished", node.nodeKey, node.state, node.detail, node.runs);
        anyFired = true;
        return;
    }
    ```
    これで 1 秒ループが完全に止まり、BT の `catch` / `escalate` が即座に発動する。

##### 3. TaskQueue 側の `ApplyAttemptOutcome` とスケジューラを修正（`src/taskqueue.cpp:8645-8660, 9097-9111`）
- **`src/taskqueue.cpp:8645` (`ApplyAttemptOutcome`)**:
  `e->status == "unusable"` の場合は `engineWaiting` で `pending` に戻さない（自動復帰しないため）：
  ```cpp
  // down（自動復帰待ち）のときだけ engineWaiting で保留する。
  // unusable のときは通常失敗経路へ落とし、BT への通知・escalate を機能させる。
  if (e && e->status == "down" && countedAttempts < job.maxAttempts) {
      ...
  }
  ```
- **試行 0 回のまま `unusable` になった `pending` ジョブ (`src/taskqueue.cpp:9097-9111`)**:
  - `TryEngineSwitchLocked()` で別候補へ移せない場合：
    - BT 由来ジョブ（`!j.bt.id.empty()`）なら、ジョブを `failed`（`failureClass = "engine_unusable"`, `summary = e->HoldReason()`）にして `OnTaskQueueJobFinished` → BT の `catch` / `escalate` に渡す。
    - 非 BT ジョブは「`pending` + `hold_reason` で人間が `--reset` したら再開」を残す場合でも、既に `holdReason` が同じなら毎回 `MarkJobChangedLocked` や高頻度再評価を行わず、**`retryAtMs` を設定せず `IsReadyLocked` の `holdReason` チェックだけで待機させる**（さらに `taskqueue_smoke.cpp:4150-4165` のテスト方針に合わせて、非 BT ジョブは手動 `--reset` で再開・BT ジョブは失敗→escalate の使い分けを仕様として明文化する）。

---

### [Medium] A-5. `IsDownWorthyFailure` の二重定義解消と `RecordZeroEventFailure`

#### 詳細な修正方法
1. **`src/behavior_tree.h:154-158`**:
   - `engine_health.h` の純粋文字列判定関数 `engine_health::IsDownWorthyFailure(failureClass)`（ファイル I/O なし）を呼ぶか、軽量ヘッダ（または `engine_health.h`）から参照して二重定義をなくす。
2. **`src/taskqueue.cpp:8533`**:
   - `RecordZeroEventFailure()` を呼ぶ条件を「エンジン起因の可能性がある失敗（`IsDownWorthyFailure` または `exitCode != 0` かつコマンド起動成功・タイムアウト等）」に絞り、存在しないコマンドの起動失敗等で誤カウントしないようにする。

---

## 3. トラック B: `waitForLLM(SV)` / `waitForLLM(Auto)` 分割

### [Critical] B-1. `HasWaitingEscalation()` が fallback 全滅・起動拒否後も `waitForLLM(Auto)` に張り付くバグ

#### 詳細な修正方法

1. **`src/behavior_tree_escalate.cpp:506-537` (`LaunchEscalateFallback`)**:
   supervisor 待ちへフォールバックする全経路で `fallbackCandidates` と `fallbackCandidateIndex` を必ずクリアする：
   ```cpp
   // 1) L489 (usable.empty()): すでに空だが明示クリアして安全化
   node.fallbackLaunched = false;
   node.fallbackDeadlineMs = 0;
   node.fallbackCandidates.clear();
   node.fallbackCandidateIndex = 0;

   // 2) L506 (node.fallbackCandidateIndex >= node.fallbackCandidates.size()):
   node.fallbackLaunched = false;
   node.fallbackDeadlineMs = 0;
   node.fallbackCandidates.clear();
   node.fallbackCandidateIndex = 0;

   // 3) L534 (else: runner_->StartWorker が空 jobId を返した):
   node.fallbackLaunched = false;
   node.fallbackDeadlineMs = 0;
   node.fallbackCandidates.clear();
   node.fallbackCandidateIndex = 0;
   ```
   また、`LaunchEscalateFallback` 入口の `!bt.runner_`（L442）でも同様に `node.fallbackLaunched = false; node.fallbackCandidates.clear(); node.fallbackCandidateIndex = 0;` に戻す。

2. **`src/behavior_tree.cpp:488-513` (`HasWaitingEscalation`)**:
   「今 Auto が稼働中、または次候補の起動タイマーが待機中」の条件を厳密化する（B-2 の `svOut` も同時に導入）：
   ```cpp
   bool BehaviorTree::Impl::HasWaitingEscalation(const BtNode& node,
                                                 bool* userOut,
                                                 bool* svOut,
                                                 bool* autoOut) const {
       bool found = false;
       if (node.type == "escalate" && node.state == "running") {
           found = true;
           if (node.responderUser) {
               if (userOut) *userOut = true;
           } else {
               const bool autoActive =
                   !node.fallbackJobId.empty() ||
                   (!node.fallbackCandidates.empty() &&
                    node.fallbackCandidateIndex < node.fallbackCandidates.size() &&
                    node.fallbackDeadlineMs > 0);
               if (autoActive) {
                   if (autoOut) *autoOut = true;
               } else {
                   if (svOut) *svOut = true;
               }
           }
       }
       // ... 子ノード再帰呼び出しに (userOut, svOut, autoOut) を渡す
       return found;
   }
   ```
   ※ `src/behavior_tree_runtime.cpp:587-594`（fallback 失敗→次候補 1 秒待ち）では `fallbackCandidateIndex++`, `fallbackDeadlineMs = nowMs + 1000` になっているため、`autoActive` は正しく `true` のまま維持されます。また、`ApplyEscalateAnswer` で回答確定後は `node.state != "running"` になるので影響しません（念のため `ApplyEscalateAnswer` でも `node.fallbackLaunched = false; node.fallbackCandidates.clear(); node.fallbackCandidateIndex = 0;` をクリーンアップすると再試行時にも安全）。

3. **`src/behavior_tree_internal.h:379`**:
   `HasWaitingEscalation` の宣言シグネチャを `(const BtNode& node, bool* userOut = nullptr, bool* svOut = nullptr, bool* autoOut = nullptr) const` に更新する。

---

### [High] B-2. 並列 `escalate` での `SV` vs `Auto` 優先順位

#### 詳細な修正方法
`src/behavior_tree.cpp:515-521` (`WaitingTreeState`) を B-1 の `svOut` を使って修正する：
```cpp
std::string BehaviorTree::Impl::WaitingTreeState() const {
    bool user = false;
    bool svWait = false;
    bool autoWait = false;
    if (!HasWaitingEscalation(*root, &user, &svWait, &autoWait)) return "running";
    if (user) return "waitingForUser";
    if (svWait) return kBtWaitLlmSupervisor;
    return autoWait ? kBtWaitLlmAuto : kBtWaitLlmSupervisor;
}
```
優先順位が **「`waitingForUser`（人の介入必須）＞ `waitForLLM(SV)`（SV 介入必須）＞ `waitForLLM(Auto)`（自動応答中）」** となり、人が答えないといけない枝や SV が答えないといけない枝が Auto 枝に隠されなくなります。

---

### [High] B-3. `tools/freehand/src/freehand/hancho_brief.py` の更新漏れ

#### 詳細な修正方法
1. **`tools/freehand/src/freehand/hancho_brief.py:34-35`** を更新：
   ```python
   # A tree in one of these states still has work or needs a decision.
   ACTIVE_BT_STATES = frozenset({
       "running",
       "waitForLLM(SV)",
       "waitForLLM(Auto)",
       "waitingForLlm",   # legacy alias
       "waitingForUser",
   })
   WAITING_BT_STATES = frozenset({
       "waitForLLM(SV)",
       "waitingForLlm",   # legacy alias
       "waitingForUser",
   })
   ```
   ※ `waitForLLM(Auto)` は Hancho が自動で fallback LLM に聞いている最中なので、`ACTIVE_BT_STATES` には含めてブリーフ上に表示しつつ、`WAITING_BT_STATES`（supervisor を起こすトリガー）からは外すのが最も自然です（fallback が全滅して `waitForLLM(SV)` に落ちた瞬間に `before != after and after in WAITING_BT_STATES` で SV が起きます）。
   ※ B-5 で `waitForLLM(Auto)` でも SV を起こす方針を選ぶなら `WAITING_BT_STATES` にも追加してください。
2. `tools/freehand/` に既存の pytest テストがあれば、`waitForLLM(SV)` / `waitForLLM(Auto)` の両方の状態遷移テストを追加する。

---

### [High] B-4. `src/webui/app.js`（5 箇所）と `src/webui_assets.cpp` の修正

#### 詳細な修正方法
1. **`src/webui/app.js`** のヘルパー領域（`getBadgeClass` の直前、L788 付近）に共通関数を追加する：
   ```js
   function isWaitDecisionState(stateStr) {
     const s = (stateStr || '').toLowerCase();
     return s === 'waitforllm(sv)' || s === 'waitforllm(auto)' ||
            s === 'waitingforllm' || s === 'waitingforuser';
   }
   ```
2. 以下の 6 箇所をすべて `isWaitDecisionState(...)` に統一する：
   - **L793 (`getBadgeClass`)**:
     ```js
     if (s === 'pending' || s === 'queued' || s === 'waiting' || s === 'planned' ||
         s === 'standby' || isWaitDecisionState(s) || s === 'paused') return 'badge badge-planned';
     ```
   - **L978 (`jobStateSymbol`)**:
     ```js
     if (s === 'running' || isWaitDecisionState(s) || s === 'paused') return '▶';
     ```
   - **L1092-1093 (`filter === 'pending'`)**:
     ```js
     if (filter === 'pending' && st !== 'pending' && st !== 'queued' && st !== 'waiting' &&
         st !== 'planned' && !isWaitDecisionState(st) && st !== 'paused') return false;
     ```
   - **L1340-1341 (`dExpDef`)**:
     ```js
     const dExpDef = d.state === 'running' || d.state === 'failed' || d.state === 'open' ||
                     isWaitDecisionState(d.state) || d.state === 'paused';
     ```
   - **L1381 (`dCancelBtn`)**:
     ```js
     const dCancelBtn = (dStLower === 'running' || isWaitDecisionState(dStLower) || dStLower === 'paused')
       ? `<button class="btn btn-sm btn-danger btn-job-cancel" data-key="${escapeHtml(dirKey)}">Cancel</button>` : '';
     ```
   - **L1433-1434 (`.direction-heading-row` クリックトグルの `defExp`)**:
     ```js
     const defExp = dRowState === 'running' || dRowState === 'failed' || dRowState === 'open' ||
                    isWaitDecisionState(dRowState) || dRowState === 'paused';
     ```
3. **`src/webui_assets.cpp`** の対応チャンク（`kAppJs_3`, `kAppJs_4`, `kAppJs_5`, `kAppJs_6` 内の同一 6 箇所）を `src/webui/app.js` と 1 バイト違わず同期させる。

---

### [Medium] B-5. `bt_wait` / `bt_wait_many` の `waitForLLM(Auto)` 時の挙動の明確化

#### 詳細な修正方法（2 案から選択）

- **案 1（推奨: `Auto` では supervisor を起こさない）**:
  - `src/bt_manager_api.cpp:809` (`Wait`) と `867` (`WaitMany`) の `isWaiting` 条件を以下に変更：
    ```cpp
    // Auto fallback は Hancho が自律で回答待ち中。SV を起こすべきなのは SV待ち / User待ち / paused。
    const bool isWaiting = (st == kBtWaitLlmSupervisor || st == "waitingForLlm" ||
                            st == "waitingForUser" || st == "paused");
    ```
  - `doc/bt-spec.md:160`, `src/cli.cpp:3505, 3914`, `src/mcp_server.cpp:1370, 1380`, `src/main.cpp:246` の説明を「`waitForLLM(SV)` / `waitingForUser` / `paused` で返る（`waitForLLM(Auto)` 中は自動回答を待ち続け、失敗して `waitForLLM(SV)` に移ったときや完了時に返る）」に更新する。
- **案 2（現状通り `Auto` でも返す仕様を維持）**:
  - `src/bt_manager_api.cpp` はそのままにし、`src/mcp_server.cpp` / `src/cli.cpp` / `doc/bt-spec.md` / スキル文書に「`waitForLLM(Auto)` は Hancho が代理 LLM の返答待ち中。そのまま任せるなら `sinceVersion` を更新して再 `bt_wait` し、強制介入したい場合のみ `bt_resume` する」と運用手順を明記する。

---

### [Medium] B-6. `gui_dashboard.cpp` / `taskqueue.cpp` / `task_lineage_view.h` の `waitingForUser` 混同と冗長判定

#### 詳細な修正方法
1. **`src/gui_dashboard.cpp:5580-5583` (`TaskQueueStateLabel`)**:
   ```cpp
   if (state == "waitingForUser") {
       return Tr(L"ユーザー判断待ち (右クリックで回答)", L"Waiting for user (right-click to answer)",
                 L"Esperando usuario (clic derecho para responder)");
   }
   if (state == "waitingForLlm") {
       return Tr(L"LLM 応答待ち (SV: 右クリックで回答)", L"Waiting for LLM (SV, right-click to answer)",
                 L"Esperando LLM (SV, clic derecho para responder)");
   }
   ```
2. **`src/taskqueue.cpp:12188` (`TaskOpenWhyLocked`)**:
   ```cpp
   const std::string whyKind = (state == "waitingForUser") ? "waiting_for_user"
                               : IsWaitForLlmState(state) ? "waiting_for_llm"
                               : (state == "paused") ? "paused" : "idle";
   ```
   L12254 のジョブ側も同様に `waitingForUser` と `IsWaitForLlmState` の文言を分ける（`waitingForPermit` は L12251 で分離済みだが `waitingForUser` が `waiting_for_permit` に吸われている箇所も整理する）。
3. **`src/task_lineage_view.h:232, 312, 930`**:
   `(state == "waitingForPermit" || state == "waitingForUser") || IsWaitDecisionState(state)` を `state == "waitingForPermit" || IsWaitDecisionState(state)` に簡潔化する。

---

### [Low] B-7. ドキュメント・スキル・テスト・コミット構成の整理

#### 詳細な修正方法
1. **ドキュメント・スキルの更新**:
   - `doc/mcp-tools.md:27, 111`: `waitingForLlm` → `waitForLLM(SV), waitForLLM(Auto), waitingForUser` に更新。
   - `skills/hancho/reference/02-supervisor-rules.md` / `02-supervisor-rules-ja.md` (L10)
   - `skills/hancho/reference/03-commands.md` / `03-commands-ja.md` (L124)
   - `skills/hancho/reference/04-behavior-tree.md` / `04-behavior-tree-ja.md` (L82, L95)
   すべて旧 `waitingForLlm` を `waitForLLM(SV)` / `waitForLLM(Auto)` 表現へ統一（必要なら「旧 `waitingForLlm` は互換エイリアス」と併記）。
2. **追加すべきテストケース**:
   - **`tests/behavior_tree_smoke_part2.cpp`**:
     - (B-1) fallback 候補が 1 つ起動され、失敗して候補枯渇（または `StartWorker` が `""` を返す）後に `bt.State() == kBtWaitLlmSupervisor` に戻ること。
     - (B-2) `parallel` の枝 1 が `waitForLLM(Auto)`、枝 2 が `waitForLLM(SV)` のとき `bt.State() == kBtWaitLlmSupervisor` になること。さらに枝 3 が `waitingForUser` なら `waitingForUser` が勝つこと。
     - (復元) `LoadFromStateJson` で `state: "waitingForLlm"` かつ escalate ノードに `jobs: ["bt-ask-1"]` がある JSON を読み込んだとき `kBtWaitLlmAuto` に復元されること。
   - **`tests/bt_regression_smoke.cpp` または `tests/behavior_tree_smoke_part2.cpp`**:
     - (A-4) `FakeHealth::IsUnusable()` が `true` を返すとき、`HoldForEngine` に吸われず即 `failed` (`engine_unusable`) になって `catch` / `escalate` へ遷移し、`ProbeUncached` も `RecordFailedProbe` も呼ばれないこと。
3. **コミット分離手順**:
   - **Commit 1（トラック B）**: `src/bt_state.h`、`behavior_tree*`、`bt_manager*`（`IsWaitDecisionState` 関連のみ）、`task_lineage_view.h`、`ipc_server.cpp`、`cli.cpp`（状態文言）、`gui_dashboard.cpp`（状態表示）、`mcp_server.cpp`、`main.cpp`、`src/webui/app.js`、`src/webui_assets.cpp`、`tools/freehand/src/freehand/hancho_brief.py`、`doc/bt-spec.md`、`doc/mcp-tools.md`、`skills/hancho/reference/*`、BT テスト＆golden ファイル。
   - **Commit 2（トラック A）**: `src/engine_health.*`、`src/taskqueue.{h,cpp}`（障害分類・`unusable`・構造化書き換え・復元・イベント）、`src/behavior_tree*` / `src/bt_manager*`（`IsUnusable`・`allowedEngines`）、`src/cli.cpp`（`agent health` / `taskqueue why`）、`src/gui_dashboard.cpp`（`EvaluateSupervisorHint`）、`tests/taskqueue_smoke.cpp`、`doc/20261223-design-review.md`。

---

## 4. 推奨する実装・検証の進め方

1. **まずトラック B の修正を完結させてテストを通す**（B-1 → B-2 → B-3 → B-4 → B-5 方針決定 → B-6 → B-7）。
   - 対象テスト: `behavior_tree_smoke`, `bt_integration_smoke`, `bt_ipc_smoke`, `bt_regression_smoke`, `bt_debug_view_smoke`, `api_tests`, MCP golden リグレッションテスト、FreeHand テスト。
2. **次にトラック A の設計確定（A-3）と全修正を実装する**（A-2 → A-3 → A-4 → A-1 → A-5）。
   - 対象テスト: `taskqueue_smoke`, `behavior_tree_smoke`, `bt_integration_smoke`, `bt_regression_smoke`。
3. それぞれのトラックを別コミットとして積む。
