# gate と終了判定のコスト削減案（2026-12-25）

状態: 提案（未実装）

## 1. 方針

判定は次の 3 段にし、上の段で決まれば下の段は呼ばない。

1. **機械判定**: 終了コード、テスト結果、エラーの種類で決める。LLM は使わない。
2. **安い LLM**: 失敗の切り分けと、カードの終了判定をする。
3. **呼び出し元の supervisor**: 安い LLM が「判断できない」と答えたときだけ、カードを投入した supervisor のセッションに判断を求める。Hancho が Opus を新しく起動することはしない。

## 2. 現状

今の `gate` は、全カードの終了判定ではない。`card` テンプレート（`src/bt_templates.h` の `kCardTemplate`）の `catch.otherwise` にあり、**impl / build / test が失敗し、handler で救えなかったときだけ**動く。

- 成功したカードは、build と test の終了コードだけで完了になる。「完了条件」を満たしたかは、カード単位では誰も確認していない。
- task_26 以降の 51 ツリーのうち、gate が動いたのは 23。
- その 51 ツリーの gate は、すべて代理回答が `claude/opus`。`consult` リストの登録も `claude/opus` だけ。

### 記録に残る gate 回答 32 件の内訳（task_26〜36）

分類は、各回答の理由文を読んで行った。

| 失敗の原因 | 件数 | 必要だった判断 |
|---|---|---|
| 決定的なコンパイルエラー | 14 | エラーを impl に渡して直させる。Opus は不要 |
| 並列ビルドの衝突（`build-verify` の共有） | 8 | 直列化して再ビルドする。LLM は不要 |
| テストの失敗 | 8 | 自分のカードの問題か、以前からの失敗かの切り分け |
| 使えるエンジンがなく、impl が未実行 | 2 | エンジンの復旧を待つ。LLM は不要 |

回答は `stop` 22、`takeover` 7、`continue` 3。

### 無駄が出ている理由

- **肝心のログが渡っていない。** `include.logs` は `impl` だけで、失敗した build / test のログが入らない。`bt.failedLogTail` は末尾 8 行なので、終了バナーしか写らない例がある（TEST-01 の gate 1）。このため Opus が自分でログを探している。
- **エラーが impl に戻らない。** 再実行の指示文は初回と同じで、worker は「適用済み」と答えて何も変えない（PF-13、TEST-01 など）。その結果、同じエラーで 2 回目の gate が動く。
- **テストのログを `rate_limited` と誤分類する。** テスト名に含まれる語に反応し、600 秒待って再試行する（CL-02、CL-03、CL-05）。`src/taskqueue.cpp:1763` のログ文言の照合は、worker 以外のジョブにも適用される。

## 3. 機械判定で決める条件

上から順に見る。

| 条件 | 処理 |
|---|---|
| build / test が終了コード 0 | 成功。4.2 の終了判定へ進む |
| impl が `noUsableEngine` | gate を呼ばず、エンジンの復旧を待って再実行 |
| ログのエラーが C1083 `Permission denied`、または `.obj` / `.lib` を開けない LNK1104 / LNK1181 だけ | ビルドのロックを取って 1 回だけ再ビルド |
| コンパイルエラー（C2xxx など）で、初回 | エラー行を impl の指示に足して 1 回だけ再実行 |
| 前回と同じエラーで、対象ファイルも変わっていない | `stop`。gate を再度呼ばない |
| 上記以外 | 4.1 の安い LLM へ |

衝突は再ビルドより予防を優先する。build ノードに `resources.write` のロックを付ける。`build-verify` を共有したまま並列実行しない。

「他のファイルのエラー」だけを理由に成功扱いにはしない。ビルドが通っていないカードは未検証のままだからである。

## 4. 安い LLM に任せる判定

### 4.1 失敗の切り分け（`gate_triage`）

`otherwise` を、安い LLM の `gate_triage` と、呼び出し元の supervisor が答える `gate` を並べた `sequence` にする。

