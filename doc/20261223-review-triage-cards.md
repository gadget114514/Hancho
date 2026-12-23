# トリアージ仕様＆実装の全面修正 — タスクカード TR-01〜TR-09（詳細実装ガイド付き）

- 参照元: [20261223-review-triage.md](20261223-review-triage.md)
- 対象ブランチ: `main`（0.12 系。`stable` / 0.11 系にはバックポートしない）
- ゴール: 「トリアージを開けば、人間が 3 秒で **何が起きたか・今なにをすれば終わるか** を理解し、選んだ処置がエラーや嘘なく確実に動く」状態にする。

---

## 1. 仮の決定（実装前に合意すべき仕様判断）

| # | 論点 | 仮の決定 |
|---|---|---|
| 1 | `direction_failure` がリトライ後に再失敗したときのカード管理 | `doc/terminology.md`（「1 direction につき最大 1 カード、id = directionId」）に合わせ、**同一カードを `state = "pending"` に再オープン**する。前回の `decision` / `outcome` は `decisionHistory[]` に積んで履歴を失わない。 |
| 2 | `direction_failure` の自動リトライ条件（`semi` モード） | 失敗ジョブ全件が明確な一時障害（`crash` / `killed`、高確信度）のときだけ `retry (high)` を推奨して自動実行を許可する。通常のビルド/テスト失敗・認証/権限エラー・複数原因混在は `confidence: "medium"` 以下にし、勝手に自動再実行しない。 |
| 3 | 閲覧のみの候補（`investigate`, `show_holder`）の扱い | 状態を変えるべきでない閲覧操作のため、**新規カードの `candidates` から削除**し、GUI の独立した閲覧ボタン（「📄 ログを開く」「🔒 保持ジョブを見る」）に分離する。古いカード互換のため `DecideInternal` の分岐は残す。 |
| 4 | `retry_with_change` と `recover_workspace` の扱い | `retry_with_change` は `params.engine` / `params.model`（または `params.command` / `params.instructions`）を受け取って実際にジョブ更新＋再実行する正式アクションとして実装する。`recover_workspace` は `Decide()` で既存 `cwd` を引き継ぐ `Handoff` へ繋ぐ。 |
| 5 | `fix_spec` と「🤖 解決させる（バッチ）」の重複 | GUI では **「🛠 AI に修正＋再実行を任せる（バッチ）」に統合**する（`fix_spec` は CLI/MCP 互換の候補 ID として `Handoff` に転送する挙動を残すが、GUI 上で同じ操作がラジオとボタンに二重表示されないようにする）。 |
| 6 | GUI の状態分類（人間向けタブ） | 14 チェックボックス＋8 KPI タイルを **4 タブ** に集約する：① **要判断**（`action_required`）、② **進行中**（`in_progress`）、③ **自動・要確認**（`auto_unreviewed`）、④ **完了**（`done`）。 |
| 7 | `timing_divergence` / `resource_wait` / `process_failure` の既定扱い | `timing_divergence` と `resource_wait` は既定オフ（`triage_kinds` で明示オンにした場合のみ生成）。`process_failure` は `uncertain` モードで自動 LLM 相談しない（ボタン押下時のみ）。 |
| 8 | 3 言語対応 | ユーザーに見えるすべての新規文言は `Tr(L"日本語", L"English", L"Español")` または `triage_text.cpp` の 3 言語（`ja` / `en` / `es`）で実装する。 |

---

## 2. カード一覧と依存関係

| ID | Phase | タイトル | 優先度 | 見積 | 依存 (`--after`) | 主な対象ファイル |
|---|---|---|---|---|---|---|
| **TR-01** | 1 | `direction_failure` 再失敗デッドロック解消＆原因ベース推奨 | Critical | 60m | — | `src/triage.cpp`, `src/triage_manager.cpp`, `tests/triage_smoke.cpp` |
| **TR-02** | 1 | 未実装・壊れた候補の一掃（全候補実行疎通＋閲覧候補分離） | Critical | 90m | `TR-01` | `src/triage.cpp`, `src/triage_manager.h`, `src/triage_manager.cpp`, `src/ipc_server.cpp`, `src/cli.cpp`, `tests/triage_smoke.cpp` |
| **TR-03** | 1 | トリアージ裏バグ修正（LogDigests・`process_failure` 誤送信・要約即時反映・翻訳補完） | High | 45m | `TR-02` | `src/triage.cpp`, `src/triage_manager.cpp`, `src/triage_text.cpp`, `tests/triage_smoke.cpp` |
| **TR-04** | 1 | GUI の `direction_failure` 完全対応＆`クリア`/ログボタン修正 | Critical | 60m | `TR-01`, `TR-03` | `src/gui_dashboard.cpp` |
| **TR-05** | 1 | GUI 追加入力 UI（`bt_resume`・`retry_with_change`・`redo`・保持ジョブ閲覧） | High | 75m | `TR-02`, `TR-04` | `src/gui_dashboard.cpp` |
| **TR-06** | 2 | 「今あなたがすること」行動ガイド生成＆GUI/CLI 表示 | High | 60m | `TR-04` | `src/triage_text.h`, `src/triage_text.cpp`, `src/gui_dashboard.cpp`, `src/cli.cpp`, `tests/triage_smoke.cpp` |
| **TR-07** | 2 | GUI トリアージの 4 タブ化・6 列化・重複ボタン統合 | High | 90m | `TR-05`, `TR-06` | `src/gui_dashboard.cpp` |
| **TR-08** | 3 | 対象種別の整理＆正式仕様書（`doc/triage-spec.md`）・スキル・CLI/MCP 同期 | Medium | 45m | `TR-01`..`TR-07` | `src/triage.cpp`, `src/cli.cpp`, `src/mcp_server.cpp`, `src/gui_dashboard.cpp`, `doc/triage-spec.md`, `doc/mcp-tools.md`, `skills/hancho/reference/05-operations*.md` |
| **TR-09** | 3 | Release 一括ビルド・全自動テスト・GUI 手動確認 | High | 30m | `TR-01`..`TR-08` | ビルド・テスト実行のみ |

> **並列実行の注意**:
> - `TR-01` → `TR-02` → `TR-03` は `src/triage.cpp` / `src/triage_manager.cpp` を共有するため直列実行。
> - `TR-04` → `TR-05` → `TR-06` → `TR-07` は `src/gui_dashboard.cpp` を共有するため直列実行。

---

## 3. 共通の約束（全カード共通）

- **Authorised edits 外のファイルは触らない**。やむを得ず触った場合は結果レポートに理由を書く。
- 各ファイルの既存改行コード（LF / CRLF）を保つ。
- 既存の有効なテストを弱めたり消したりしない（仕様変更に伴う期待値変更はコメントに理由を明記）。
- 動いているダッシュボードや Hancho のプロセスを起動・終了しない。
- コミットは別指示があるまで行わない。

---

## 4. 各タスクカード詳細実装ガイド

---

### TR-01: `direction_failure` の再失敗デッドロック解消と失敗原因ベースの推奨ロジック

