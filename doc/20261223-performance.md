# Hancho パフォーマンスレビュー＆詳細修正設計 (2026-12-23)

- **対象**: `main`（`7c6bfc9` + 未コミット作業ツリー）
- **重点調査領域**: Win32 ダッシュボード (`src/gui_dashboard.cpp`) のリスト表示・再描画・イベント処理、UI スレッドとコア間 IPC (`src/ipc_client.cpp`, `src/ipc_server.cpp`)、タスク／指示ストア (`src/taskqueue.cpp`, `src/direction_store.cpp`, `src/task_store.cpp`, `src/task_lineage_view.h`)
- **発端症状**: ダッシュボードのリスト周りの性能が著しく悪く、**ウインドウのタイトルバーを掴んで移動させることすらできない**（UI スレッドの長時間ブロック／メッセージループ飽和）

---

## 1. エグゼクティブサマリー（なぜウインドウ移動すらできないのか）

コード精査の結果、「ウインドウを掴んで動かせない」「リストが極端に重い」現象は単一の原因ではなく、**以下の 3 つの Critical 欠陥が相互に増幅し合う構造**によって引き起こされています。

```
[原因 1: ListViewSubclassProc の全メッセージ GDI 描画 (C-1)]
  マウス移動・ウインドウ移動・LVM_* 呼び出し・NM_CUSTOMDRAW 内の GetItemRect まで
  「あらゆる Windows メッセージ毎」に GetWindowDC + CreateCompatibleBitmap×2 + BitBlt を実行
  → 1 回のリスト描画・更新・ウインドウ移動だけで数百〜数千回の DWM 同期 Blit が発生

[原因 2: Store 読み取り毎のディレクトリ全走査 O(D² + T×D) (C-2)] ※ 0386642 で混入
  DirectionStore / TaskStore の Get()・All()・Version() が呼ばれる度に ReloadExternalLocked() で
  ディレクトリ全ファイルを stat（3 syscall/file）
  → direction_list / task_list 1 回で 1,000〜2,500 回の全ディレクトリ走査＝数百万 syscall が
     TaskQueueManager::mutex_ を保持したまま実行され、コアが秒〜十数秒単位で詰まる

[原因 3: UI スレッド（WM_PAINT・WM_TIMER 含む）での同期 IPC＋WM_ENTERSIZEMOVE 未抑止 (C-3)]
  ・WM_PAINT (DrawDashboardCanvas) や RefreshDashboardData が最大 30 秒タイムアウトの同期 IPC を実行
  ・原因 2 でロックされた TaskQueueManager::mutex_ を UI スレッドの taskqueue_counts 等が待ち続け完全フリーズ
  ・タイトルバーを掴んだ後のモーダル移動ループ中でも WM_TIMER (60ms / 5s) と WM_PC_DASH_SNAPSHOT が
    止まらず、移動開始直後に UI スレッドがロック・再構築で固まる
```

これに加え、タスクリスト更新 (`RefreshTaskQueueData`) における **JSON の 4 重往復シリアライズ／再パース (H-1)**、**UI スレッドでの `logs/` ディレクトリ走査＆JSONL 読込 (H-2)**、**60ms タイマーによる毎秒 800 回のツールチップ `SendMessageW` (H-3)** が常時 UI スレッドを圧迫しています。

### 指摘事項一覧（優先度順）

| ID | 重要度 | 領域 | 要約 | 主な該当箇所 |
|---|---|---|---|---|
| **C-1** | **Critical** | Win32 ListView / GDI | `ListViewSubclassProc` が**全メッセージ毎**に `PaintThemedListScrollBars`（`GetWindowDC` + Bitmap 生成 + `BitBlt`）を実行 | `src/gui_dashboard.cpp:399-477, 501-511` |
| **C-2** | **Critical** | Core Store / Lock | `DirectionStore` / `TaskStore` の `Get`/`All`/`Version` が毎回ディレクトリ全走査 → `mutex_` 保持下で **O(D² + T×D) syscall 嵐** | `src/direction_store.cpp:160-270, 475-536`, `src/task_store.cpp:159-266, 433-520`, `src/taskqueue.cpp:10546-10970, 11881-12490` |
| **C-3** | **Critical** | UI Thread / IPC | `WM_PAINT` 内 IPC、`RefreshDashboardData` の連続同期 IPC、実行中ジョブ毎の同期 IPC、および `WM_ENTERSIZEMOVE` 未抑止 | `src/gui_dashboard.cpp:1370, 4038, 9924, 10500-10816, 23093, 26964-27060` |
| **H-1** | **High** | Task List 更新 | `DashboardDataFetchThread` → `RefreshTaskQueueData` 間で全ジョブ JSON を **4 回以上往復シリアライズ／再パース**＋実行中はキャッシュ無効 | `src/gui_dashboard.cpp:2691-2723, 9503-10099, 26191` |
| **H-2** | **High** | Task List / Disk I/O | `TaskOwnerUsageForJob` が UI スレッドで `logs/` ワイルドカード走査＆JSONL パースを実行（非 LLM ジョブは負キャッシュ無しで毎回走査） | `src/gui_dashboard.cpp:9180-9227, 10025-10052` |
| **H-3** | **High** | KPI / Paint | `TIMER_KPI_ANIM_ID` (60ms) が毎回 `WM_PAINT` → `UpdateKpiTooltips`（48 回の `SendMessageW` / 60ms）と 1 秒毎の同期 IPC を発火 | `src/gui_dashboard.cpp:3780-3792, 4038, 4185, 26933, 27024-27040` |
| **H-4** | **High** | ListView / CustomDraw | `NM_CUSTOMDRAW` で 1 行につき 15 回 `TaskRowPaintFor`（HSL 変換含む）を重複計算、`DrawListRowSeparator` の GDI 生成破棄、プロセスリスト等の非仮想化 | `src/gui_dashboard.cpp:501-511, 9362-9391, 10660-10795, 14292, 26824, 27823-27985` |
| **M-1** | **Medium** | Core IPC | `taskqueue_changes` が変更ゼロでも毎回 `BuildVirtualRowsJson` + 全行 `dump()` 比較を実行 | `src/ipc_server.cpp:283-355, 397-430, 3752-3753` |
| **M-2** | **Medium** | Task Lineage View | `BuildTaskDisplayRows` で `nlohmann::json` を 4〜5 回ディープコピー、Kahn ソート O(K²)、検索フィルタ二重実行 | `src/task_lineage_view.h:158-216, 394-1120, 1980-2040` |
| **M-3** | **Medium** | IPC Transport | 1 リクエスト毎の Named Pipe 開閉＆`std::thread().detach()`、`taskqueue_changes` 内の `tasks`/`directions` 差分を無視して二重取得 | `src/ipc_client.cpp:471-620`, `src/ipc_server.cpp:610-650`, `src/gui_dashboard.cpp:2620-2690` |
| **M-4** | **Medium** | Layout / Usage Panel | `LayoutControls` が `MoveWindow(..., TRUE)` 個別連打、`WM_SIZE` 内 `SaveShellConfig` 同期書込、`UsagePanel` 毎フレーム GDI 生成破棄 | `src/gui_dashboard.cpp:10824-10915, 11116-11410, 23240-23596` |
| **M-5** | **Medium** | Core Persistence | `BumpRevLocked()` 毎に `taskqueue_rev.json` を `mutex_` 内で `WriteFileAtomicWide` 同期書込 | `src/taskqueue.cpp:3607-3617` |
| **M-6** | **Low** | Web UI（補足） | `renderTaskQueueTable()` が仮想スクロールなしで `innerHTML` 全置換 | `src/webui/app.js:1200-1420` |

---

## 2. Critical 指摘の詳細と具体的な修正方法

### [Critical] C-1. `ListViewSubclassProc` が「全 Windows メッセージ毎」に `PaintThemedListScrollBars` を実行

#### 該当箇所
- `src/gui_dashboard.cpp:399-477` (`PaintListScrollBarBuffered`, `PaintThemedListScrollBars`, `ListViewSubclassProc`)
- `src/gui_dashboard.cpp:501-511` (`DrawListRowSeparator`)
- サブクラス適用箇所: `hwndList` (`26853`), `hwndTaskList` (`26885`), モニターペイン `hwndHeader` / `hwndList` / `hwndEditPreview` (`15102`, `15168`, `15173`), DataDir ダイアログ (`17353`)