```json
"otherwise": {
  "type": "sequence",
  "id": "gate_chain",
  "children": [
    { "type": "escalate", "id": "gate_triage", "responder": "llm",
      "expect": ["stop", "needs_supervisor"],
      "include": { "logs": ["build", "test"], "logLines": 100 },
      "fallback": { "afterSec": 5, "list": "consult" } },
    { "type": "escalate", "id": "gate", "responder": "supervisor",
      "expect": ["continue", "stop", "takeover"],
      "include": { "logs": ["build", "test"], "logLines": 100 } }
  ]
}
```

（`question`、`guidance`、`timeoutSec` は省略した。`"responder": "supervisor"` は新しく足す値で、4.6 で説明する。）

- `stop` はノードを失敗にするので、`sequence` もそこで止まり、supervisor は呼ばれない。
- `needs_supervisor` は成功扱いなので、次の `gate` に進む。
- **安い LLM には `continue` を許さない。** 今の実装では `continue` も `takeover` もノードを成功にし、カードが成功して依存カードが動き出す。`takeover` は `expect` になくても受け付けられるが、この構成では次の `gate` に進むだけで済む。
- `gate_triage` の候補がすべて答えられないときは、`needs_supervisor` と同じ扱いにする。

### 4.2 終了判定（`accept`）

test の後に、読み取り専用の `agent` ノードを足す。

- **入力:** カードの「完了条件」、このカードの差分、build / test の要約。
- **出力:** `outputSchema` で `verdict`（`pass` / `fail` / `unsure`）と、完了条件ごとの根拠（ファイルと行、またはテスト名）。
- `pass`: カードを成功にする。
- `fail`: 不足点を impl に渡して 1 回だけ直させる。それでも `fail` なら `stop`。
- `unsure`: supervisor の `gate` へ進む。

守ること:

- **機械判定を覆せない。** build / test が失敗したカードを `pass` にはできない。
- **実装したモデルとは別のモデルを使う。** 自己採点を避けるため。
- 根拠のない `pass` は `unsure` として扱う。

`task close` の前の確認も、各カードの `verdict` を集めて安い LLM が行い、`fail` / `unsure` があるときだけ supervisor が見る。

### 4.3 モデル

| impl | 判定役の候補 |
|---|---|
| `opencode-go/deepseek-v4.1-flash-fast` | `agy` の `gemini-4-hydrogen-medium` |
| `agy` の `gemini-4-hydrogen-medium` | `opencode-go/deepseek-v4.1-flash-fast` |

### 4.4 設定場所

新しい設定は作らず、既存の設定ダイアログの 3 つのリストを役割として使う。

| リスト | 役割 | 登録するもの | 今の登録 |
|---|---|---|---|
| `agent` | 実装 | 実装用モデル | gemini、hy4、deepseek |
| `consult` | `gate_triage` と `accept` | 安い LLM | `claude/opus` |
| `supervisor` | `gate` には使わない。呼び出し元のセッションが答える | 変更不要 | なし |

テンプレートとタスクはモデル名を書かず、`"list": "consult"` で参照する。費用に効く設定は `consult` だけになる。

必要な変更:

- 今のタスクは `cardDefaults.escalateFallback` に `claude/opus` を直接書いており、リストより優先される。`{"afterSec": 5, "list": "consult"}` に変える。
- `gate` には代理 LLM を付けない。今はタスクの `escalateFallback` が、`fallback` のない `escalate` すべてに自動で付く（`BtApplyEscalateFallback`）ので、`"responder": "supervisor"` のノードは対象から外す。
- `accept` は `agent` ノードなので、`consult` リストから選ぶ処理を足す。実装に使ったモデルは候補から外す。

### 4.5 設定の効果を画面で分かるようにする

今のダイアログは `agent` / `consult` / `supervisor` という名前だけで、何に使われ、費用にどう効くかを示していない。使用量の記録にも役割の項目がない。次の 3 つを足す。