- **優先度**: Critical / **見積**: 60 min / **前提**: なし
- **Authorised edits**: `src/triage.cpp`, `src/triage_manager.cpp`, `tests/triage_smoke.cpp`

#### 変更 1: `failureStamp` 計算ヘルパーと原因ベース推奨（`src/triage.cpp:821-925` `BuildDirectionFailureCard`）

`BuildDirectionFailureCard` の直前に決定論的な失敗世代スタンプ関数を追加する：

```cpp
// direction 内の最新失敗世代を一意に表すスタンプ。
// リトライ後に再び失敗すると試行番号または終了時刻が変わるため、再オープン判定に使える。
std::string BuildDirectionFailureStamp(const DirectionFailure& dir) {
    std::vector<std::string> parts;
    parts.reserve(dir.failedJobs.size());
    for (const json* job : dir.failedJobs) {
        if (!job || !job->is_object()) continue;
        const std::string id = String(*job, "id");
        const json attempts = Array(*job, "attempts");
        const json last = LastAttempt(*job);
        const long long attemptN = attempts.empty()
            ? Number(*job, "attempt_count", 0)
            : Number(last, "n", static_cast<long long>(attempts.size()));
        const std::string endAt = String(last, "end", String(*job, "updated_at"));
        parts.push_back(id + "#" + std::to_string(attemptN) + "@" + endAt);
    }
    std::sort(parts.begin(), parts.end());
    std::string out;
    for (size_t i = 0; i < parts.size(); ++i) {
        if (i > 0) out += '|';
        out += parts[i];
    }
    return out;
}
```

次に、`BuildDirectionFailureCard` 内の固定 `recommendation`（`src/triage.cpp:919-922`）を、失敗ジョブの診断を集約するロジックに置き換える：

```cpp
bool anyNeedsHuman = (repeatedBadge && repeatedBadge->is_object());
bool allTransientHigh = !dir.failedJobs.empty();
bool allProgressingTimeout = !dir.failedJobs.empty();
for (const json* job : dir.failedJobs) {
    const json failure = FailureFor(*job);
    const std::string cls = FailureClass(failure);
    const std::string sug = String(failure, "suggestedAction");
    const std::string conf = Confidence(failure);
    if (cls == "auth_error" || cls == "permission_denied" || cls == "cancelled" ||
        sug == "human" || sug == "escalate") {
        anyNeedsHuman = true;
    }
    const bool transient = (cls == "crash" || cls == "killed") && conf == "high";
    if (!transient) allTransientHigh = false;
    const bool progTimeout = (cls == "timeout" || AttemptReason(LastAttempt(*job)) == "timed_out") &&
                             TriageTimeoutPattern(*job) == "progressing";
    if (!progTimeout) allProgressingTimeout = false;
}

std::string recCandidate;
std::string recConfidence = "low";
std::string recRationale = "Check the failed job(s) and choose whether to retry, rescue with changes, or ignore.";
std::string recRationaleKey = "directionCheckCause";

if (anyNeedsHuman) {
    recCandidate.clear();
    recConfidence = "low";
    recRationale = "One or more failures require human judgment (or repeated lineage failure).";
    recRationaleKey = "directionNeedsHuman";
} else if (allTransientHigh) {
    recCandidate = "retry";
    recConfidence = "high";
    recRationale = "All failed jobs appear to be transient crashes; an unchanged retry is safe.";
    recRationaleKey = "directionTransientRetry";
} else if (allProgressingTimeout) {
    recCandidate = "retry";
    recConfidence = "medium";
    recRationale = "Jobs were still progressing near timeout; review timeout settings or retry.";
    recRationaleKey = "directionTimeoutProgressing";
}
```

- `target["failureStamp"] = BuildDirectionFailureStamp(dir);` を追加。
- `flags["needsHuman"] = anyNeedsHuman;` を設定。
- `info["reason"]` の `recommendationRationale` と `card["recommendation"]` に上記の `recCandidate`, `recConfidence`, `recRationale`, `recRationaleKey` を設定する。

#### 変更 2: `MergeTriageCards` で `direction_failure` の再失敗を検出して再オープン（`src/triage.cpp:1563-1615`）

`MergeTriageCards` の `else if (String(*found, "state") == "pending")` の直後に、`acted` カードの再オープン分岐を追加する：

```cpp
} else if (String(*found, "kind") == "direction_failure" &&
           String(*found, "state") == "acted") {
    const std::string oldStamp = String(Object(*found, "target"), "failureStamp");
    const std::string newStamp = String(Object(candidate, "target"), "failureStamp");
    const json prevDecision = Object(*found, "decision");
    const std::string decidedStamp = String(prevDecision, "failureStamp", oldStamp);
    // 前回の判断時点より新しい失敗が発生した → カードを再オープンして人間が再判断できるようにする
    if (!newStamp.empty() && newStamp != decidedStamp) {
        json history = Array(*found, "decisionHistory");
        if (!prevDecision.empty()) {
            json entry = prevDecision;
            const json prevOutcome = Object(*found, "outcome");
            if (!prevOutcome.empty()) entry["outcome"] = prevOutcome;
            history.push_back(std::move(entry));
            while (history.size() > 10) history.erase(history.begin());
        }
        const std::string createdAt = String(*found, "createdAt", now);
        *found = candidate;
        (*found)["createdAt"] = createdAt;
        (*found)["updatedAt"] = now;
        (*found)["state"] = "pending";
        (*found)["lifecycle"] = "pending";
        (*found)["decision"] = nullptr;
        (*found)["advice"] = nullptr;
        (*found)["adviceState"] = "none";
        (*found).erase("outcome");
        (*found).erase("handoff");
        (*found).erase("manual");
        if (!history.empty()) (*found)["decisionHistory"] = std::move(history);
        added.push_back(String(*found, "id"));
    }
}
```

#### 変更 3: `DecideInternal` で決定時点の `failureStamp` を記録（`src/triage_manager.cpp:1395-1402`）

`decision` JSON 構築時に以下を 1 行追加する：
```cpp
const std::string failureStamp = GetString(target, "failureStamp");
if (!failureStamp.empty()) decision["failureStamp"] = failureStamp;
```

#### 変更 4: `TriageOutcome` の `direction_failure` 判定改善（`src/triage.cpp:1987-2031`）

`direction_failure` かつ `failed > 0`（または `treeState == "failed"`）の分岐で、決定時点より新しい失敗があるかを確認する：
- `const std::string decidedAt = String(Object(card, "decision"), "at");`
- `failedJobIds` のうち 1 件でも最新試行の `end` が `decidedAt` より新しい（`end > decidedAt`）場合は `out["state"] = "failed_again"; out["detail"] = "the direction failed again";` を返す。
- 決定以降に試行が増えていない場合のみ `out["state"] = "not_rerun"; out["detail"] = "no rerun ran after the decision";` を返す。