#### 問題の詳細
`ListViewSubclassProc` 末尾（`L475`）の `if (msg != WM_NCDESTROY && msg != WM_DESTROY) PaintThemedListScrollBars(hwnd);` により、`WM_MOUSEMOVE`・`WM_NCHITTEST`・`WM_SETCURSOR`・`WM_WINDOWPOSCHANGED`・`LVM_GETITEMRECT`・`LVM_SETITEMTEXT`・`LVM_GETSTRINGWIDTH` を含む**すべてのメッセージで毎回 `GetWindowDC` → `CreateCompatibleBitmap`×2 → `BitBlt`** が走ります。
特に `DrawListRowSeparator` (`L503`) が `NM_CUSTOMDRAW` の `CDDS_ITEMPOSTPAINT` で `ListView_GetItemRect` を呼ぶため、可視行 1 行ごとに `ListViewSubclassProc` 経由でスクロールバー全体を再描画する再帰増幅が発生しています。

#### 詳細な修正方法

##### 1. サブクラス状態構造体を導入し、対象メッセージ限定＋`WM_SETREDRAW` 抑止＋前回状態キャッシュ（`src/gui_dashboard.cpp:399-478`）
`SetWindowSubclass` の `dwRefData` にコントロール単位の状態を持たせ、`WM_NCDESTROY` で確実に解放します。

```cpp
struct ListScrollSubState {
    bool redrawSuppressed = false;
    DWORD lastStyle = 0;
    int lastCw = -1;
    int lastCh = -1;
    int lastThemeGen = -1;
    int vMin = 0, vMax = 0, vPos = 0;
    UINT vPage = 0;
    int hMin = 0, hMax = 0, hPos = 0;
    UINT hPage = 0;
    bool paintedOnce = false;
};

static bool ShouldRepaintThemedScrollBars(UINT msg, WPARAM wParam) {
    switch (msg) {
        case WM_NCPAINT:
        case WM_PAINT:
        case WM_VSCROLL:
        case WM_HSCROLL:
        case WM_MOUSEWHEEL:
        case WM_MOUSEHWHEEL:
        case WM_SIZE:
        case WM_ENABLE:
        case WM_CAPTURECHANGED:
        case WM_NCLBUTTONDOWN:
        case WM_NCLBUTTONUP:
        case LVM_SCROLL:
        case LVM_SETITEMCOUNT:
        case LVM_ENSUREVISIBLE:
        case LVM_INSERTITEMW:
        case LVM_DELETEITEM:
        case LVM_DELETEALLITEMS:
        case EM_SCROLL:
        case EM_LINESCROLL:
            return true;
        case WM_SETREDRAW:
            return wParam != FALSE;
        default:
            return false;
    }
}

static void PaintThemedListScrollBars(HWND hwnd, ListScrollSubState* sub, bool forceRepaint) {
    if (sub && sub->redrawSuppressed) return;
    DWORD style = static_cast<DWORD>(GetWindowLongPtrW(hwnd, GWL_STYLE));
    bool vert = (style & WS_VSCROLL) != 0;
    bool horz = (style & WS_HSCROLL) != 0;
    if (!vert && !horz) {
        if (sub) sub->paintedOnce = false;
        return;
    }

    RECT cr = {};
    GetClientRect(hwnd, &cr);
    const int cw = cr.right - cr.left;
    const int ch = cr.bottom - cr.top;
    if (cw <= 0 || ch <= 0) return;

    SCROLLINFO svi = {sizeof(SCROLLINFO), SIF_ALL};
    SCROLLINFO shi = {sizeof(SCROLLINFO), SIF_ALL};
    const bool hasV = vert && (GetScrollInfo(hwnd, SB_VERT, &svi) != FALSE);
    const bool hasH = horz && (GetScrollInfo(hwnd, SB_HORZ, &shi) != FALSE);

    // WM_NCPAINT / WM_PAINT 以外では、スクロール状態・サイズ・テーマが変わっていなければスキップ
    if (sub && !forceRepaint && sub->paintedOnce &&
        sub->lastStyle == (style & (WS_VSCROLL | WS_HSCROLL)) &&
        sub->lastCw == cw && sub->lastCh == ch &&
        sub->lastThemeGen == g_themeGeneration &&
        (!hasV || (sub->vMin == svi.nMin && sub->vMax == svi.nMax &&
                   sub->vPage == svi.nPage && sub->vPos == svi.nPos)) &&
        (!hasH || (sub->hMin == shi.nMin && sub->hMax == shi.nMax &&
                   sub->hPage == shi.nPage && sub->hPos == shi.nPos))) {
        return;
    }

    HDC hdc = GetWindowDC(hwnd);
    if (!hdc) return;
    RECT wr = {};
    GetWindowRect(hwnd, &wr);
    POINT origin = {0, 0};
    ClientToScreen(hwnd, &origin);
    int offX = origin.x - wr.left;
    int offY = origin.y - wr.top;
    int sbw = GetSystemMetrics(SM_CXVSCROLL);
    int sbh = GetSystemMetrics(SM_CYHSCROLL);

    // 毎回 CreateSolidBrush/DeleteObject せず CachedSolidBrush を再利用
    HBRUSH trackBrush = CachedSolidBrush(g_theme.panel);
    HBRUSH thumbBrush = CachedSolidBrush(g_theme.border);
    if (vert) {
        RECT bar = {offX + cw, offY, offX + cw + sbw, offY + ch - (horz ? sbh : 0)};
        PaintListScrollBarBuffered(hdc, hwnd, SB_VERT, bar, trackBrush, thumbBrush);
    }
    if (horz) {
        RECT bar = {offX, offY + ch, offX + cw - (vert ? sbw : 0), offY + ch + sbh};
        PaintListScrollBarBuffered(hdc, hwnd, SB_HORZ, bar, trackBrush, thumbBrush);
    }
    if (vert && horz) {
        RECT corner = {offX + cw, offY + ch, offX + cw + sbw, offY + ch + sbh};
        FillRect(hdc, &corner, CachedSolidBrush(g_theme.windowBg));
    }
    ReleaseDC(hwnd, hdc);

    if (sub) {
        sub->paintedOnce = true;
        sub->lastStyle = (style & (WS_VSCROLL | WS_HSCROLL));
        sub->lastCw = cw;
        sub->lastCh = ch;
        sub->lastThemeGen = g_themeGeneration;
        if (hasV) { sub->vMin = svi.nMin; sub->vMax = svi.nMax; sub->vPage = svi.nPage; sub->vPos = svi.nPos; }
        if (hasH) { sub->hMin = shi.nMin; sub->hMax = shi.nMax; sub->hPage = shi.nPage; sub->hPos = shi.nPos; }
    }
}

static LRESULT CALLBACK ListViewSubclassProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam,
                                             UINT_PTR uIdSubclass, DWORD_PTR dwRefData) {
    auto* sub = reinterpret_cast<ListScrollSubState*>(dwRefData);
    if (msg == WM_NCDESTROY) {
        RemoveWindowSubclass(hwnd, ListViewSubclassProc, uIdSubclass);
        delete sub;
        return DefSubclassProc(hwnd, msg, wParam, lParam);
    }
    if (msg == WM_SETREDRAW && sub) {
        sub->redrawSuppressed = (wParam == FALSE);
    }
    if (msg == WM_DRAWITEM) {
        auto* dis = reinterpret_cast<DRAWITEMSTRUCT*>(lParam);
        if (dis && dis->CtlType == ODT_HEADER) {
            DrawHeaderItem(dis);
            return TRUE;
        }
    }
    if (msg == WM_NOTIFY) {
        auto* nmhdr = reinterpret_cast<NMHDR*>(lParam);
        if (nmhdr && nmhdr->code == HDN_ENDTRACKW && nmhdr->hwndFrom == ListView_GetHeader(hwnd)) {
            HandleListHeaderEndTrack(hwnd);
        }
    }
    bool scrollBarPress = msg == WM_NCLBUTTONDOWN && (wParam == HTVSCROLL || wParam == HTHSCROLL);
    if (scrollBarPress) g_scrollDragWnd = hwnd;
    LRESULT res = DefSubclassProc(hwnd, msg, wParam, lParam);
    if (scrollBarPress) g_scrollDragWnd = nullptr;

    if (ShouldRepaintThemedScrollBars(msg, wParam)) {
        const bool forceRepaint = (msg == WM_NCPAINT || msg == WM_PAINT ||
                                   msg == WM_VSCROLL || msg == WM_HSCROLL ||
                                   msg == WM_SETREDRAW);
        PaintThemedListScrollBars(hwnd, sub, forceRepaint);
    }
    return res;
}
```

