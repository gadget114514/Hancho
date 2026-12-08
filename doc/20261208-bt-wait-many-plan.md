# 複数の BT をまとめて待つ（bt_wait_many）設計案

- 日付: 2026-12-08
- 対象ブランチ: `main`（0.11 系）。新機能なので `stable` には入れない。
- 背景: FreeHand に manager LLM の役をさせるには、自分で投げた BT の完了・失敗・escalate を取りこぼさずに待ち続ける必要がある（`doc/20261206-freehand-supervisor.md` の S-01）。今の `bt_wait` は BT を 1 本しか受け取らないので、N 本を見張ると待ちの呼び出しが N 本並ぶ。

## 1. 現状

### 1.1 API
- IPC の `bt_wait`（`src/ipc_server.cpp:4451`）、MCP の `bt_wait`（`src/mcp_server.cpp:1360`）、CLI の `hancho-cli bt wait` は、どれも `id` を 1 つだけ受け取る。
- 返るのは次のどれか。
  - 終了: `succeeded` / `failed` / `cancelled` になった。
  - 待機: `waitingForLlm` / `waitingForUser` / `paused` で、`version != sinceVersion`。
  - タイムアウト: 返す内容を小さくして `timedOut: true` を付ける。

### 1.2 実装（`BtManager::Wait`、`src/bt_manager_api.cpp:788`）
- BT すべてで共有する `mutex_` と `waitCv_` を 1 組ずつ使う。
- `waitCv_.wait_for(lock, 100ms)` でループし、起きるたびに対象の BT の状態と版を見直す。`notify_all` は `bt_manager.cpp:178`、`:659`、`bt_manager_api.cpp:558` にある。
- 条件変数は BT ごとに分かれていないので、**1 回の待ちで複数の BT を見ることは今の仕組みのままできる**。足りないのは API の入口と、返す内容の形だけ。

### 1.3 待ちの数がスレッドの数になる
| 層 | 1 回の待ちが持つもの |
|---|---|
| Hancho IPC サーバー | 接続ごとに detach したスレッド 1 本と、名前付きパイプの instance 1 つ（`ipc_server.cpp:618`） |
| MCP サーバー | `PendingLongCalls` が立てるスレッド 1 本。IPC を 2 秒ずつ区切って呼び直す（`mcp_server.cpp:323`） |
| 呼び出し側（FreeHand など） | ツール呼び出しかプロセス 1 つ |

BT が N 本あれば、どの層でも待ちが N 本並ぶ。さらに Hancho 側では、どの待ちも 100ms ごとに `mutex_` を取って起き直す。

## 2. 目標
- BT を何本見張っても、待ちは 1 本で済むようにする。
- 返ってきた内容だけで、次に何をすればよいか分かるようにする。どの BT が、何の理由で返ったのかを含める。
- 見落としを出さない。2 本が同時に変わっても、1 回の返りで両方を返すか、次の呼び出しですぐ返る。
- 今の `bt_wait {id}` はそのまま残し、互換を保つ。

## 3. API 案

### 3.1 新しいアクション `bt_wait_many`
`bt_wait` に配列を混ぜると返す形があいまいになるので、別のアクションにする。

リクエスト:
```json
{
  "action": "bt_wait_many",
  "ids": ["bt_a", "bt_b"],          // 省略すると、呼び出した時点で生きている BT すべて
  "taskqueue": "q1",                // 省略可。ids の代わりにキューで絞る
  "since": {"bt_a": 12, "bt_b": 3}, // BT ごとに、呼び出し側が最後に見た version
  "timeoutMs": 600000,
  "compact": true                   // 既定は true（複数の BT を返すので軽くする）
}
```

返り値:
```json
{
  "ok": true,
  "timedOut": false,
  "ready": [
    {"id": "bt_b", "reason": "waitingForLlm", "state": "waitingForLlm",
     "version": 4, "eventSeq": 31, "escalation": { ... }}
  ],
  "others": [
    {"id": "bt_a", "state": "running", "version": 12}
  ],
  "missing": []
}
```

- `reason` は `succeeded` / `failed` / `cancelled` / `waitingForLlm` / `waitingForUser` / `paused` のどれか。
- `ready` には、返る時点で条件を満たしている BT を**すべて**入れる。最初の 1 本だけにはしない。
- `ready` の各要素は、今の `bt_wait` の `compact` 応答と同じ形にする。escalation の packet と `changes` も含める。
- `others` は id・state・version だけにする。呼び出し側が次の `since` を作るのに使う。
- `missing` には、見つからない id を入れる。1 本でも見つからなかったら全体を失敗にする、とはしない。BT の削除と待ちが行き違うことがあるため。