#### テストコード方針（`tests/triage_smoke.cpp`）
1. `nonzero_exit` ジョブを持つ direction で `BuildTriageCandidates` → `recommendation.confidence == "low"` かつ `TriageAutoChoice(store, card, "semi", by, whyNot).empty()` を確認。
2. `crash`（`confidence: "high"`）ジョブのみの direction → `recommendation.candidateId == "retry"`, `confidence == "high"`、`TriageAutoChoice` が `"retry"` を返すことを確認。
3. テスト用 `store` で `direction_failure` カードを `state = "acted"`, `decision = {"candidateId":"retry", "failureStamp":"j1#1@2026-12-23 10:00:00"}` にした状態で、試行 2 回目失敗（`j1#2@2026-12-23 10:05:00`）の `fresh` を `MergeTriageCards` に渡す → `state == "pending"`, `decision.is_null()`, `decisionHistory.size() == 1` を確認。
4. 同じスタンプ `j1#1@2026-12-23 10:00:00` のまま再マージしても `state == "acted"` のままで再オープンしないことを確認。

---

### TR-02: 未実装・壊れた候補の一掃（全候補実行疎通＋閲覧候補の分離）

- **優先度**: Critical / **見積**: 90 min / **前提**: `TR-01`
- **Authorised edits**: `src/triage.cpp`, `src/triage_manager.h`, `src/triage_manager.cpp`, `src/ipc_server.cpp`, `src/cli.cpp`, `tests/triage_smoke.cpp`

#### 変更 1: 閲覧専用候補 `investigate` / `show_holder` を新規カードの候補から除外（`src/triage.cpp`）
- `BuildJobFailureCard` (`src/triage.cpp:535`): `AddCandidate(candidates, "investigate", ...)` を削除。
  - `applyNextStepsRecommendation` (`L557, 563, 606, 615`): デフォルトを `"investigate"` から `""`（推奨なし・`confidence = "low"`）へ変更。`rationale` は `"Open the log and inspect the failure before choosing retry or fix."` にする。
- `resource_wait` (`src/triage.cpp:1145`): `AddCandidate(candidates, "show_holder", ...)` を削除（閲覧は TR-05 の独立ボタンで実行）。
- `BuildProcessTriageCandidates` (`src/triage.cpp:1463`): `AddCandidate(candidates, "investigate", ...)` を削除。

#### 変更 2: `bt_foreach_failure` の候補 ID とターゲット修正（`src/triage.cpp:1191-1200`）
```cpp
json candidates = json::array();
AddCandidate(candidates, "bt_retry", "Retry failed forEach items",
             ("Run bt retry --id " + g.btId + " --from " + g.parentKey + " (succeeded items are skipped).").c_str(), true);
AddCandidate(candidates, "bt_cancel", "Cancel BT", "Cancel the remaining behavior tree.", false);
fresh.push_back(BuildSimpleCard(
    key, "bt_foreach_failure",
    {{"btId", g.btId}, {"nodeId", g.parentKey}, {"node", g.parentKey},
     {"failedCount", static_cast<long long>(g.failedJobs.size())}},
    info, candidates, "bt_retry", "high",
    "Retry only failed items in forEach '" + g.parentKey + "' via bt retry.", in.now));
```

#### 変更 3: `routine_stale_failure` の `retry` 配線（`src/triage_manager.h`, `src/triage_manager.cpp`, `src/ipc_server.cpp`）
1. **`src/triage_manager.h:61`**（`SetRoutineAskHandler` の直下）に追加：
   ```cpp
   using RoutineRunHandler = std::function<std::string(const std::string& name, const std::string& cwd)>;
   void SetRoutineRunHandler(RoutineRunHandler handler) { routineRunHandler_ = std::move(handler); }
   ```
   プライベートメンバに `RoutineRunHandler routineRunHandler_;` を追加。
2. **`src/ipc_server.cpp`**:
   - `L5048` の `action == "routine_run"` の本体を `static std::string HandleRoutineRun(RoutineManager& routines, BtManager* btm, TaskQueueManager& tqm, const std::string& name, const std::string& cwd, const std::string& taskId, const std::string& originRaw)` のような関数に抽出する（または `IpcServer::HandleRoutineRun(...)` メソッド化）。
   - `L524` と `L543` の両コンストラクタで `SetRoutineAskHandler` の直下に配線：
     ```cpp
     triageManager_->SetRoutineRunHandler([this](const std::string& name, const std::string& cwd) {
         return HandleRoutineRun(name, cwd.empty() ? WideToUtf8(GetCurrentDirectoryWide()) : cwd, "", "");
     });
     ```
3. **`src/triage_manager.cpp:1234`**（`else if (candidateId == "retry" || candidateId == "retry_raise_timeout")` の冒頭）に分岐を追加：
   ```cpp
   const std::string routineName = GetString(target, "routine");
   if (candidateId == "retry" && !routineName.empty()) {
       if (!routineRunHandler_) return Error("routine run handler is unavailable").dump();
       const std::string resp = routineRunHandler_(routineName, GetString(params, "cwd"));
       if (!ResponseOk(resp, actionError)) return Error(actionError).dump();
       result = "Started routine " + routineName + ".";
   } else {
       // 既存の jobId ベース retry / retry_raise_timeout 処理
   ```

#### 変更 4: `retry_with_change` の本実装（`src/triage_manager.cpp` `DecideInternal`）
`else if (candidateId == "retry_with_change")` 分岐を追加する：

```cpp
} else if (candidateId == "retry_with_change") {
    const std::string jobId = GetString(target, "jobId");
    if (jobId.empty()) return Error("job target is missing").dump();
    TaskQueueJob snapshot;
    if (!tqm_.GetJobSnapshot(jobId, snapshot)) return Error("task queue job not found: " + jobId).dump();

    const std::string newEngine = GetString(params, "engine");
    const std::string newModel = GetString(params, "model");
    const std::string newCommand = GetString(params, "command");
    const std::string newInstructions = GetString(params, "instructions");
    if (newEngine.empty() && newModel.empty() && newCommand.empty() && newInstructions.empty()) {
        return Error("retry_with_change requires params.engine/model, params.command, or params.instructions").dump();
    }

    json patch = json::object();
    if (!newCommand.empty()) {
        patch["command"] = newCommand;
    } else if (!newEngine.empty() || !newModel.empty()) {
        // コマンド内の -Engine / -Model（または --model）を安全に差し替える
        // ※ 20261223-neon-review.md A-1 の RewriteCommandEngineModel が導入済みならそれを呼ぶ。
        //    未導入の場合はトークン単位置換ヘルパーで -Engine / -Model の値だけを置換し、
        //    置換不可なコマンド形式なら明示エラーを返す（部分文字列 ReplaceTextAll は使わない）。
        std::string updatedCmd;
        if (!RewriteTriageCommandEngineModel(snapshot.command, newEngine, newModel, updatedCmd)) {
            return Error("cannot rewrite engine/model in command; pass params.command explicitly").dump();
        }
        patch["command"] = updatedCmd;
        if (by == "human") {
            patch["approved_by"] = "human";
            patch["approval_reason"] = reason.empty() ? "triage retry_with_change" : reason;
        }
    }
    if (!newInstructions.empty()) {
        patch["instructions_text"] = newInstructions;
    }
    const std::string updResp = tqm_.TaskQueueUpdate(jobId, patch.dump(), TaskQueueCaller::Gui, actionError);
    if (!actionError.empty() || !ResponseOk(updResp, actionError)) return Error(actionError).dump();

    const std::string retryResp = tqm_.TaskQueueRetry(jobId, false, false, TaskQueueCaller::Gui, actionError);
    if (!actionError.empty() || !ResponseOk(retryResp, actionError)) return Error(actionError).dump();
    result = "Updated job " + jobId + " and retried.";
}
```