- **登録ヘルパーを用意**: 全 6 箇所の `SetWindowSubclass(..., ListViewSubclassProc, 1, 0)` を以下に統一する（多重登録時のメモリリーク防止のため既存サブクラスをチェック）：
```cpp
static void InstallListViewSubclass(HWND hwnd) {
    if (!hwnd) return;
    DWORD_PTR existing = 0;
    if (GetWindowSubclass(hwnd, ListViewSubclassProc, 1, &existing)) return;
    SetWindowSubclass(hwnd, ListViewSubclassProc, 1,
                      reinterpret_cast<DWORD_PTR>(new ListScrollSubState()));
}
```

##### 2. `DrawListRowSeparator` から `ListView_GetItemRect` と `CreatePen/DeleteObject` を除去（`src/gui_dashboard.cpp:501-511`）
`CDDS_ITEMPOSTPAINT` の `lvcd->nmcd.rc` には行のバウンディング矩形がそのまま入っているため、`LVM_GETITEMRECT` メッセージ送信が不要です。

```cpp
static void DrawListRowSeparator(const NMLVCUSTOMDRAW* lvcd) {
    if (!lvcd) return;
    const RECT& rc = lvcd->nmcd.rc;
    if (rc.right <= rc.left || rc.bottom <= rc.top) return;
    HDC hdc = lvcd->nmcd.hdc;
    HPEN pen = CachedPen(BlendColor(g_theme.border, g_theme.windowBg, 0.5f));
    if (!pen) return;
    HGDIOBJ oldPen = SelectObject(hdc, pen);
    MoveToEx(hdc, rc.left, rc.bottom - 1, nullptr);
    LineTo(hdc, rc.right, rc.bottom - 1);
    SelectObject(hdc, oldPen);
}
```
※ `rc.right <= rc.left` になる環境対策として、万一空矩形の場合のみフォールバックで `GetClientRect` の幅を使うようにすれば安全です。

---

### [Critical] C-2. `DirectionStore` / `TaskStore` の全読み取り毎 `ReloadExternalLocked()` と `DirectionStateLocked` / `TaskStateLocked` の O(D² + T×D)

#### 該当箇所
- `src/direction_store.h:88-104`, `src/direction_store.cpp:160-270, 370-538`
- `src/task_store.h:90-106`, `src/task_store.cpp:159-266, 370-520`
- `src/taskqueue.cpp:3619-3637, 5896-6015, 10170-10248, 10516-10675, 10846-10970, 11881-11985, 12412-12490`

#### 詳細な修正方法

##### 1. 読み取り系メソッドから `ReloadExternalLocked()` を完全に撤去する
`DirectionStore` (`src/direction_store.cpp:475-536`) と `TaskStore` (`src/task_store.cpp:433-520`) の以下のメソッドから `ReloadExternalLocked();` の行を**すべて削除**します：
- `Get()`
- `Exists()`
- `All()`
- `Version()`
- `MaxRev()`
- `SinceRev()`

**重要**: `Create()` / `Save()` / `Remove()` / `NextId()` については、書込・ID 採番の直前に外部編集と衝突しないよう `ReloadExternalLocked()` を残してもよいですが、下記のステップ 2（`FindFirstChangeNotificationW` による 0μs 早期リターン）を入れればコストはほぼゼロになります。

##### 2. `FindFirstChangeNotificationW` + `FindFirstFileExW` で変更ゼロ時の syscall を 0 に、変更時も 1/3 以下にする
`DirectionStore` / `TaskStore` の両方に同一の最適化を適用します（共通ヘルパー `src/store_watch.h` に切り出すと重複も防げます）。

**ヘッダ追加メンバー（`src/direction_store.h` / `src/task_store.h`）**:
```cpp
#ifdef _WIN32
    mutable HANDLE changeHandle_ = INVALID_HANDLE_VALUE;
    mutable bool needsInitialScan_ = false;
#else
    mutable uint64_t lastScanTickMs_ = 0;
#endif
```
- デストラクタ `~DirectionStore()` / `~TaskStore()`（および `Open()` の先頭で既存ハンドルがある場合）で `if (changeHandle_ != INVALID_HANDLE_VALUE) { FindCloseChangeNotification(changeHandle_); changeHandle_ = INVALID_HANDLE_VALUE; }` を必ず呼ぶ。
- `Open(dir)` 末尾で監視を開始：
```cpp
#ifdef _WIN32
    if (changeHandle_ != INVALID_HANDLE_VALUE) {
        FindCloseChangeNotification(changeHandle_);
        changeHandle_ = INVALID_HANDLE_VALUE;
    }
    changeHandle_ = FindFirstChangeNotificationW(
        dir_.c_str(), FALSE,
        FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_LAST_WRITE | FILE_NOTIFY_CHANGE_SIZE);
    needsInitialScan_ = false;
#endif
```

**`ReloadExternalLocked()` の冒頭（変更がなければ ~0.2μs で即 return）**:
```cpp
bool DirectionStore::ReloadExternalLocked() const {
    if (dir_.empty()) return false;
#ifdef _WIN32
    if (changeHandle_ != INVALID_HANDLE_VALUE && !needsInitialScan_) {
        DWORD w = WaitForSingleObject(changeHandle_, 0);
        if (w == WAIT_TIMEOUT) {
            // ディレクトリに作成・削除・リネーム・書込が一切発生していない
            return false;
        }
        // キューに溜まった通知を消費してから走査する（走査中の変更は次回の通知に残る）
        while (w == WAIT_OBJECT_0) {
            if (!FindNextChangeNotification(changeHandle_)) {
                FindCloseChangeNotification(changeHandle_);
                changeHandle_ = INVALID_HANDLE_VALUE;
                break;
            }
            w = WaitForSingleObject(changeHandle_, 0);
        }
    }
    needsInitialScan_ = false;
#endif
    // 以下、ファイル走査へ（Windows は FindFirstFileExW で 1 syscall/file 化）
```

**`FindFirstFileExW` による高速列挙（`directory_iterator` + `GetFileMtimeWide` + `file_size` の 3 syscall を廃止）**:
```cpp
#ifdef _WIN32
    std::wstring pattern = dir_;
    if (!pattern.empty() && pattern.back() != L'\\' && pattern.back() != L'/') pattern += L'\\';
    pattern += L"*.json";

    WIN32_FIND_DATAW fd = {};
    HANDLE hFind = FindFirstFileExW(
        pattern.c_str(), FindExInfoBasic, &fd, FindExSearchNameMatch, nullptr,
        FIND_FIRST_EX_LARGE_FETCH);
    if (hFind == INVALID_HANDLE_VALUE) {
        const DWORD err = GetLastError();
        if (err != ERROR_FILE_NOT_FOUND) return false; // 一時的にディレクトリ消失
    } else {
        do {
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
            std::wstring pathW = dir_;
            if (!pathW.empty() && pathW.back() != L'\\' && pathW.back() != L'/') pathW += L'\\';
            pathW += fd.cFileName;

            FileStamp stamp;
            stamp.mtime = (static_cast<uint64_t>(fd.ftLastWriteTime.dwHighDateTime) << 32) |
                          static_cast<uint64_t>(fd.ftLastWriteTime.dwLowDateTime);
            stamp.size  = (static_cast<uint64_t>(fd.nFileSizeHigh) << 32) |
                          static_cast<uint64_t>(fd.nFileSizeLow);
            stamp.valid = true;

            auto fileIdIt = fileToId_.find(pathW);
            auto stampIt = fileStamps_.find(pathW);
            if (fileIdIt != fileToId_.end() && stampIt != fileStamps_.end() &&
                stampIt->second.valid && stampIt->second.mtime == stamp.mtime &&
                stampIt->second.size == stamp.size && records_.count(fileIdIt->second) > 0) {
                seenIds.insert(fileIdIt->second);
                continue;
            }
            // 変更があったファイルだけ ReadFileUtf8Wide + json::parse を実行（既存ロジックと同じ）
            ...
        } while (FindNextFileW(hFind, &fd));
        FindClose(hFind);
    }
#endif
```

**テスト互換性の確認**:
- `tests/taskqueue_smoke.cpp:5957` 付近の外部編集リロードテストでは、テストが JSON ファイルを書き換えた瞬間に OS が `changeHandle_` をシグナル状態にするため、直後の `TaskList` / `DirectionList` / `TaskQueueChanges` 冒頭の `SyncExternal*ChangesLocked()` が即座に変更を検知してリロードします（遅延 0ms・100% 互換）。
- 注意点: `WriteRecordLocked()` や `Remove()` が自プロセスでファイルを書き換えた場合も `changeHandle_` がシグナルされますが、次回の `SyncExternal*` 1 回だけ `FindFirstFileExW`（全件 `fileStamps_` 一致で即スキップ、500 ファイルで ~0.3ms）が走って消灯するため実害はありません。さらに `WriteRecordLocked` で `RememberFileLocked` に渡す `FileStamp` の単位を `ftLastWriteTime`（100ns 単位、既存 `GetFileMtimeWide` と合わせる）で統一しておけば誤再読込もゼロです。