### 3.2 返る条件
今の `bt_wait` と同じ判定を、BT ごとに行う。
- 終了状態になっていれば、`since` の値にかかわらず ready にする。
  - ただし、呼び出し側が `since` にその BT の終了後の version を渡したときは除く。すでに見た終わりで何度も返らないようにするため。
  - これは今の `bt_wait` と違う点で、そちらは終了状態なら毎回すぐ返る。1 本だけ待つなら問題ないが、複数を待つと終わった 1 本のせいで残りが待てなくなる。
- 待機状態で `version != since[id]` なら ready にする。

### 3.3 MCP と CLI
- MCP: ツール `bt_wait_many` を足す。`PendingLongCalls` の Poll モードをそのまま使えるので、スレッドは呼び出し 1 回につき 1 本で済む。
- CLI: `hancho-cli bt wait --all [--taskqueue q] [--ids a,b]` を足す。`since` は CLI の中で持ち回る。`--follow` を付けると、返るたびに 1 行 JSON を出して待ちを続ける。FreeHand の supervise ループは、これを 1 本立てるだけで済む。

## 4. 実装案

### 4.1 BtManager
```cpp
std::string BtManager::WaitMany(const std::vector<std::string>& ids,
                                const std::string& taskqueue,
                                const std::map<std::string, uint64_t>& since,
                                int timeoutMs, bool compact);
```
- 今の `Wait` のループと同じ形で、`mutex_` を取ったまま対象の BT をすべて見る。
- `ids` が空なら、ループに入る前に「その時点で生きている BT」を確定させる。すでに終わっている BT は除く。ただし `since` に終わる前の version で入っている BT は、その終わりをまだ伝えていないので含める（`--follow` で、待ちの合間に終わった BT を取りこぼさないため）。ループ中に増えた BT は今回は対象にしない。次の呼び出しで `others` に出る。
- 判定の部分は `IsReadyLocked(tree, sinceVersion)` として切り出し、`Wait` と `WaitMany` で共有する。
- 応答 1 件分を作る部分も、`Wait` の後半から関数に切り出して共有する。

### 4.2 100ms のポーリングをやめる（任意。別のコミットにする）
- 今は待ちごとに 100ms ごとに起きる。`bt_wait_many` で待ちが 1 本になれば負担は小さいので、最初は今のままでよい。
- 後でやるなら、BT の状態や版が変わる箇所すべてで `waitCv_.notify_all()` を呼ぶようにそろえる。そのうえで `wait_for` を、タイムアウトまでの残り時間いっぱい待つ形に変える。その前に、notify の抜けがないかを洗い出す必要がある。

### 4.3 IPC
- `ipc_server.cpp` に `bt_wait_many` の分岐を足す。`ids` は配列で受け取り、カンマ区切りの文字列も受け付ける。
- 接続ごとにスレッドを持つ作りは変えない。待ちが 1 本になれば問題にならない。

## 5. 呼び出し側の使い方（FreeHand supervise）
```
since = {}
loop:
  r = bt_wait_many {taskqueue: q, since, timeoutMs: 600000, compact: true}
  for b in r.ready:   # 1 ターンにまとめて LLM に渡す
     escalation → bt_resume / 終了 → 結果の確認 / failed → bt_retry か報告
  since = r.ready と r.others の version を使って更新する
  見張る BT がなくなったら終了
```

## 6. テスト
- `tests/bt_integration_smoke*.cpp` に次を足す。
  - 2 本の BT を同時に escalate させ、1 回の `WaitMany` で両方が `ready` に入ること。
  - 終了した BT を `since` に入れたまま待ち、ほかの BT の変化で返ること。
  - タイムアウトしたとき、返す内容が小さいこと。
  - 存在しない id が `missing` に入ること。
- `tests/bt_ipc_smoke.cpp` には、IPC 経由で同じことを試すテストを足す。
- regression のシナリオに `bt.wait_many` を足し、golden を cli / core / mcp-* の各層で作る。

## 7. 決めること
1. 新しいアクションにするか、`bt_wait` に `ids` を足すか。案は新しいアクション（3.1）。
2. 3.2 の「すでに見た終了状態では返らない」の挙動を、既存の `bt_wait` にも入れるか。案は、互換のため入れない。
3. `ids` を省略したときの対象: **生きている BT すべて**に決定（2026-12-08）。タスク単位で絞りたいときは `ids` か `taskqueue` を渡す。