#### 変更 5: `recover_workspace` の配線（`src/triage_manager.cpp:1098` `Decide`）
```cpp
std::string TriageManager::Decide(const std::string& id, const std::string& candidateId,
                                 const std::string& reason, const json& params, const std::string& by) {
    if ((candidateId == "fix_spec" || candidateId == "recover_workspace") && by == "human") {
        return Handoff({id}, false);
    }
    return DecideInternal(id, candidateId, reason, params, by);
}
```
さらに `DecideInternal` 側でも `candidateId == "recover_workspace"` を `fix_spec` と同じ扱い（`Recorded recover_workspace for supervisor handling.`）にし、`unsupported candidate` が出ないようにする。

#### 変更 6: `redo` の変更指示反映（`src/triage_manager.cpp:1148-1216`）
- `const std::string extraInstructions = GetString(params, "instructions");` を取得。
- `cardNumber` あり（`CardRedo` 経路、`L1169`）:
  - `const std::string redoNote = !extraInstructions.empty() ? extraInstructions : reason;` を `CardRedo` へ渡す。
- 通常 `jobs` direction 経路（`L1185-1201`）:
  - `extraInstructions` が非空のとき、コピーした各 `job` について：
    ```cpp
    std::string baseInstr = GetString(GetObject(job, "instructions"), "text", GetString(job, "instructions_text"));
    if (!baseInstr.empty()) baseInstr += "\n\n";
    baseInstr += "## Rescue instructions\n" + extraInstructions;
    job["instructions_text"] = baseInstr;
    job.erase("instructions");
    ```
  - 救済完了の `result` 文字列に、指示を反映した旨を記載する。

#### 変更 7: CLI `triage decide` に新オプション追加（`src/cli.cpp:9827-9837`）
```cpp
else if (args[i] == "--engine" && i + 1 < args.size()) params["engine"] = args[++i];
else if (args[i] == "--model" && i + 1 < args.size()) params["model"] = args[++i];
else if (args[i] == "--command" && i + 1 < args.size()) params["command"] = args[++i];
else if (args[i] == "--instructions" && i + 1 < args.size()) params["instructions"] = args[++i];
```

#### テストコード方針（`tests/triage_smoke.cpp`）
1. **全候補網羅チェック**: 全 9 種別のダミーカードを生成し、各カードの `candidates` の各 ID を `TriageManager::Decide`（または `DecideInternal`）に渡したとき、戻り値の `error` が `"unsupported candidate"` や `"job target is missing"` を**一切含まない**ことをアサートする。
2. `bt_foreach_failure` が `bt_retry` / `bt_cancel` 候補と `target.nodeId` を持つことを確認。
3. `routine_stale_failure` にモック `RoutineRunHandler` をセットし、`Decide(id, "retry", ...)` でモックが呼ばれることを確認。
4. `retry_with_change` がパラメータ空でエラー、`-Engine`/`-Model` 指定でジョブのコマンドが書き換わり再実行されることを確認。
5. `redo` に `params = {"instructions": "use Release config"}` を渡したとき、作成された救済ジョブの instructions に `"use Release config"` が含まれることを確認。

---

### TR-03: トリアージ裏バグ修正（LogDigests・`process_failure` 誤送信・要約即時反映・翻訳補完）

- **優先度**: High / **見積**: 45 min / **前提**: `TR-02`
- **Authorised edits**: `src/triage.cpp`, `src/triage_manager.cpp`, `src/triage_text.cpp`, `tests/triage_smoke.cpp`

#### 変更 1: `BuildTriageCardLogDigests` 修正（`src/triage.cpp:1780-1804`）
```cpp
json BuildTriageCardLogDigests(const json& card) {
    json logDigests = json::object();
    std::unordered_set<std::string> seenLogPaths;
    auto tryAddPath = [&](const std::string& path) {
        if (path.empty() || logDigests.size() >= 3 || !seenLogPaths.insert(path).second) return;
        const std::string content = StripAnsiCodes(ReadFileUtf8Wide(Utf8ToWide(path)));
        if (content.size() > kDefaultOutputDigestBudget) {
            OutputDigestOptions opts;
            opts.budgetBytes = kDefaultOutputDigestBudget;
            opts.hintCommand = "hancho-cli logs --id <id> --lines A-B (file: " + path + ")";
            logDigests[path] = BuildOutputDigest(content, opts).text;
        }
    };
    const json info = Object(card, "info");
    for (const auto& item : Array(info, "cause")) {
        if (!item.is_object()) continue;
        const std::string key = String(item, "k", String(item, "type"));
        const json val = item.contains("v") ? item["v"] : item.value("value", json());
        if (key == "logFile" && val.is_string()) {
            tryAddPath(val.get<std::string>());
        } else if ((key == "evidence" || key == "lastOutput") && val.is_object()) {
            tryAddPath(String(val, "file"));
        } else if (key == "failedItems" && val.is_array()) {
            for (const auto& fi : val) if (fi.is_object()) tryAddPath(String(fi, "logFile"));
        }
    }
    for (const auto& item : Array(info, "environment")) {
        if (!item.is_object()) continue;
        if (String(item, "k") == "representativeLog" && item.contains("v") && item["v"].is_string()) {
            tryAddPath(item["v"].get<std::string>());
        }
    }
    return logDigests;
}
```

#### 変更 2: `TriageNeedsLlm` の順序バグ修正（`src/triage.cpp:1666-1695`）
`info.summary` 空チェックより**前**に、自動 LLM 相談の対象外種別を弾く：
```cpp
bool TriageNeedsLlm(const nlohmann::json& card, const std::string& mode,
                    const std::string& llmMode) {
    if (Lower(mode) == "auto") return true;
    if (Lower(llmMode) == "manual" || Lower(llmMode) == "always") return true;
    if (Lower(llmMode) != "uncertain") return false;
    // 単発プロセス失敗・見積もり乖離・リソース待ちは、uncertain モードでは自動で LLM に送らない。
    const std::string kind = String(card, "kind");
    if (kind == "process_failure" || kind == "timing_divergence" || kind == "resource_wait") {
        return false;
    }
    const json info = Object(card, "info");
    if (Array(info, "summary").empty()) return true;
    // 以下既存の確信度・タイムアウト・繰り返し判定
```

#### 変更 3: `PumpAdvice` 成功直後に `info.summary` へ即時昇格（`src/triage_manager.cpp:635-652`）
```cpp
if (ParseTriageAdvice(done.resultText, *found, parsedAdvice, adviceError)) {
    parsedAdvice["adviceId"] = done.run.adviceId;
    parsedAdvice["at"] = GetCurrentTimestampStr();
    const std::string adviceSummary = GetString(parsedAdvice, "summary");
    if (!adviceSummary.empty()) {
        if (!(*found).contains("info") || !(*found)["info"].is_object())
            (*found)["info"] = json::object();
        (*found)["info"]["summary"] = json::array({
            json{{"k", "summary"}, {"v", adviceSummary}, {"text", adviceSummary}}
        });
    }
    (*found)["advice"] = std::move(parsedAdvice);
    (*found)["adviceState"] = "done";
}
```