##### 3. `DirectionList` / `TaskList` / `TaskQueueChanges` の一時インデックス化（O(D×J + D²) → O(J + D + T)）
`src/taskqueue.cpp` にバルク計算用の構造体 `StateEvalIndex` を 1 つ追加し、`DirectionList` (`L10846`), `TaskList` (`L12412`), `TaskQueueChanges` (`L5896`) の冒頭（`mutex_` 保持下）で 1 回だけ構築します。

```cpp
struct StateEvalIndex {
    std::unordered_map<std::string, nlohmann::json> dirById;
    std::unordered_map<std::string, nlohmann::json> taskById;
    std::unordered_map<std::string, std::vector<const TaskQueueJob*>> jobsByDir;
    std::unordered_map<std::string, std::vector<const TaskQueueJob*>> jobsByTask;
    std::unordered_map<std::string, std::vector<std::string>> dirsByTask;
    std::unordered_map<std::string, std::vector<std::string>> childDirsBySupersedes;
    std::unordered_set<std::string> liveOrRemovedJobIds;
    std::unordered_map<std::string, nlohmann::json> dirStateCache;
    std::unordered_map<std::string, nlohmann::json> taskStateCache;
};
```
- 構築コストは `queues_` 1 パス + `directionStore_.All()` 1 パス + `taskStore_.All()` 1 パスの **厳密 O(J + D + T)**。
- `DirectionStateIndexedLocked(idx, id, visiting)` / `TaskStateIndexedLocked(idx, taskId, excludeDir, visiting)` は：
  - まず `idx.dirStateCache` / `idx.taskStateCache`（`excludeDir.empty()` 時）を引く → 依存関係 `after` や親子タスク間で同じ direction の状態が何度も参照されても **1 回しか計算しない（メモ化）**。
  - `CollectDirectionNodes` の代わりに `idx.jobsByDir[id]`、`CollectTaskDirectionIds` の代わりに `idx.dirsByTask[taskId]`、`JobOrRemovedExists` の代わりに `idx.liveOrRemovedJobIds.count(jobId)`、retry lineage の代わりに `idx.childDirsBySupersedes[id]` を参照する。
- これにより、`DirectionList` / `TaskList` / `TaskQueueChanges` の計算量は O(D² + T×D + D×J) から **O(J + D + T)** へ劇的に落ちます。

---

### [Critical] C-3. UI スレッド上での同期 IPC・ファイル I/O と `WM_ENTERSIZEMOVE` 未抑止

#### 該当箇所
- `src/gui_dashboard.cpp:1370`, `4038`, `9924`, `10500-10816`, `14561-14764`, `23093`, `23192`, `26595`, `26964-27060`

#### 詳細な修正方法

##### 1. `WM_ENTERSIZEMOVE` / `WM_EXITSIZEMOVE` を `DashboardWndProc` に追加（`src/gui_dashboard.cpp:1280`, `26964-27060`）
`DashboardState` に以下を追加：
```cpp
bool inSizeMove = false;
bool pendingRefreshAfterSizeMove = false;
bool pendingSnapshotAfterSizeMove = false;
```
`DashboardWndProc` にハンドラを追加し、モーダル移動／リサイズループ中は重いタイマー・スナップショット適用を保留します：
```cpp
case WM_ENTERSIZEMOVE: {
    if (st) st->inSizeMove = true;
    return 0;
}
case WM_EXITSIZEMOVE: {
    if (st) {
        st->inSizeMove = false;
        if (st->pendingSnapshotAfterSizeMove) {
            st->pendingSnapshotAfterSizeMove = false;
            PostMessageW(hwnd, WM_PC_DASH_SNAPSHOT, 0, 0);
        }
        if (st->pendingRefreshAfterSizeMove) {
            st->pendingRefreshAfterSizeMove = false;
            PostMessageW(hwnd, WM_PC_INITIAL_REFRESH, 0, 0);
        }
    }
    return 0;
}
```
そして以下をガード：
- `case WM_TIMER:` の `TIMER_REFRESH_ID` (`L27009`): `if (st->inSizeMove) { st->pendingRefreshAfterSizeMove = true; return 0; }`
- `case WM_TIMER:` の `TIMER_KPI_ANIM_ID` (`L27024`): `if (!st->inSizeMove && !isDragging && st->activeRunningCount > 0)`
- `case WM_TIMER:` の `TIMER_END_BLINK_ID` (`L27022`): `if (st->inSizeMove) return 0;`
- `case WM_PC_DASH_SNAPSHOT:` (`L27082`): `if (st->inSizeMove) { st->pendingSnapshotAfterSizeMove = true; return 0; }`
- `UsagePanelWndProc::WM_TIMER` (`L23576`) と `LlmStreamWndProc::WM_TIMER` (`L15215`): `if (st->inSizeMove) return 0;`（`ds->dash->inSizeMove` を参照）

##### 2. `WM_PAINT` 内の同期 IPC・ファイル読込を全面撤去
- **`DrawDashboardCanvas` (`src/gui_dashboard.cpp:4038`)**:
  ```cpp
  // Before:
  // TaskQueueCounts tqCounts = FetchTaskQueueCountsIpc(st);
  // After: WM_PAINT では絶対に IPC しない。バックグラウンド取得済みのキャッシュのみ読む。
  const TaskQueueCounts& tqCounts = st->taskQueueCountsCache;
  ```
- **`DrawUsagePanel` (`src/gui_dashboard.cpp:23093-23200`)**:
  - `WM_PAINT` 内の `FetchUsagePointsIpc` と `ReadDailyUsageSummary` 呼び出しを削除し、`st->usageCachePoints` / `st->usageDailyCache` を描画するだけにする。
  - 取得は `DashboardDataFetchThread` 側（またはレンジ切替時に `WakeDashboardDataFetch(st)` で要求）で実行し、完了したら `InvalidateRect(st->hwndUsagePanel, nullptr, FALSE)` をポストする。

##### 3. `RefreshTaskQueueData` L9924 の N+1 同期 IPC を即座に除去
`RefreshTaskQueueData` の冒頭で `st->allSnapshots` から `unordered_map<int, const ProcessSnapshot*>` を 1 回だけ構築し、`L9924` を以下のように置換します：
```cpp
// Before (src/gui_dashboard.cpp:9923-9927):
// ProcessSnapshot taskSnap;
// if (FetchProcessSnapshotIpc(st, static_cast<int>(pidDoing), taskSnap) && taskSnap.state == ProcState::Running) { ... }

// After (IPC 0 回):
auto pit = procSnapById.find(static_cast<int>(pidDoing));
if (pit != procSnapById.end() && pit->second->state == ProcState::Running) {
    const ProcessSnapshot& taskSnap = *pit->second;
    taskDoingStr = Utf8ToWide(taskSnap.activity);
    if (!taskSnap.activityTarget.empty()) taskDoingStr += L" " + Utf8ToWide(taskSnap.activityTarget);
}
```

##### 4. `RefreshDashboardData` の全定期ポーリング IPC を `DashboardDataFetchThread` へ統合
`DashboardFetchSnapshot` (`src/gui_dashboard.cpp:990`) を拡張し、定期ポーリングの全データをワーカー 1 本で集約取得します：
```cpp
struct DashboardFetchSnapshot {
    uint64_t seq = 0;
    // タスク・指示・ジョブ（生 JSON 配列のまま保持、dump しない）
    std::shared_ptr<const std::vector<nlohmann::json>> jobs;
    bool jobsChanged = false;
    std::shared_ptr<const std::vector<nlohmann::json>> tasks;
    int64_t tasksVersion = -1;
    bool tasksChanged = false;
    std::shared_ptr<const std::vector<nlohmann::json>> directions;
    int64_t directionsVersion = -1;
    bool directionsChanged = false;
    // これまで UI スレッドが同期取得していた項目をすべて統合
    bool hasProcesses = false;
    std::vector<ProcessSnapshot> allSnapshots;
    bool hasCounts = false;
    TaskQueueCounts taskQueueCounts;
    bool hasTriage = false;
    nlohmann::json triageResponse;
    int64_t triageVersion = -1;
    bool hasChatStatus = false;
    int chatUnread = 0;
    bool hasMemoryStats = false;
    pc::memory::StorageStats memoryStats;
    bool hasUsagePoints = false;
    int usageRangeIndex = -1;
    std::vector<LlmUsagePoint> usagePoints;
    bool hasEngineHealth = false;
    std::string engineHealthSig;
    std::string engineHealthSummary;
    bool engineHealthAnyUnusable = false;
};
```
- **IPC タイムアウト短縮**: バックグラウンドポーリング用 `DashboardIpcJson` は既に `2000ms` タイムアウト（`L2355`）。ユーザー操作用の同期 `GuiIpcCall` も既定を `30000ms` から `5000ms`（長時間かかる操作のみ明示指定）に下げ、最悪時の UI ハングを最小化します。
- **`EvaluateSupervisorHint` (`L26595`) のディスク読込撤去**: `engine_health::Load()` を UI スレッドから削除し、`DashboardDataFetchThread` で `GetFileAttributesExW` の mtime 変化時のみ再読込して `snapshot.engineHealth*` で渡します。

