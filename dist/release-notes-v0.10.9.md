## Hancho v0.10.9

### Changes
- **Job list refresh**: while jobs run, the dashboard gets only the changed values (last line, agent thought/message, current tool, status) instead of the full process list every refresh. This cuts the traffic and CPU use during runs.
- **Triage loop fix**: a failed triage advice run (`triage-llm`) and failed `quickfix` jobs no longer create triage cards, so a failing advice run no longer reopens cards in a loop. An advice reply without a `summary` field is no longer a failure; the rationale is shown instead.
- **Triage retry**: retrying from the triage dialog retries a behavior-tree job through its tree instead of being refused.
- **Wording**: the Japanese UI shows "手続" instead of "BT" in the dashboard and triage views.
- **Colors**: triage rows are colored by triage kind, and the saturation labels in the color settings no longer overlap.
- **LLM "auto" button**: when no recent use is found for the selected range, the dialog says so instead of doing nothing.
- **Regression**: a new scenario checks that a failing advice run leaves exactly one triage card. The triage smoke test covers the loop guard.
- **Tests**: the `job move` smoke test pauses its queue first, so its checks no longer race with the worker.
- **Killed jobs**: a job stopped from outside is treated as cancelled, with no retry and no failure card.

### 変更（日本語）
- **ジョブ一覧の更新**: ジョブ実行中、ダッシュボードはリフレッシュのたびに全件を受け取らず、変わった値（最終行、エージェントの思考・メッセージ、現在のツール、状態）だけを受け取るようにしました。実行中の通信量と CPU 使用量が減ります。
- **トリアージのループ修正**: 相談ジョブ（`triage-llm`）と `quickfix` ジョブの失敗からトリアージカードを作らないようにしました。相談の失敗でカードが開き直すループが止まります。相談応答に `summary` が無くても失敗にならず、`rationale` を表示します。
- **トリアージからの再実行**: トリアージの再実行で、BT が管理するジョブは BT 経由で再試行されます（拒否されなくなりました）。
- **表記**: ダッシュボードとトリアージの日本語表示で、「BT」を「手続」に統一しました。
- **色**: トリアージの行の色は種別に従い、色設定の彩度の表示が重ならなくなりました。
- **LLM 設定の「自動」ボタン**: 選んだ期間に使用履歴がないときは、何もしないのではなく理由を表示します。
- **回帰テスト**: 相談が失敗してもトリアージカードが 1 件のままであることを確認するシナリオを追加しました。トリアージの smoke テストにもループ防止の確認を追加しました。
- **テスト**: `job move` の smoke テストは、先にキューを一時停止するようにしました。ワーカーとの競合がなくなります。
- **kill 済みジョブ**: 外部から止めたジョブは、キャンセル扱いとし、リトライも失敗カードもしません。