#### 変更 4: `src/triage_text.cpp` 翻訳漏れの一括追加
1. `TranslateToken("kind", ...)` (`L137-143`):
   - `direction_failure` → `"指示の失敗"` / `"Direction failure"` / `"Fallo de dirección"`
   - `bt_foreach_failure` → `"繰り返し処理の失敗"` / `"forEach failure"` / `"Fallo de forEach"`
   - `routine_stale_failure` → `"古いルーチンの失敗"` / `"Stale routine failure"` / `"Fallo de rutina desactualizada"`
2. `TriageCandidateLabel` (`L342-358`) / `TriageCandidateEffect` (`L360-377`):
   - `redo`: `"変更してやり直し"` / `"Rescue with changes"` / `"Rehacer con cambios"`
   - `retry_with_change`: `"設定・モデルを変えて再実行"` / `"Retry with changes"` / `"Reintentar con cambios"`
   - `recover_workspace`: `"既存作業フォルダで修復"` / `"Recover in existing workspace"` / `"Recuperar en el espacio actual"`
   - `update_routine`: `"ルーチン定義を更新"` / `"Update routine"` / `"Actualizar rutina"`
3. `TriageFormatRationale` (`L310-340`):
   - `directionTransientRetry`, `directionTimeoutProgressing`, `directionNeedsHuman`, `directionCheckCause`, `directionRetry`, `startupHang`, `permissionDenied`, `retryWithChange` の 3 言語文言を追加。
4. `InfoPrefix` (`L169-247`):
   - `directionKind`, `directionTitle`, `directionState`, `failedJobs`, `repeatedFailure`, `routineName`, `runId`, `inputDiff`, `failedNodes`, `representativeLog` を追加（既存の重複 `if (key == "eventSequence")` / `if (key == "escalationTimeoutSec")` も整理）。

#### テストコード方針（`tests/triage_smoke.cpp`）
- 8KB 超のダミーログファイルを指す `lastOutput` / `evidence` 付きカードで `BuildTriageAdvicePacket` を呼び、`"logDigests"` が出力に含まれることを確認。
- `TriageNeedsLlm(processCard, "semi", "uncertain") == false` を確認。
- `TriageLabel("ja", "kind", "direction_failure") == "指示の失敗"`, `TriageCandidateLabel("ja", "redo") == "変更してやり直し"` 等を確認。

---

### TR-04: GUI トリアージの `direction_failure` 完全対応＆`クリア`/ログボタン修正

- **優先度**: Critical / **見積**: 60 min / **前提**: `TR-01`, `TR-03`
- **Authorised edits**: `src/gui_dashboard.cpp`

#### 変更 1: `TriageCardMatchesFilter()` の `pendingTask` 修正（`src/gui_dashboard.cpp:24627-24629`）
```cpp
if (key == L"pendingTask")
    return state == "pending" &&
           (kind == "job_failure" || kind == "bt_escalation_failure" ||
            kind == "direction_failure" || kind == "bt_foreach_failure" ||
            kind == "lineage_repeated_failure" || kind == "routine_stale_failure");
```
※ Core 側の `TriageManager::List()`（`src/triage_manager.cpp:917`）の `pendingTask` 加算条件も `TR-01`/`TR-03` で同じ 6 種別に揃える（`timing_divergence` / `resource_wait` だけが `pendingOther`）。

#### 変更 2: `TriageKindLabel()` / `TriageRowKeyFor()` / `TriageTargetText()` 修正（`src/gui_dashboard.cpp:24059-24136`）
- `TriageKindLabel` (`L24059`):
  `if (kind == "bt_escalation_failure" || ...)` の列挙を廃止し、`job_failure` 以外は一律：
  ```cpp
  return Utf8ToWide(TriageLabel(TriageDisplayLanguage(), "kind", kind));
  ```
- `TriageRowKeyFor` (`L24075`):
  ```cpp
  if (kind == "direction_failure" || kind == "bt_foreach_failure" ||
      kind == "lineage_repeated_failure" || kind == "routine_stale_failure") {
      key = ListRowKey::TriageFailure;
      return true;
  }
  ```
- `TriageTargetText` (`L24124`):
  ```cpp
  if (card.value("kind", std::string()) == "direction_failure") {
      std::string title;
      const auto info = card.value("info", nlohmann::json::object());
      for (const auto& item : info.value("background", nlohmann::json::array())) {
          if (item.is_object() && item.value("k", std::string()) == "directionTitle" &&
              item.contains("v") && item["v"].is_string()) {
              title = item["v"].get<std::string>();
              break;
          }
      }
      const std::string dirId = target.value("directionId", std::string());
      const int failedCnt = target.value("failedCount", 0);
      std::string label = !title.empty() ? (title + " (" + dirId + ")") : dirId;
      if (failedCnt > 0) label += " [" + std::to_string(failedCnt) + " failed]";
      if (!label.empty()) return Utf8ToWide(label);
  }
  for (const char* key : {"directionId", "routine", "jobId", "processId", "btId", "nodeId", "name", "queue"}) { ... }
  ```

#### 変更 3: ログ解決ヘルパー `TriageResolveLogTarget()` と `btnLog` 修正（`src/gui_dashboard.cpp:24523, 25651-25665`）
```cpp
struct TriageLogTarget {
    std::string jobId;
    std::wstring filePath;
    bool valid() const { return !jobId.empty() || !filePath.empty(); }
};

static TriageLogTarget TriageResolveLogTarget(const nlohmann::json& card) {
    TriageLogTarget out;
    const auto target = card.value("target", nlohmann::json::object());
    out.jobId = target.value("jobId", std::string());
    if (out.jobId.empty() && target.contains("failedJobIds") && target["failedJobIds"].is_array() &&
        !target["failedJobIds"].empty() && target["failedJobIds"][0].is_string()) {
        out.jobId = target["failedJobIds"][0].get<std::string>();
    }
    const auto info = card.value("info", nlohmann::json::object());
    for (const auto& item : info.value("cause", nlohmann::json::array())) {
        if (!item.is_object()) continue;
        const std::string k = item.value("k", std::string());
        if (k == "logFile" && item.contains("v") && item["v"].is_string()) {
            out.filePath = Utf8ToWide(item["v"].get<std::string>());
            break;
        }
        if ((k == "evidence" || k == "lastOutput") && item.contains("v") && item["v"].is_object()) {
            const std::string f = item["v"].value("file", std::string());
            if (!f.empty()) { out.filePath = Utf8ToWide(f); break; }
        }
    }
    if (out.filePath.empty()) {
        for (const auto& item : info.value("environment", nlohmann::json::array())) {
            if (item.is_object() && item.value("k", std::string()) == "representativeLog" &&
                item.contains("v") && item["v"].is_string()) {
                out.filePath = Utf8ToWide(item["v"].get<std::string>());
                break;
            }
        }
    }
    return out;
}
```
- `TriageUpdateSelection` (`L24523`): `EnableWindow(ds->btnLog, has && TriageResolveLogTarget(ds->selectedCard).valid());`
- `id == 2912` (`L25651`): `TriageResolveLogTarget` の `jobId` があれば既存どおり `TaskQueueGetIpc` で最新ログを開き、見つからなければ `filePath` を `ShellExecuteW(hwnd, L"open", ...)` で開く（`jobId` があるのにファイルがなければ `ShowTaskQueueJobDetails`）。