---

## 3. High 指摘の具体的な修正方法

### [High] H-1. タスクリストの JSON 4 重往復シリアライズ／再パース廃止とバックグラウンド行構築

#### 該当箇所
- `src/gui_dashboard.cpp:2691-2723` (`DashboardDataFetchThread`)
- `src/gui_dashboard.cpp:5087-5235` (`TaskQueueDepsDisplay` 等)
- `src/gui_dashboard.cpp:9475-10350` (`RefreshTaskQueueData`)
- `src/gui_dashboard.cpp:10796-10799`, `10926`, `22723`, `26191`

#### 詳細な修正方法

##### 1. 文字列ベース抽出関数を `const nlohmann::json&` 直接参照版に置き換え（`src/gui_dashboard.cpp:5087-5235`）
`drow.jobJson` はすでに `nlohmann::json` なのに、`L9691`, `L9802`, `L9852` で `.dump()` して文字列に戻してから `JsonGetString` / `SplitJsonObjectArray` / `nlohmann::json::parse` を呼び直しています。以下の直接参照版を追加し、`RefreshTaskQueueData` から `.dump()` と `SplitJsonObjectArray` を完全に削除します：

```cpp
static const nlohmann::json* LastAttemptObj(const nlohmann::json& job) {
    auto it = job.find("attempts");
    if (it == job.end() || !it->is_array() || it->empty()) return nullptr;
    const auto& last = it->back();
    return last.is_object() ? &last : nullptr;
}

static std::string JsonStr(const nlohmann::json& obj, const char* key, const char* def = "") {
    auto it = obj.find(key);
    return (it != obj.end() && it->is_string()) ? it->get<std::string>() : std::string(def);
}

static int64_t JsonInt64(const nlohmann::json& obj, const char* key, int64_t def = 0) {
    auto it = obj.find(key);
    if (it == obj.end()) return def;
    if (it->is_number_integer()) return it->get<int64_t>();
    if (it->is_number_unsigned()) return static_cast<int64_t>(it->get<uint64_t>());
    return def;
}

static std::wstring TaskQueueDepsDisplayJson(const nlohmann::json& job) {
    auto it = job.find("depends_on");
    if (it == job.end() || !it->is_array()) return L"";
    std::wstring out;
    for (const auto& dep : *it) {
        std::string id = dep.is_object() ? JsonStr(dep, "id") : (dep.is_string() ? dep.get<std::string>() : "");
        if (id.empty()) continue;
        if (!out.empty()) out += L", ";
        out += Utf8ToWide(id);
    }
    return out;
}

static std::wstring TaskQueueResourcesDisplayJson(const nlohmann::json& job) {
    auto it = job.find("resources");
    if (it == job.end() || !it->is_object()) return L"";
    auto joinArr = [&](const char* k) -> std::wstring {
        auto ait = it->find(k);
        if (ait == it->end() || !ait->is_array()) return L"";
        std::wstring s;
        for (const auto& v : *ait) {
            if (!v.is_string()) continue;
            if (!s.empty()) s += L", ";
            s += Utf8ToWide(v.get<std::string>());
        }
        return s;
    };
    std::wstring w = joinArr("write");
    std::wstring r = joinArr("read");
    std::wstring out;
    if (!w.empty()) out += std::wstring(Tr(L"書込: ", L"Write: ", L"Escritura: ")) + w;
    if (!r.empty()) {
        if (!out.empty()) out += L" / ";
        out += std::wstring(Tr(L"読取: ", L"Read: ", L"Lectura: ")) + r;
    }
    return out;
}

static std::wstring TaskQueueOriginDisplayJson(const nlohmann::json& job, std::wstring& outTip) {
    outTip.clear();
    std::string btId;
    if (auto btIt = job.find("bt"); btIt != job.end() && btIt->is_object()) {
        btId = JsonStr(*btIt, "id");
    }
    auto oIt = job.find("origin");
    if (oIt == job.end() || !oIt->is_object()) {
        if (btId.empty()) return L"";
        outTip = L"BT: " + Utf8ToWide(btId);
        return outTip;
    }
    const auto& o = *oIt;
    // 以降は既存の label/client/session/host_session/cwd/pid フォーマットをそのまま流用
    ...
}
```
これにより、1 行あたり最大 7〜9 回走っていた `SplitJsonObjectArray(j, "attempts")` が **`LastAttemptObj(drow.jobJson)` のポインタ取得 1 回（O(1)）** になります。

##### 2. `DashboardDataFetchThread` での `DashboardTableJson().dump()` を撤去
- `DashboardDataFetchThread` (`L2691-2716`):
  - `DashboardApplyChanges` が実際に変更を適用したかどうかを `bool jobsChanged` として返す（`removed` 非空・`jobs` 非空・`reset`・`virtual` 変化のいずれかなら `true`）。
  - 変更が無ければ `merged` 配列の作成も `.dump()` も `!=` 文字列比較も一切行わない。
  - 変更があった時だけ `std::make_shared<std::vector<nlohmann::json>>` を作ってスナップショットに載せる。

##### 3. 実行中カウントダウン専用の軽量更新パスを分離
`TaskListHasLiveState` が true でも、データ（`jobsChanged || tasksChanged || dirsChanged || triageChanged || translationsChanged || force`）が変わっていない場合は、**リスト全体を再構築せず実行中行のセル 6（残り時間）だけを更新**します：
```cpp
// DashboardState に実行中行のメタデータだけ保持
struct LiveTaskCountdownRow {
    int rowIndex = -1;
    int64_t startEpochSec = 0;
    int budgetSec = 0;
    bool isEstimate = false;
    bool isHeading = false;
};
std::vector<LiveTaskCountdownRow> liveTaskCountdownRows;
```
- データ未変更のティックでは `liveTaskCountdownRows`（通常 1〜数件）だけループして `st->lastTaskRows[row * kTaskListColumns + 6]` を差し替え、`ListView_RedrawItems(st->hwndTaskList, row, row)` でその 1 行だけ再描画する。
- これにより、ジョブが 1,000 件あっても実行中の毎秒更新コストは **O(実行中件数) ≒ 0.05ms** になります。

##### 4. 同一ティック内の二重実行・無駄パースの解消
- `RefreshDashboardData` (`L10796-10799`): `UpdateTriageFromCore(st)` を `RefreshTaskQueueData(st)` の**前**に移動し、`RefreshTaskQueueData` を 1 ティック 1 回にする。
- `AnalyzeStateForHint` (`L26191`): `SplitJsonObjectArray(st->lastTaskListJson, "jobs")` を削除し、`st->taskViewCounts.totalJobs > 0 && st->taskViewCounts.succeededJobs == st->taskViewCounts.totalJobs`（O(1)）に置き換える。
- `BuildTaskGanttRows` (`L10926`, `L22723`): `st->lastTaskListJson` を `WM_PAINT` 毎に再パースするのではなく、`std::shared_ptr<const std::vector<nlohmann::json>>` からデータ変更時だけ `st->cachedGanttRows` を 1 回生成して保持する。

---

### [High] H-2. `TaskOwnerUsageForJob` のバックグラウンド移管と負キャッシュ

#### 該当箇所
- `src/gui_dashboard.cpp:9180-9227, 10025-10052`

#### 詳細な修正方法

##### 1. `settling` による全ジョブキャッシュ無効化を「直前終了ジョブ ID 限定」にする（`L10035-10038`）
```cpp
// DashboardState に変更:
// ULONGLONG taskUsagePollUntilMs = 0;  // 全体フラグを廃止
std::unordered_map<std::string, ULONGLONG> taskUsageSettleUntil; // jobId -> 終了後 15 秒の期限
```
- ジョブ終了検知時（`L10265-10271`）に `st->taskUsageSettleUntil[id] = now + 15000;` と該当ジョブだけ登録し、期限切れエントリを掃除する。
- 行ループ内では `const bool jobSettling = (st->taskUsageSettleUntil.count(jobId) > 0);` で判定することで、他 999 件の完了済みジョブが `g_finishedTaskUsage` にヒットし続けます。