1. **役割の説明:** 選んだリストの下に表示する。
   - `agent`: 「カードの実装をします。」
   - `consult`: 「失敗の切り分けと終了判定をします。呼ばれる回数が多いので、安いモデルを勧めます。」
   - `supervisor`: 「カードの判断には使いません。consult が判断できないときは、カードを投入したセッションに確認します。」
2. **実際に使われるモデル:** タスクが `escalateFallback` でモデルを直接指定しているときは、「このリストは使われません（task_36 は claude/opus を直接指定）」と警告する。
3. **役割別の使用量:** 使用量の記録に `role`（`agent` / `consult` / `supervisor`）と、分かる場合はカード ID を足す。`usage stats --group-by role` とダイアログに、直近 7 日の回数、トークン数、1 回あたりの平均を出す。

料金が不明なモデルは、$0 ではなく「料金不明」と表示する。安くなったかどうかは、`consult` の使用量をカード 1 枚あたりで比べて判断する。呼び出し元のセッションの使用量は Hancho には見えないので、supervisor を呼んだ回数を並べて表示する。

### 4.6 呼び出し元の supervisor を呼ぶ仕組み

`gate` は `waitForLLM(SV)` で待ち、呼び出し元が `bt resume` で答える。待機と回答の仕組みはすでにある。足りないのは次の 4 点。

1. **代理 LLM を起動しない指定:** `"responder": "supervisor"` を足す。代理 LLM も既定の代理回答も使わず、期限切れで自動的に `stop` にもしない。
2. **自動実行カードも待たせる:** 自動実行のカードには `bt.unattended = "1"` が付き（`src/bt_manager_api.cpp:1447`）、supervisor 待ちにならずに失敗する。`"responder": "supervisor"` のノードでは、失敗させずに待つ。依存カードはその間進まない。
3. **必要なときだけ起こす:** `bt wait --all` に、supervisor の判断が必要になったときと、全ツリーが終わったときだけ返す指定（例: `--for supervisor`）を足す。今は個々のツリーの完了などでも返るので、そのたびに supervisor の履歴が読み直される。
4. **呼び出し元だけに届ける:** カードには投入元のセッション ID（`origin.session` / `origin.host_session`）が記録されている。待つ側の ID と照合し、自分が投入したカードだけを返す。

動き:

1. supervisor はカードを投入し、`bt wait --all --for supervisor` をバックグラウンドで動かしてターンを終える。
2. `gate` に進むと、このコマンドが判断パケットを出して終了する。Claude Code はバックグラウンドのコマンドの終了でセッションを再開する。
3. supervisor は `bt resume` で答え、もう一度待つ。

Hancho から外部のセッションへ直接話しかけるのではなく、**セッション側が待ち、Hancho がその待ちを解く**形になる。ポーリングではなく、待機中はトークンを使わない。バックグラウンドの終了で再開しない CLI では、フォアグラウンドで待つ必要がある。

呼び出し元のセッションが閉じていたら、カードは待ったままにし、ダッシュボードに「supervisor の判断待ち」と出す。次に開いたセッションが `status --brief` で見つけて答える。Opus の自動起動はしない。

費用は、呼び出し元の履歴の長さで決まる。履歴が 20 万トークンなら、キャッシュが有効なうちは 1 ターン約 2 万、切れていれば最初のターンで約 25 万（重み付き換算）。そのため、判断パケットだけで答えられるようにし、近い時刻の判断はまとめて返す。

## 5. 呼び出し元の supervisor を呼ぶ条件

- 安い LLM が `needs_supervisor` または `unsure` と答えた。
- テストが失敗し、以前からの失敗としてカードを通すかどうかを決める必要がある（`continue` の判断）。
- カードに `"gate": "supervisor"` を指定した。対象は、データ消失、セキュリティ、並行処理、リリースに関わるカード。

## 6. 見込み

過去の 32 件に当てはめた机上の計算で、実測ではない。