#### 変更 4: `btnClear` が `pending` を隠さないよう修正（`src/gui_dashboard.cpp:25303, 25676`）
- ボタン名（`L25303`）: `Tr(L"🧹 完了を隠す", L"🧹 Hide finished", L"🧹 Ocultar terminados")`
- ハンドラ（`L25676`）:
  ```cpp
  if (id == 2917) {
      for (const auto& card : ds->rows) {
          if (card.value("state", std::string()) == "pending") continue;
          ds->dash->hiddenTriageCards.insert(card.value("id", std::string()));
      }
      while (ds->dash->hiddenTriageCards.size() > 500)
          ds->dash->hiddenTriageCards.erase(ds->dash->hiddenTriageCards.begin());
      SaveTriageHiddenCards(ds->dash);
      TriageReload(ds);
      return 0;
  }
  ```

---

### TR-05: GUI 追加入力 UI（`bt_resume`・`retry_with_change`・`redo`・保持ジョブ閲覧）

- **優先度**: High / **見積**: 75 min / **前提**: `TR-02`, `TR-04`
- **Authorised edits**: `src/gui_dashboard.cpp`

#### 変更 1: `TriageDlgState` に候補パラメータ用コントロールを追加（`src/gui_dashboard.cpp:23700` 付近）
```cpp
// 候補ごとの追加入力コントロール（選択中ラジオに応じて 1 つだけ表示）
HWND paramLabel = nullptr;          // 2932: "倍率" / "回答" / "変更先" / "修正指示"
HWND answerCombo = nullptr;         // 2933: bt_resume 用 CBS_DROPDOWN (選択＋自由入力)
HWND engineModelCombo = nullptr;    // 2934: retry_with_change 用 CBS_DROPDOWNLIST
HWND redoInstructions = nullptr;    // 2935: redo 用 EDIT (変更指示)
HWND btnShowHolder = nullptr;       // 2936: resource_wait 用「🔒 保持ジョブを見る」
std::vector<std::pair<std::string, std::string>> workerModelItems; // engineModelCombo の各行に対応
```

#### 変更 2: 候補選択時の動的切り替えヘルパー `TriageSyncParamControls(TriageDlgState* ds)`
1. 現在チェック中のラジオから `chosenCandidateId` を取得。
2. 全パラメータ系コントロール（`ds->multiplier`, `ds->answerCombo`, `ds->engineModelCombo`, `ds->redoInstructions`）を一旦 `SW_HIDE`。
3. `pending` が `true` のとき、`chosenCandidateId` に応じて 1 つだけ表示＆初期化：
   - `"retry_raise_timeout"`: `paramLabel = Tr(L"倍率", L"Scale", L"Escala")`, `ShowWindow(ds->multiplier, SW_SHOW)`
   - `"bt_resume"`: `paramLabel = Tr(L"回答*", L"Answer*", L"Respuesta*")`, `ds->answerCombo` に `info.background` 内の `options` 配列（なければ `approve`, `retry`, `stop`, `takeover` の定番候補）を詰めて `SW_SHOW`
   - `"retry_with_change"`: `paramLabel = Tr(L"変更先*", L"Model*", L"Modelo*")`, `llm::Load(llm::DefaultPath(), cfg, err)` → `llm::Usable(cfg, llm::kWorker)` を列挙して `engine + " / " + model` を `ds->engineModelCombo` と `ds->workerModelItems` へ投入して `SW_SHOW`
   - `"redo"`: `paramLabel = Tr(L"修正指示", L"Changes", L"Cambios")`, `ShowWindow(ds->redoInstructions, SW_SHOW)`
4. 理由ラベルの必須表示：
   - `chosenCandidateId == "ignore" || chosenCandidateId == "ack" || chosenCandidateId == "bt_resume"` なら `ds->reasonLabel` を `Tr(L"理由*", L"Reason*", L"Motivo*")`、それ以外は `Tr(L"理由", L"Reason", L"Motivo")`。
5. `btnShowHolder`:
   - `card.kind == "resource_wait"` かつ `info.environment.resourceHolder.holderId`（または `jobId`）が非空のときのみ `SW_SHOW` + `EnableWindow(TRUE)`。クリック時（`id == 2936`）に `ShowTaskQueueJobDetails(ds->dash, holderId, 0)` を呼ぶ。

#### 変更 3: レイアウト計算（`TriageLayout` `src/gui_dashboard.cpp:25055-25090`）
- `paramVisible`（上記 4 コントロールのいずれかが `IsWindowVisible`）が true のとき、`reasonY` の直上に高さ 24px（余白 4px）のパラメータ行を 1 行確保し、`paramLabel`（幅 64px）＋該当コントロール（残幅）を配置する。
- `candidateTop` の算出元を `paramVisible ? (paramY - 6 - candidateH) : (reasonY - 6 - candidateH)` にする。

#### 変更 4: 実行ハンドラ（`id == 2910` `src/gui_dashboard.cpp:25583-25615`）
- `candidateId == "bt_resume"`:
  - `GetWindowTextW(ds->answerCombo, ...)` を取得。空なら警告を出して `SetFocus(ds->answerCombo)` で中断。
  - `reason` が空でも警告して中断（`bt_resume` は rationale 必須）。
  - `params["answer"] = WideToUtf8(answerW);`
- `candidateId == "retry_with_change"`:
  - `CB_GETCURSEL` から `ds->workerModelItems[idx]` を取得。未選択なら警告して中断。
  - `params["engine"] = item.first; params["model"] = item.second;`
- `candidateId == "redo"`:
  - `GetWindowTextW(ds->redoInstructions, ...)` を取得し、非空なら `params["instructions"] = WideToUtf8(instrW);` を設定。

---

### TR-06: 「今あなたがすること」行動ガイド生成＆GUI/CLI 表示

- **優先度**: High / **見積**: 60 min / **前提**: `TR-04`
- **Authorised edits**: `src/triage_text.h`, `src/triage_text.cpp`, `src/gui_dashboard.cpp`, `src/cli.cpp`, `tests/triage_smoke.cpp`

#### 変更 1: `BuildTriageActionGuide` 実装（`src/triage_text.h`, `src/triage_text.cpp`）

`src/triage_text.h` に以下を宣言：
```cpp
struct TriageActionGuide {
    std::string bucket;        // "action_required" | "in_progress" | "auto_unreviewed" | "done"
    std::string statusBadge;   // 3言語の短い状態名
    std::string whatHappened;  // 何が起きたか（1行）
    std::string nextAction;    // 今あなたがすること（1〜2行）
};

TriageActionGuide BuildTriageActionGuide(const std::string& language, const nlohmann::json& card);
```