##### 2. `stream.jsonl` 検索の負キャッシュ追加とワイルドカード走査の削減（`L9180-9227`）
- `DashboardState` に `std::unordered_map<std::wstring, std::wstring> taskAttemptStreamPath;` を追加（見つからなかった完了試行は `L""` を格納し、再検索しない）。
- `TaskOwnerUsageForJob` の引数を `const std::string& jobJson` から `const nlohmann::json& jobObj` に変更し、`SplitJsonObjectArray` を排除。
- さらに `eventsPath` 探索時、`logs/` に数千ファイルある環境では毎試行 `FindFirstFileW(logsDir + L"\\proc_<pid>_*.events.jsonl")` を投げる代わりに、初回または mtime 変化時に `logs/` の `proc_<pid>_*` 一覧を 1 回だけスキャンして `unordered_map<int64_t, std::pair<std::wstring, std::wstring>> procLogIndex`（`pid -> (eventsPath, streamPath)`）をワーカー側で作っておけば、1,000 ジョブ分のパス解決が **1 回のディレクトリ列挙**で完了します。

##### 3. UI スレッドからの完全分離
- 既存の `initialUsageThread` だけでなく、通常実行中・終了直後の usage 更新も `DashboardDataFetchThread` 側で実行し、`std::unordered_map<std::string, TaskOwnerUsage>` をスナップショットに含めて UI へ渡します。UI スレッドからは `GetFileAttributesExW` も `std::ifstream` も `ListDirectoryWide` も一切呼びません。

---

### [High] H-3. `TIMER_KPI_ANIM_ID` (60ms) の最適化と `UpdateKpiTooltips` の分離

#### 該当箇所
- `src/gui_dashboard.cpp:3780-3792`, `4038`, `4185-4188`, `26933`, `27024-27040`

#### 詳細な修正方法

##### 1. `DrawDashboardCanvas` から `UpdateKpiTooltips` を撤去（`L4185-4188`）
- `DrawDashboardCanvas` は「矩形計算＋純粋な GDI 描画」だけを行う。
- `UpdateKpiTooltips` は `RefreshDashboardData` で `kpiSig != st->lastKpiSignature` になった時、および `LayoutControls` でクライアント幅が変わった時だけ呼ぶ。
- さらに `UpdateKpiTooltips` 内でも、前回設定した `lastTipRect[i]` / `lastTipText[i]` と一致するカードは `TTM_NEWTOOLRECTW` / `TTM_UPDATETIPTEXTW` をスキップする：
```cpp
for (int i = 0; i < kNumKpiCards; ++i) {
    if (!EqualRect(&st->lastKpiTipRects[i], &st->kpiCardRects[i])) {
        st->lastKpiTipRects[i] = st->kpiCardRects[i];
        SendMessageW(st->hwndKpiTip, TTM_NEWTOOLRECTW,
                     static_cast<WPARAM>(i + 1), reinterpret_cast<LPARAM>(&st->kpiCardRects[i]));
    }
    if (st->lastKpiTipText[i] != st->kpiTipText[i]) {
        st->lastKpiTipText[i] = st->kpiTipText[i];
        TOOLINFOW ti = {sizeof(ti)};
        ti.hwnd = st->hwndMain;
        ti.uId = static_cast<UINT_PTR>(i + 1);
        ti.lpszText = const_cast<wchar_t*>(st->kpiTipText[i].c_str());
        SendMessageW(st->hwndKpiTip, TTM_UPDATETIPTEXTW, 0, reinterpret_cast<LPARAM>(&ti));
    }
}
```

##### 2. `TIMER_KPI_ANIM_ID` をオンデマンド起動＆周期 100ms 化（`L26933`, `L27024-27040`）
- `WM_CREATE` (`L26933`) の無条件 `SetTimer(hwnd, TIMER_KPI_ANIM_ID, 60, nullptr);` を削除。
- `SyncKpiAnimTimer(DashboardState* st)` ヘルパーを用意し、`activeRunningCount` が変化した時だけオン／オフする：
```cpp
static void SyncKpiAnimTimer(DashboardState* st) {
    if (!st || !st->hwndMain) return;
    const bool want = (st->activeRunningCount > 0) &&
                      IsWindowVisible(st->hwndMain) && !IsIconic(st->hwndMain);
    if (want == st->kpiAnimTimerActive) return;
    st->kpiAnimTimerActive = want;
    if (want) SetTimer(st->hwndMain, TIMER_KPI_ANIM_ID, 100, nullptr);
    else KillTimer(st->hwndMain, TIMER_KPI_ANIM_ID);
}
```
- `HideToTray` / `RestoreFromTray` / データ更新時に `SyncKpiAnimTimer(st)` を呼ぶ。
- `TIMER_KPI_ANIM_ID` で無効化する矩形も、カード全体ではなく**上部 4px のマーキーストライプ矩形だけ**に絞ると、`DrawKpiCard` の文字計測（`GetTextExtentPoint32W`）とテキスト描画も省けます。

---

### [High] H-4. `NM_CUSTOMDRAW` の色事前計算と非仮想 ListView の仮想化

#### 該当箇所
- `src/gui_dashboard.cpp:9362-9391, 10240-10350, 27823-27985` (`NM_CUSTOMDRAW`)
- `src/gui_dashboard.cpp:2017-2072, 10660-10795, 26824` (`IDC_LIST_PROCS`)
- `src/gui_dashboard.cpp:14292-14345, 15107` (モニターペイン `LlmStreamDlgState::hwndList`)

#### 詳細な修正方法

##### 1. タスクリスト行色の事前計算（1 行 15 回計算 → 配列参照 O(1)）
`DashboardState` に事前計算済みカラー配列を追加：
```cpp
struct PrecomputedRowColor {
    COLORREF bg = 0;
    COLORREF text = 0;
};
std::vector<PrecomputedRowColor> taskRowColors; // taskJobIds と同じ長さ
// NM_CUSTOMDRAW の ITEMPREPAINT -> SUBITEM 間で現在行の計算結果を再利用
int customDrawTaskRowIdx = -1;
COLORREF customDrawTaskBg = 0;
COLORREF customDrawTaskText = 0;
```
- `RefreshTaskQueueData`（およびテーマ／色設定変更時）で各行につき 1 回だけ `TaskRowPaintFor(st, rowIdx, false)`（ブリンクなしベース色）を計算して `taskRowColors[rowIdx]` に格納。
- `IDC_LIST_TASKS` の `NM_CUSTOMDRAW` (`L27831-27851`) を以下に変更：
```cpp
if (lvcd->nmcd.dwDrawStage == CDDS_ITEMPREPAINT) {
    const int idx = static_cast<int>(lvcd->nmcd.dwItemSpec);
    const bool selected = (lvcd->nmcd.uItemState & CDIS_SELECTED) != 0;
    COLORREF bg = g_theme.panel;
    COLORREF fg = g_theme.listText;
    if (selected) {
        bg = g_theme.rowSelected;
    } else if (idx >= 0 && idx < static_cast<int>(st->taskRowColors.size())) {
        bg = st->taskRowColors[idx].bg;
        fg = st->taskRowColors[idx].text;
        if (!st->taskEndBlinkUntil.empty() && idx < static_cast<int>(st->taskJobIds.size()) &&
            IsEndBlinkOn(st, st->taskEndBlinkUntil, st->taskJobIds[idx])) {
            bg = BlendColor(bg, g_theme.accent, 0.6f);
            fg = ListRowTextFor(bg);
        }
    }
    st->customDrawTaskRowIdx = idx;
    st->customDrawTaskBg = bg;
    st->customDrawTaskText = fg;
    lvcd->clrTextBk = bg;
    lvcd->clrText = fg;
    return CDRF_NEWFONT | CDRF_NOTIFYSUBITEMDRAW | CDRF_NOTIFYPOSTPAINT;
}
if (lvcd->nmcd.dwDrawStage == (CDDS_ITEMPREPAINT | CDDS_SUBITEM)) {
    const int idx = static_cast<int>(lvcd->nmcd.dwItemSpec);
    if (idx == st->customDrawTaskRowIdx) {
        lvcd->clrTextBk = st->customDrawTaskBg;
        lvcd->clrText = st->customDrawTaskText;
    }
    return CDRF_NEWFONT;
}
```
これで `ApplyRowSaturation`（浮動小数点 HSL 変換）や `JobKindBaseColor`（14 回文字列比較）が `WM_PAINT` 中に **0 回** になります。`IDC_LIST_PROCS` (`L27950-27985`) にも同じ `CDDS_ITEMPREPAINT` → `SUBITEM` キャッシュを適用します。