- 衝突 8 件とエンジンなし 2 件は、機械判定で済む。
- コンパイルエラー 14 件は、impl への差し戻しか安い LLM で済む。
- 残るのは、テスト失敗の最大 8 件。Hancho が起動する Opus の gate は 32 回から 0 回になり、代わりに呼び出し元への確認が最大 8 回になる。
- Opus の gate は 1 回あたり重み付き換算で約 11 万トークンなので、なくなる分は約 350 万（入力 1、キャッシュ書込 1.25、キャッシュ読込 0.1、出力 5 で換算）。呼び出し元への確認 8 回分は、キャッシュが有効で 1 回 2〜3 ターンなら合計 30〜50 万だが、毎回切れていれば 200 万を超える。
- 一方、`accept` を全カードで動かす分、安い LLM の消費は増える。

安い LLM が `needs_supervisor` を多く返せば、削減幅は小さくなる。

## 7. 進め方

| 段階 | 内容 | 変更箇所 |
|---|---|---|
| 1 | gate に build / test のログを渡す。ビルドを直列化する | テンプレート、運用 |
| 2 | `rate_limited` のログ照合を worker ジョブに限る。衝突と `noUsableEngine` を機械処理する | `src/taskqueue.cpp`、BT |
| 3 | エラーを impl の再実行に渡す。同じエラーなら止める | BT |
| 4a | 呼び出し元の supervisor を呼ぶ仕組みを足す（4.6） | BT、`src/bt_manager_api.cpp`、`src/cli.cpp`、MCP |
| 4b | `gate_triage` を足す | テンプレート、カード設定、`consult` リスト |
| 5 | `accept` を足す | テンプレート、カード設定 |
| 6 | 役割の説明、警告、役割別の使用量を出す（4.5）。使用量の `role` は、前後を比べられるように段階 4a より前に入れる | `src/gui_dashboard.cpp`、`src/llm_stream.cpp`、`src/cli.cpp` |

段階 1〜3 は LLM の判定品質に依存しないので、先に入れる。

段階 4b の前に、過去の失敗を安い LLM に判定させ、Opus の回答と比べる。見る点は、`needs_supervisor` とすべきものを `stop` にした件数と、`needs_supervisor` の割合。過去のパケットには build / test のログがないので、`.hancho/taskqueue/` のログを足して渡す。

段階 5 では、最初の 10 カードだけ supervisor も終了判定を行い、安い LLM の誤った `pass` が 0 件であることを確かめてから外す。

## 8. 判定専用のセッションを常駐させる案（不採用）

イベントで動かすこと自体は、今でもポーリングなしでできる。

- **Hancho から起動する:** 今の gate がこれにあたる。`escalate` が発生すると、Hancho が代理 LLM を起動する（`LaunchEscalateFallback`）。毎回新しいセッションになる。
- **待っているセッションを起こす:** `hancho-cli bt wait --all --follow` は、ツリーが変化するたびに JSON を 1 行出す。専用セッションがこれをバックグラウンドで監視すれば、待機中はトークンを使わない。

ただし、専用セッションを使い続けてもトークンの節約にはなりにくい。

- 節約できるのは起動時の固定分だけ。最小のセッション（「OK」とだけ答えさせたもの、Haiku）の実績から、1 回約 2.9 万と見積もる。
- 一方、履歴は毎ターン読み直される。gate は平均 6〜7 ターンなので、履歴が約 4.5 万トークンを超えると、読み直しの費用が節約分を上回る。
- gate 1 回で増える履歴は 5 万トークン前後なので、**1 件目を終えたあたりで利点がなくなる**。間隔が空いてキャッシュが切れれば、さらに不利になる。

そのため、ふだんの判定は Hancho がイベントで起動する単発の安い LLM が行う。判断できないものだけ、経緯を知っている呼び出し元の supervisor に回す（4.6）。

## 9. 未確認の点

- `bt wait --all --follow` を専用セッションで監視する構成は、このリポジトリの説明書で確認しただけで、試していない。
- `otherwise` に `sequence` を置く構成は、仕様とコードを読んで組んだもので、`bt validate --strict` も実行もしていない。
- 過去の gate の回答が正しかったかは検証していない。比較の基準として使うときは注意する。