`src/triage_text.cpp` での決定論ルール：
1. **`bucket` の分類**（TR-07 の 4 タブと完全共有する単一判定関数にする）：
   - `state == "acted"` かつ `by` が `"hancho-auto"` / `"llm-auto"` かつ `decision.reviewed == false` → `"auto_unreviewed"`
   - `state == "pending"` かつ `handoff.state` が `"queued"` / `"running"` → `"in_progress"`
   - `lifecycle` が `"running"` / `"waiting_branch"` / `"waiting_next"` → `"in_progress"`
   - `state == "pending"`（未着手 / `manual.state == "working"` / `handoff` 失敗・未決定）または `lifecycle == "follow_up"` → `"action_required"`
   - それ以外（`done` / `ignored` / `resolved` / `acted`） → `"done"`
2. **`whatHappened` の生成**:
   - `info.summary[0]` があれば先頭 1 文（最大 140 文字）を使う。
   - なければ `kind` と `info.cause` から組み立てる（例: `direction_failure` → `"<title>: 失敗ジョブ <N> 件 (<failureClass>)"`、`job_failure` → `"<jobName>: <失敗分類> (<summary>)"`）。
3. **`nextAction` の生成**（3 言語 `Pick(lang, ja, en, es)`）：
   - `bucket == "in_progress"`:
     - `handoff` 稼働中: `"バッチ AI が修正と再実行を進めています。完了まで待つだけで構いません。"`
     - 再実行/後続待ち: `"再実行または後続ジョブの完了待ちです。今は操作不要です。"`
   - `bucket == "auto_unreviewed"`:
     - `"Hancho が自動で「" + candLabel + "」を実行しました（結果: " + outcomeLabel + "）。問題なければ「✓ 確認OK」を押してください。"`
   - `bucket == "done"`:
     - `"このカードの処理は完了しています。操作は不要です。"`
   - `bucket == "action_required"`:
     - `manual.state == "working"`: `"手動対応中です。手元のチャットで修正が終わったら、下の「再実行」または「対応不要で閉じる」を押してください。"`
     - `handoff.state == "done_undecided" || "failed"`: `"バッチ AI が自動解決を完了できませんでした。右ペインの Supervisor メモを確認し、処置を選んで実行してください。"`
     - 推奨候補あり（LLM 助言優先、なければ Hancho 推奨）: `"推奨は「" + recLabel + "」です。内容を確認して「▶ 実行」を押すか、別の処置を選んでください。"`
     - 推奨なし / `needsHuman`: `"自動判断できませんでした。ログを確認し、再実行・AI に修正を任せる・自分で直す・対応不要のいずれかを選んでください。"`

#### 変更 2: GUI のガイドバナー配置（`src/gui_dashboard.cpp`）
- `TriageDlgState` に `HWND guideBanner = nullptr;`（`ID = 2937`, `ES_MULTILINE | ES_READONLY | WS_BORDER` またはカスタム描画 `STATIC`）を追加。
- `TriageLayout`: `bulkTop + listWideH + 2` の位置に全幅（`w - pad * 2`）・高さ `68px` で `guideBanner` を配置し、その直下から左右ペイン（`lowerTop = guideBottom + 6`）を開始する。
- `TriageUpdateSelection`: `BuildTriageActionGuide(TriageDisplayLanguage(), ds->selectedCard)` を呼び、以下の 3 行をセットする（複数選択時は先頭に `[N 件選択中]` を付与）：
  ```text
  [要判断]  何が起きたか: <whatHappened>
  ▶ 今あなたがすること: <nextAction>
  ```

#### 変更 3: CLI `triage show` 先頭表示（`src/cli.cpp:5080`）
`Triage card ...` の直後に 2 行追加：
```cpp
const TriageActionGuide guide = BuildTriageActionGuide(language, card);
std::cout << (language == "ja" ? "状況: " : language == "es" ? "Qué pasó: " : "Summary: ")
          << guide.whatHappened << "\n"
          << (language == "ja" ? "今すること: " : language == "es" ? "Siguiente paso: " : "Next action: ")
          << guide.nextAction << "\n";
```

---

### TR-07: GUI トリアージの 4 タブ化・6 列化・重複ボタン統合

- **優先度**: High / **見積**: 90 min / **前提**: `TR-05`, `TR-06`
- **Authorised edits**: `src/gui_dashboard.cpp`

#### 変更 1: 14 チェックボックス＋8 タイル → 4 ステータスタイル＋種別コンボ（`src/gui_dashboard.cpp`）
- `kTriageFilterOptions`（14 個）と `ds->filterChecks` を削除し、代わりに以下を `TriageDlgState` に持つ：
  ```cpp
  // 0: action_required (要判断), 1: in_progress (進行中), 2: auto_unreviewed (自動・要確認), 3: done (完了)
  int activeBucket = 0;
  RECT bucketRects[4] = {};
  int bucketCounts[4] = {};
  HWND kindFilterCombo = nullptr; // 2938: 0=すべて, 1=タスク・指示, 2=プロセス, 3=その他
  ```
- 各カードのバケット判定は `TR-06` で追加した `BuildTriageActionGuide("", card).bucket`（または切り出した純粋関数 `TriageCardBucket(card)`）をそのまま使い、**バナー表示・タイル件数・一覧フィルタの 3 箇所が絶対にズレない設計**にする。
- 互換マッピング（`TriageApplyFilterParam(ds, filter)`）:
  - `L"pending"`, `L"pendingTask"`, `L"follow_up"`, `L""` → `activeBucket = 0`（`pendingTask` なら `kindFilterCombo = 1`）
  - `L"pendingProcess"` → `activeBucket = 0`, `kindFilterCombo = 2`
  - `L"handling"`, `L"running"`, `L"waiting"` → `activeBucket = 1`
  - `L"autoUnreviewed"` → `activeBucket = 2`
  - `L"done"`, `L"acted"`, `L"ignored"`, `L"resolved"`, `L"all"` → `activeBucket = 3`
- `WM_PAINT` の 4 タイル描画:
  - 幅 `(w - 2 * pad - 3 * tileGap) / 4`、高さ `58px`。
  - 選択中タイルは `g_theme.accent` の 2px 枠で強調。

#### 変更 2: 一覧テーブルを 11 列 → 6 列に整理（`src/gui_dashboard.cpp:25210-25235, 24755-24810`）
| 列 idx | 見出し（日本語 / 英語） | 内容 | 既定幅 |
|---|---|---|---|
| 0 | 状態 / Status | `TriageCardStatusLabel(card)` | 115 |
| 1 | 発生 / Created | `TriageTimeText(createdAt)` | 110 |
| 2 | 対象 / Target | `TriageTargetText(card)` | 220 |
| 3 | 何が起きたか / Summary | `BuildTriageActionGuide(...).whatHappened` | 340 |
| 4 | 推奨 / Recommendation | `TriageRecommendation(card)` | 180 |
| 5 | 対応状況 / Route & Outcome | `TriageRouteLabel(card)` + 必要時 `TriageOutcomeText` の 1 行要約 | 200 |