##### 2. プロセスリスト (`IDC_LIST_PROCS`) の `LVS_OWNERDATA` 化
- `L26825` のウィンドウスタイルに `LVS_OWNERDATA` を追加。
- `RefreshDashboardData` (`L10660-10795`) の `ListView_DeleteItem` / `ListView_InsertItem` / `ListView_SetItem` / `ListView_SetItemText` ループを削除し、`st->procDisplayRows`（フラットな `std::wstring` 配列 `[row * 14 + col]`）と `st->procDisplayIds`（`std::vector<int>`）を構築して `ListView_SetItemCountEx(st->hwndList, count, LVSICF_NOSCROLL)` + 変更行のみ `ListView_RedrawItems`（または `InvalidateRect`）に統一。
- `WM_NOTIFY` (`IDC_LIST_PROCS`) に `LVN_GETDISPINFOW` ハンドラを追加し、選択・右クリック・ダブルクリック・インフォチップの `lParam` 参照を `st->procDisplayIds[item]` 参照に変更（`LVIF_PARAM` は `LVS_OWNERDATA` では保持されないため）。
- 同様に `LlmStreamDlgState::hwndList`（`L15107`, `RebuildMonitorList` `L14292`）も `LVS_OWNERDATA` 化し、`ListView_DeleteAllItems` + 全件 `InsertItem` を廃止します。

##### 3. `FetchProcessSnapshotsIpc` の差分マージ最適化（`src/gui_dashboard.cpp:2017-2072`）
- `g_procCache` に `nlohmann::json` と並べて `ProcessSnapshot` 自体を保持（`struct CachedProc { nlohmann::json raw; ProcessSnapshot snap; };`）し、delta 受信時は `resp["changed"]` に含まれるプロセス ID に対してだけ `ProcessSnapshotFromJson` を再適用します。

---

## 4. Medium / Low 指摘の具体的な修正方法

### [Medium] M-1. `BuildVirtualRowsJson` のリビジョンキャッシュ化
- **箇所**: `src/bt_manager.h`, `src/bt_manager.cpp`, `src/ipc_server.cpp:283-430, 3752`
- **修正方法**:
  1. `BtManager` に `std::atomic<uint64_t> stateRev_{1};` を追加し、ツリーの作成・状態変化・ノード進行・完了・キャンセル・削除のたびに `stateRev_.fetch_add(1, std::memory_order_release);` する。アクセサ `uint64_t StateRevision() const` を公開。
  2. `src/ipc_server.cpp` の `VirtualRowTracker` に `uint64_t lastBtStateRev = 0;` と `uint64_t lastDirVersion = 0;` を持たせる。
  3. `action == "taskqueue_changes"` (`L3752`) で、`btm_->StateRevision() == g_virtualRows.lastBtStateRev` かつ `tqm_.DirectionVersion() == g_virtualRows.lastDirVersion` かつ `virtualSince == g_virtualRows.rev` なら、**`BuildVirtualRowsJson` を呼ばずに** `"virtual":{"rev":<rev>,"rows":[],"removed":[]}` を即返却する。

### [Medium] M-2. `BuildTaskDisplayRows` (`src/task_lineage_view.h`) のポインタ参照化・O(K log K) 化
- **箇所**: `src/task_lineage_view.h:158-216, 394-1120, 1980-2040`
- **修正方法**:
  1. **`TaskMeta::jobs` と `DirMeta::realJobs` を `std::vector<const nlohmann::json*>` に変更**: 入力 `const std::vector<nlohmann::json>& jobs` は呼び出し中ずっと有効なので、内部グルーピング・ソート・`ComputeImplicitTaskState`・`ComputeRunningTimeLeft` では一切コピーせずポインタのみを扱う。
  2. **`TaskDisplayRow::jobJson` を `const nlohmann::json*` または必要フィールド抽出へ**: `TaskDisplayRow` に巨大 JSON をコピーせず、`jobIndex`（入力配列インデックス）を持たせるか、フォーマットに必要な軽量フィールドだけ格納する。
  3. **`DirectionChildrenForDisplay` (`L190-209`) の O(K log K) 化**:
     - `created_at` をループ前に `std::vector<std::string> createdAt(real.size())` へ 1 回だけ抽出。
     - `indegree[i] == 0` のノードを `std::priority_queue`（`(createdAt[i], i)` 降順）で管理し、毎回全走査する 2 重ループを O(K log K + E) に変更。
  4. **`InitializeTaskExpandedOverrides` と `BuildTaskDisplayRows` の統合**: 冒頭で同じ `supersedesMap` / `explicitTaskMap` を 2 回作っているため、`BuildTaskDisplayRows` 側で `expandedOverrides` の未登録キーを補完する形に 1 パス化。
  5. **`FilterTaskDisplayRows` (`L1993-2009`) の 1 パス化**: `std::vector<bool> directMatch(input.size())` に 1 回目の判定結果を保存し、2 回目の `TaskDisplayRowMatchesQuery` 呼び出しを削除。また `query` の小文字化をループ外で 1 回だけ行う。

### [Medium] M-3. `taskqueue_changes` 内の `tasks` / `directions` 差分活用と `IpcServer` スレッドプール化
- **箇所**: `src/gui_dashboard.cpp:2590-2690`, `src/ipc_server.cpp:610-650`
- **修正方法**:
  1. **`DashboardDataFetchThread` の無駄な `task_list` / `direction_list` 廃止**:
     - `TaskQueueChanges` (`src/taskqueue.cpp:5963-6015`) はすでに変更された `tasks` と `directions` を返しているため、`DashboardApplyChanges` で `resp["tasks"]` / `resp["directions"]` を `st->fetchedTasks` / `st->fetchedDirections` へそのまま `DashboardUpsertJson` する。
     - 削除されたタスク／指示の反映用に、`TaskQueueManager` に `taskTombstones_` / `dirTombstones_` を追加して `removed_tasks` / `removed_directions` を返すか、`since_version` が変わった時だけ `task_list` / `direction_list` を呼ぶ（現状のように `taskqueue_changes` が `jobs:[]` でも毎回追加で 2 往復 IPC しない）。
  2. **`IpcServer` の固定スレッドプール化 (`src/ipc_server.cpp:620-635`)**:
     - `std::thread([this, hPipe]{ HandleClient(hPipe); }).detach();` をやめ、ワーカー 8 本＋ `std::queue<HANDLE>` + `std::condition_variable` のスレッドプールで処理する（毎リクエストの OS スレッド生成・破棄オーバーヘッドと、負荷スパイク時のスレッド爆発を防止）。
     - さらにクライアント側 (`src/ipc_client.cpp`) でも、同一 `HANDLE` 上で複数リクエストを連続送受信できる永続接続（keep-alive パイプ）をバックグラウンドワーカー用に 1 本保持すれば、毎秒の `CreateFileW` / `CreateNamedPipeW` / `CloseHandle` オーバーヘッドもゼロにできる。

### [Medium] M-4. `LayoutControls` の `BeginDeferWindowPos` 化・`SaveShellConfig` デバウンス・`UsagePanel` GDI キャッシュ
- **箇所**: `src/gui_dashboard.cpp:10824-10915, 11116-11410, 23240-23596`
- **修正方法**:
  1. **`LayoutControls` (`L11116-11410`)**: ツールバー・リスト・キャプション検索ボタン群の `MoveWindow(..., TRUE)` を `HDWP hdwp = BeginDeferWindowPos(32);` 〜 `DeferWindowPos(..., SWP_NOZORDER | SWP_NOACTIVATE)` 〜 `EndDeferWindowPos(hdwp);` で 1 回のウィンドウ配置トランザクションにまとめる。
  2. **`SaveShellConfig` デバウンス (`L10873`, `L5002`, `L5012`)**:
     - `TIMER_SAVE_CONFIG_ID = 12`（500ms ワンショットタイマー）を追加し、`ScheduleSaveShellConfig(st)` は `SetTimer(st->hwndMain, TIMER_SAVE_CONFIG_ID, 500, nullptr)` だけ呼ぶ。`WM_CLOSE` / `WM_DESTROY` で保留分を即時フラッシュ。これにより `WM_SIZE` やヘッダドラッグ中の同期ファイル書込＋IPC を排除。
  3. **`MeasureTaskFitColumns` (`L10824-10847`)**: `rowCount` が大きいときは最大先頭 100 行のサンプリング（または `GetTextExtentPoint32W` を 1 つの `HDC` + `hFontTaskList` でまとめて計測し、`LVM_GETSTRINGWIDTH` メッセージ送信をゼロにする）。
  4. **`UsagePanel` バックバッファ再利用＋GDI キャッシュ (`L23240-23596`)**:
     - `DashboardState` に `HDC usageDc; HBITMAP usageBmp; HGDIOBJ usageOldBmp; int usageW, usageH;` を持たせ、`DrawDashboardCanvas` と同様にサイズ変更時のみ再生成（`WM_DESTROY` で解放）。
     - `DrawUsagePanel` / `DrawTaskGanttPane` 内の全 `CreateSolidBrush` / `CreatePen` を `CachedSolidBrush` / `CachedPen` に置換する。

