## 用語ミニ辞典

- **job**: 1コマンドの仕事。`id` / `command` / `summary` / `timeoutSec` が必須
- **direction / card**: キューへの 1 回の登録（BT 1 本、または `taskqueue add` 1 回分）。一覧の仮想行は `direction:<id>`。タスクカードは実行前の `planned` な direction として task 内に保存する
- **exec / agent（BT ノードの型）**: `exec` はコマンドを自分で書くノード、`agent` は `engine` + `model` で LLM を起動するノード（0.9.x の別名: `job` / `worker`）
- **agent / agent list**: `engine` + `model` の組。`llm list --list agent` が承認済み一覧（別名: `worker`）
- **peer / host（Chat）**: `peer` はメッセージの相手、`host` は LAN 上の Hancho（`chat hosts`）
- **taskqueue**: ジョブを順番・依存つきで並べたキュー
- **behavior tree (BT)**: 「前の結果で次を変える」流れを1つの JSON で書いたもの
- **escalate**: BT の途中で supervisor に判断を求める唯一のポイント
- **triage**: 失敗した direction（トリアージのカード）を 1 枚にして、原因・候補・推奨を出す仕組み
- **engine**: agent LLM の起動方法（`claude` / `opencode` / `codex` / `agy`、`engines.json` で追加可能）
- **data-dir**: ログ・状態・キュー・設定の置き場所。プロジェクトごとに1つ決めて固定する

## はじめての5分（これだけ覚えれば使える）

```powershell
hancho-cli.exe --version
hancho-cli.exe help --json      # 迷ったらまずこれ。全コマンドと使い方が JSON で出る
```

### 1. 1コマンドを任せて、終わるまで待つ

```powershell
hancho-cli.exe start --name build --cwd D:\work\proj --close-stdin --timeout 3600 `
  --wait --wait-ms 0 --json --cmd "cmake --build build --config Release"
hancho-cli.exe logs --id 1 --tail 80
```

### 2. 別の LLM に1件任せ、結果だけ受け取る（MCP）

```json
{
  "name": "run_worker",
  "arguments": {
    "cmd": "opencode run --format json --model <provider/model> \"テスト失敗を要約して\"",
    "name": "summarize-failures",
    "cwd": "D:/work/proj",
    "timeout_sec": 1800
  }
}
```

worker の生ログは `stream_file` に残り、supervisor には `result` だけが返る。

### 3. 順番のある仕事はキューにまとめる

`jobs.json`:

```json
{
  "taskqueue": "main",
  "concurrency": 1,
  "jobs": [
    { "id": "build", "command": "cmake --build build --config Release",
      "summary": "Build Release binaries", "timeoutSec": 3600,
      "success": { "filesNewer": ["build/Release/app.exe"] } },
    { "id": "test", "command": "ctest --test-dir build -C Release --output-on-failure",
      "summary": "Run the test suite", "timeoutSec": 1800,
      "dependsOn": ["build"] }
  ]
}
```

```powershell
hancho-cli.exe taskqueue add --file jobs.json --taskqueue main
hancho-cli.exe taskqueue wait main --since 0 --timeout-ms 300000
hancho-cli.exe taskqueue list main --json
```

### 4. 結果によって次を変える仕事は BT

build 失敗 → 修正 → 再ビルド、test 失敗 → 修正 → 再テスト、のような流れ。全計画を1回で渡し、Hancho が回すので、supervisor は毎ステップ起きなくてよい。

```powershell
hancho-cli.exe bt validate --file plan.json
hancho-cli.exe bt start --file plan.json
hancho-cli.exe bt wait --id <btid> --timeout-ms 600000
```

実行せずに指示だけを準備するには、開いているタスクに単体 BT を登録する: `hancho-cli.exe bt register --file plan.json --task <taskId>`（MCP は `bt_register` の `bt` または `file` と `task`）。タスクに planned の指示が作られ、ジョブは作られない。あとで同じ定義で `bt start` すると同じ指示を再利用する。

### 5. 夜間に終わったらサスペンド / シャットダウン

```powershell
hancho-cli.exe power suspend  --after-job final-build --delay-sec 30   # スリープ
hancho-cli.exe power shutdown --after-job final-build --delay-sec 30   # 電源オフ
hancho-cli.exe power status
```

ジョブ登録時に `"suspendWhenDone": true` / `"shutdownWhenDone": true`（`suspendDelaySec` / `shutdownDelaySec`）を付けてもよい。両方 armed のときは shutdown が優先。