- `triage_sort` の読み込み時は `if (ds->sortColumn < -1 || ds->sortColumn >= 6) ds->sortColumn = -1;` で安全にマイグレーション。
- `CopyTriageListSelection` と `FitTriageColumns` も 6 列に合わせる（対象列は引き続き idx 2）。

#### 変更 3: 重複ボタンの統合とラベル明確化（`src/gui_dashboard.cpp:24472-24535, 25295-25345`）
- **ラジオ選択肢の重複排除**:
  - GUI のラジオ生成ループ（`L24486`）で `id == "fix_spec"` と `id == "ignore"` は重複ボタンと競合するため：
    - 方針 A（推奨）: `fix_spec` はラジオから除外し、独立ボタン `🛠 AI に修正＋再実行を任せる（バッチ）`（`ds->btnSupervisor`）に一本化（`card.recommendation.candidateId == "fix_spec"` のときはこのボタンラベルに `★ ` を付けて強調する）。
    - `ignore` / `ack` もラジオから除外し、独立ボタン `🚫 対応不要で閉じる`（`ds->btnIgnore`）に一本化する（実行ボタンと二重にならない）。
- **個別操作ボタンの最終構成（右ペイン下部、2 列 × 最大 3 行）**:
  1. `▶ 実行: <選択中の処置>`（`btnRun`）
  2. `🛠 AI に修正＋再実行を任せる（バッチ）`（`btnSupervisor`）
  3. `📋 対話用プロンプトをコピー（自分で直す）`（`btnManual`）
  4. `💡 AI に分析してもらう（読取専用）`（`btnAdvise` — 未相談/失敗時のみ有効）
  5. `📄 ログを開く`（`btnLog`）※ `resource_wait` 時は `🔒 保持ジョブを見る` も表示
  6. `🚫 対応不要で閉じる`（`btnIgnore`）または `autoUnreviewed` 時は `✓ 確認OK`（`btnAck`）
- **一覧全体ボタン（中央バー、最大 4 ボタン）**:
  1. `🛠 要判断をすべて AI に任せる（バッチ）`（`btnAllSupervisor`、`activeBucket == 0` 時有効）
  2. `✓ 自動処置をすべて確認OK`（`btnAckAll`、`activeBucket == 2` 時のみ表示）
  3. `✔ 表示中をすべて対応不要で閉じる`（`btnMarkAll`、`activeBucket == 0` 時のみ有効）
  4. `🔄 再読み込み`（`btnReload`）※「完了を隠す / 再表示」は `activeBucket == 3` のときのみ表示

---

### TR-08: トリアージ対象の整理＆正式仕様書・スキル・CLI/MCP 同期

- **優先度**: Medium / **見積**: 45 min / **前提**: `TR-01`〜`TR-07`
- **Authorised edits**: `src/triage.cpp`, `src/cli.cpp`, `src/mcp_server.cpp`, `src/gui_dashboard.cpp`, `doc/triage-spec.md`（新規）, `doc/mcp-tools.md`, `skills/hancho/reference/05-operations.md`, `skills/hancho/reference/05-operations-ja.md`

#### 変更 1: `triage_kinds` 既定値整理（`src/triage.cpp:1644` & `src/gui_dashboard.cpp:21529` 付近）
- `ApplyTriageKindSettings` (`src/triage.cpp:1644`):
  ```cpp
  if (it == kinds.end() || !it->is_boolean())
      return kind != "resource_wait" && kind != "timing_divergence";
  ```
- Settings ダイアログ（`IDC_SET_TRIAGE_KIND_BASE` の初期チェック読み込み）も同じ既定値（`timing_divergence` = false, `resource_wait` = false）に揃える。

#### 変更 2: 正式仕様書 `doc/triage-spec.md` の新設
以下の章構成で現行仕様を 1 本化する：
1. 目的と 4 状態モデル（要判断 / 進行中 / 自動・要確認 / 完了）
2. カード種別（`direction_failure` 主軸＋レガシー・補助種別と `triage_kinds` 既定値）
3. 再失敗時のリオープンと `decisionHistory`
4. 候補アクション一覧・必須パラメータ・安全ガード（自動処置の条件）
5. 人間・AI 分析（読取専用）・バッチ Supervisor・手動対話の役割分担
6. CLI / MCP / IPC リファレンス

#### 変更 3: CLI / MCP / スキル同期
- `src/cli.cpp`: `triage decide` のヘルプ文字列（テキストヘルプ＆JSON ヘルプ）に `--engine`, `--model`, `--command`, `--instructions` を追記。
- `src/mcp_server.cpp` & `doc/mcp-tools.md`: `triage_decide` の `inputSchema.properties` に `engine`, `model`, `command`, `instructions` を追加（`ipc_server.cpp` の `triage_decide` がトップレベル引数も `params` へ吸収できるようにする場合は `src/mcp_server.cpp` の IPC 転送部で `params` オブジェクトに詰めて送る）。
- `skills/hancho/reference/05-operations.md` / `05-operations-ja.md`: 4 状態・`direction_failure` リオープン・新オプション・ボタン名称を反映。

---

### TR-09: Release 一括ビルド・全自動テスト・GUI 手動確認

- **優先度**: High / **見積**: 30 min / **前提**: `TR-01`〜`TR-08`
- **Authorised edits**: 検証のみ（テスト失敗・MCP golden 差分がある場合のみ修正・更新）

#### 検証手順
1. **Release ビルド**:
   ```powershell
   cmake --build build --config Release --target Hancho hancho-cli triage_smoke taskqueue_smoke bt_ipc_smoke bt_integration_smoke
   ```
2. **自動テスト実行**:
   ```powershell
   .\build\Release\triage_smoke.exe
   .\build\Release\taskqueue_smoke.exe
   .\build\Release\bt_ipc_smoke.exe
   .\build\Release\bt_integration_smoke.exe
   ```
   - `TR-08` で MCP の `triage_decide` スキーマを更新した場合は、MCP リグレッションテストの `00-tools-list.json` golden 差分を確認・更新し、リグレッションスイート全 PASS を確認。
3. **GUI 手動確認チェックリスト**:
   - [ ] `direction_failure` 発生時、「要判断」タイルに件数が計上され、クリックで一覧表示され、「📄 ログを開く」でログが開く。
   - [ ] ビルド失敗（`nonzero_exit`）の direction が `semi` で勝手に自動リトライされず「要判断」に留まる。
   - [ ] 「そのまま再実行」→ 再失敗でカードが再び「要判断」に戻り、全ボタンが操作可能かつ `decisionHistory` が残る。
   - [ ] `bt_resume`（回答選択）・`retry_with_change`（モデル選択）・`redo`（修正指示入力）が GUI からエラーなく実行できる。
   - [ ] `resource_wait` カードで「🔒 保持ジョブを見る」から保持ジョブ詳細が開ける。
   - [ ] 「📋 対話用プロンプトをコピー」後にガイドバナーが手順を示し、修正後に「再実行」または「対応不要で閉じる」で完了できる。
   - [ ] 4 タブ・6 列・ガイドバナーが最小サイズ（900×600）・ダーク/ライトテーマ・日本語/英語/スペイン語で崩れない。