### [Medium] M-5. `PersistLastRevLocked()` のバッチ化
- **箇所**: `src/taskqueue.cpp:3607-3617`
- **修正方法**:
  - `TaskQueueManager` に `bool revDirty_ = false;` と `uint64_t lastRevPersistTickMs_ = 0;` を追加。
  - `BumpRevLocked()` は `++currentRev_; revDirty_ = true;` のみとし、実際の `PersistLastRevLocked()` は ① `SaveQueue()` 実行時、② スケジューラティック（1 秒ごと）で `revDirty_` が立っている時、③ `Stop()` / デストラクタでのシャットダウン時に実行する（万一クラッシュしても `InitRevLocked()` が各ジョブ・タスク・指示の `maxRev` から復元する仕組みが `L3596-3605` に既にあるため、整合性は壊れない）。

### [Low] M-6. Web UI ダッシュボードのリスト最適化（補足）
- **箇所**: `src/webui/app.js:1200-1420` (`renderTaskQueueTable`)
- **修正方法**:
  - ネイティブ GUI と同様に、完了済みタスク／ジョブの表示上限（既定 30 件 + 「さらに 20 件表示」ボタン）を導入し、DOM ノード総数を常に数百行以内に抑える。
  - データ未変更時（`rev` および展開状態・検索クエリが同一）は `renderTaskQueueTable()` を早期 return して `innerHTML` 全置換を防ぐ。

---

## 5. 段階的な修正ロードマップ

影響の大きさと修正コスト・安全性のバランスから、以下の 3 段階で進めることを推奨します。

### Phase 1: フリーズ即時解消（最優先・数時間で実施可能）
**目標**: 「ウインドウを掴んで移動できない」症状とリスト操作時のフリーズを即日解消する。

1. **[C-2 ステップ 1-2]** `DirectionStore` / `TaskStore` の `Get`/`Exists`/`All`/`Version`/`MaxRev`/`SinceRev` から `ReloadExternalLocked()` を削除し、`FindFirstChangeNotificationW` + `FindFirstFileExW` を導入。
2. **[C-1 ステップ 1-2]** `ListViewSubclassProc` に `ListScrollSubState` + `ShouldRepaintThemedScrollBars` を導入し、`DrawListRowSeparator` を `lvcd->nmcd.rc` + `CachedPen` へ変更。
3. **[C-3 ステップ 1-3]** `DashboardWndProc` に `WM_ENTERSIZEMOVE` / `WM_EXITSIZEMOVE` を追加、`DrawDashboardCanvas` から `FetchTaskQueueCountsIpc` と `UpdateKpiTooltips` を削除、`RefreshTaskQueueData` L9924 の `FetchProcessSnapshotIpc` を `st->allSnapshots` 参照へ変更。
4. **[H-3 ステップ 2]** `TIMER_KPI_ANIM_ID` を `activeRunningCount > 0` 限定の 100ms オンデマンド起動に変更。

### Phase 2: リスト描画・更新パイプラインの抜本高速化
**目標**: ジョブ 1,000 件・プロセス 200 件・実行中複数並列でも UI スレッド負荷を常時 1ms 未満に抑える。

1. **[H-1]** `RefreshTaskQueueData` の `.dump()` / `parse()` 往復全廃、`TaskQueue*DisplayJson` 導入、実行中カウントダウン局所更新、Triage 更新順修正、`AnalyzeStateForHint` O(1) 化、`Gantt` キャッシュ化。
2. **[H-2]** `TaskOwnerUsageForJob` のバックグラウンド移管、`taskUsageSettleUntil` のジョブ単位化、不在ファイル負キャッシュ導入。
3. **[C-3 ステップ 4]** `RefreshDashboardData` の全定期ポーリング IPC（`list`, `triage_list`, `taskqueue_counts`, `chat_status`, `memory_storage_stats`, `usage`, `engine_health`）を `DashboardDataFetchThread` へ統合し、UI スレッドの定期 IPC を 0 にする。
4. **[H-4]** `NM_CUSTOMDRAW` の色事前計算（15 重複排除）と、`IDC_LIST_PROCS`・モニターペインの `LVS_OWNERDATA` 化、`FetchProcessSnapshotsIpc` の差分マージ最適化。
5. **[M-4]** `LayoutControls` の `BeginDeferWindowPos` 化、`SaveShellConfig` の 500ms デバウンス、`UsagePanel` のバックバッファ再利用＋GDI キャッシュ。

### Phase 3: コア・IPC スケーラビリティ改善
**目標**: 長期運用（タスク数千・指示数千・BT 多数）でもコア側 CPU・レイテンシを一定に保つ。

1. **[C-2 ステップ 3]** `DirectionList` / `TaskList` / `TaskQueueChanges` に `StateEvalIndex` を導入（O(D×J + D²) → O(J + D + T)）。
2. **[M-1]** `BtManager::stateRev_` 導入による `BuildVirtualRowsJson` の差分スキップ。
3. **[M-2]** `BuildTaskDisplayRows` のポインタ参照化・O(K log K) 化・`FilterTaskDisplayRows` の 1 パス化。
4. **[M-3, M-5]** `taskqueue_changes` 内の `tasks`/`directions` 差分活用、`IpcServer` の固定スレッドプール化、`PersistLastRevLocked` のバッチ化。
5. **[M-6]** Web UI の完了済み件数制限＋差分スキップ。

---

## 6. 計測・検証方法と合格基準

本リポジトリには既存の計測基盤があります：
- **GUI 処理時間ログ**: `HANCHO_PERF_OUT=<csv_path>`（`src/gui_dashboard.cpp:1375-1413` `PerfOutScope`）
- **IPC トラフィックログ**: `HANCHO_IPC_TRAFFIC_LOG=<log_path>`（`src/ipc_client.cpp:375-391`）

### 追加すべき計測プローブ（Phase 1 前後比較用）
- GUI 側: `RefreshTaskQueueData`, `DrawDashboardCanvas`, `PaintThemedListScrollBars`（1 秒あたりの呼出回数カウンタ）, `WM_PAINT`
- コア側: `DirectionStore::ReloadExternalLocked`, `TaskStore::ReloadExternalLocked`, `DirectionList`, `TaskList`, `TaskQueueChanges`, `BuildVirtualRowsJson`

### 回帰テストチェックリスト
- `taskqueue_smoke.exe`: 外部編集リロードテスト（`tests/taskqueue_smoke.cpp:5957` 付近）が `FindFirstChangeNotificationW` 導入後も即座に検知してパスすること。
- 大量データ負荷テスト（タスク 100 / 指示・カード 500 / ジョブ 1,000 / プロセス 100、うち実行中 3 件）を作成し、以下を検証：

| 指標 | 目標値 |
|---|---|
| ウインドウのタイトルバー掴み・連続ドラッグ | 引っかかり 0 回（60fps 追従、`WM_ENTERSIZEMOVE` 中の UI スレッド停止 0ms） |
| タスクリスト・プロセスリストのホイールスクロール | 引っかかり 0 回、`PaintThemedListScrollBars` 呼出はスクロール／`WM_NCPAINT` 時のみ |
| UI スレッド 1 メッセージ処理時間 (P99) | **< 16 ms**（`WM_PAINT` は **< 4 ms**、定期 IPC **0 回**） |
| コア側 `direction_list` / `task_list` / `taskqueue_changes` (P99) | 変更あり **< 10 ms**、変更なし **< 1 ms**（`ReloadExternalLocked` 0 syscall） |
| ダッシュボード CPU 使用率（表示中・実行中ジョブあり） | **< 2%**（アイドル時 **< 0.3%**） |
| タスクマネージャーの GDI オブジェクト数 | 10 分間の操作・スクロール・移動後も増加なし（一定値で安定） |
