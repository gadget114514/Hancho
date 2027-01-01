# taskgraph ノードの設計（task_66）

## 目的

タスクカード同士の依存関係を、本文ではなく BT ノードとして保存する。
依存関係は core 再起動後も残り、BT の一部として実行される。

## 基本仕様

- BT の新しいノード型 `taskgraph`。
- 中身は `tasks` の配列（task id の集合）と、各 task が依存する先（`after`）。
- 依存は `after` で表す。依存先が `succeeded` になってから、その task を開始する。
- 1 つでも `failed` / `cancelled` になると代表は実行できないので、新しい task を始めず、taskgraph をすぐ失敗にする。すでに動いている task は止めない。
- **代表タスク（goal）**: taskgraph の最後に実行されるゴール的なタスク。
  - 省略時は、依存グラフの sink（他から依存されていない task）を代表とする。
  - sink が複数ある場合は `goal` を必須にする。
- **ノードの成否は代表タスクの成否で決まる。**
  - 代表が `succeeded` なら taskgraph は成功。
  - 代表が `failed` / `cancelled` / `blocked` なら taskgraph は失敗。
  - 代表が未完了なら taskgraph は実行中。

## 保存形式（案）

BT の既存の保存先 `behaviortrees/<btId>.json` の、ノード定義に含める。

```json
{
  "type": "taskgraph",
  "goal": "task_70",
  "tasks": [
    {"taskId": "task_66"},
    {"taskId": "task_67", "after": ["task_66"]},
    {"taskId": "task_68", "after": ["task_67"]},
    {"taskId": "task_70", "after": ["task_68", "task_69"]}
  ]
}
```

- 依存は `after` として taskgraph の中に保存する。カードの本文（intent）には書かない。
- 再起動後も、BT の state と一緒に依存関係が残ることを確認する（task_68）。

## 検証（parse / validate）

- 未知の task id は、core の `bt_validate` / `bt_start` でエラーにする（parse は task の一覧を知らないため）。
- 依存に循環があれば、エラーにする。
- `goal` が `tasks` に無い、または sink が複数で `goal` が無い場合は、エラーにする。
- `after` が自分自身を指す場合は、循環としてエラーにする。

## 実行（exec）

- 既存の `task` ノードと同じ経路で、タスクを開始・待機する。
- taskgraph は、依存が満たされた task を同時に開始する（同時実行数は既存のキューとエンジンの上限に従う）。
- 開始後に task や依存関係を変更することはできない。
- カードのない task は `mode: "wait"` を付けて、閉じられるのを待つ。
- 代表タスクの結果を、taskgraph の state（`succeeded` / `failed`）に反映する。

## 既存コードとの接点

- `src/behavior_tree_parse.cpp` の `t == "task"` と同じ位置に、`t == "taskgraph"` を追加する。
- `src/behavior_tree_exec.cpp` の task 開始処理を、taskgraph から呼び出せるようにする。
- `src/behavior_tree_runtime.cpp` の `CollectTaskWaits` は、taskgraph の子 task も待機対象に含める。

## 決定事項

- `task` ノードは残す。taskgraph は `task` を置き換えず、別ノードとして追加する。
- 代表タスクが blocked になった場合、taskgraph は failed とする。
- 同じ task を複数の taskgraph で使うことは禁止する。validate でエラーにする。

## 完了条件（task_66）

- 上の決定事項を反映した、実装（task_67）が参照できる粒度の仕様になっている。（この文書で満たした）
