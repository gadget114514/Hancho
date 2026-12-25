# Hancho

## Build

### MSVC ランタイムは静的リンク
- `CMakeLists.txt` で `CMAKE_MSVC_RUNTIME_LIBRARY` を `MultiThreaded`（Debug は `MultiThreadedDebug`）に設定し、VC++ ランタイムを静的リンクしている（`/MT`）。
- そのため `Hancho.exe` / `hancho-cli.exe` は VC++ 再頒布可能パッケージなしで動く。インストーラー（`installer/Hancho.iss`）に `vcruntime140.dll` などを同梱する必要はない。
- リンクする静的ライブラリもすべて `/MT` でビルドすること。`/MD` のライブラリを混ぜると `__imp_strerror` などの未解決シンボルでリンクエラーになる。

### lib/libsixel.lib の作り直し
- `lib/libsixel.lib` は `src/libsixel-windows` から `/MT` でビルドしたもの（同ディレクトリの `CMakeLists.txt` で静的ランタイムを指定済み）。
- 作り直す手順: `src\libsixel-windows\build.bat` を実行し、`src\libsixel-windows\build\Release\libsixel.lib` を `lib\libsixel.lib` にコピーする。
- Release 版しかないため、Debug ビルドでは `LNK4098 (LIBCMT)` の警告が出るが無害。

### バージョン
- バージョンは `CMakeLists.txt` の `project(... VERSION x.y.z)` だけで管理する。C++ の `PC_VERSION`、exe の VERSIONINFO（`src/version_info.rc2`）、インストーラー（`installer/build_installer.cmd` が `/DMyAppVersion` で渡す）はすべてここから決まる。

## ブランチ

- `main`: 開発の本線。次のマイナー版（今は 0.12 系）に向けた変更が入る。2026-12-09 に `dev` をマージ済み。
- `dev`: C/C++ でのアーキテクチャ変更（PTY/端末の WinConsoleServer 分離）から Rust 化までの作業ブランチ。2026-12-09 時点では `main` と同じコミットにある。
- `stable`: 安定版の系統。今は v0.11.2（2026-12-09 に決定）。0.11.x の不具合修正だけを入れ、新機能は入れない（旧系統の末尾は `stable-0.10`（v0.10.16）と `stable-0.9` / タグ `v0.9.47` として保存）。
- 複数のコミットにまたがる作業はトピックブランチ（例: `feature/task-lineage`）で進め、そろってから `main` にマージする。1 コミットで済む小さな修正は `main` に直接入れてよい。
- `stable`（0.11.x）と `main`（0.12 系）はコードが離れていくので、cherry-pick はしない。同じ不具合が両方にあれば、それぞれのブランチの今のコードに合わせて別々に直す。
- 計画や決定事項は `doc/` に Markdown で残す（例: `doc/task-lineage-plan.md`）。

## コードレビュー

- `src/` を変更したら、コミットやマージの前に必ず `doc/code-review-checklist.md`（CR-12〜CR-21）でレビューする。差分に当たる観点を選び、判定と根拠を表で報告する。
- レビューを頼まれたとき（`/code-review` を含む）も、同じ一覧を使う。

## リリース

「version x.y.z でリリース」「リリースして」と言われたら、以下を確認を挟まず最後まで順に実行する（この依頼自体が commit、リリース元ブランチへの push、インストール、GitHub リリース公開の許可にあたる）。途中で失敗したら、そこで止めて報告する。

### リリース元ブランチとバージョン
- 「stable でリリース」と言われたとき、または指定されたバージョンが `stable` の系統（今は 0.11.x）のときは、`stable` から出す。それ以外は `main` から出す。以下の `<branch>` はこのリリース元ブランチを指す。
- バージョンの指定がなければ、`<branch>` の `CMakeLists.txt` にある現在のパッチ番号を 1 上げる。
- `<branch>` に切り替えてから始める。未コミットの変更が別ブランチの作業らしいときは、切り替える前に止めて確認する。

### 手順
1. **事前確認**: `git fetch` して `<branch>` が `origin/<branch>` より遅れていないこと、タグ `vx.y.z` がまだないことを確認する。未コミットの変更はリリースに含める。ただし内容を確認し、無関係なファイルや一時ファイルは含めない（`git add -A` は使わない）。
2. **バージョンとノート**:
   - `CMakeLists.txt` の `project(... VERSION x.y.z)` を更新する。
   - `README.md` と `README-ja.md` にはリリースノートを載せない（v0.10.15 以前は `doc/release-notes.md` / `doc/release-notes-ja.md` に分離済み、v0.11.0 以降は `doc/releases/` と GitHub Release に記載する）。
   - `<branch>` 上の前回のタグ以降の変更から `doc/releases/vx.y.z.md` を書く（英語と日本語の両方を入れる）。
   - これらのファイルは改行コードを保って編集する（`sed -i` は全行の改行を変えることがあるので使わない）。
3. **ビルド**: `cmake --build build --config Release --target Hancho HanchoCore HanchoChat HanchoTerm WinConsoleServer wct hancho-cli` を実行し、`build\Release\hancho-cli.exe --version` が `x.y.z` を返すことを確認する。
4. **コミットと push**: 変更をコミットして `git push origin <branch>` する。
5. **パッケージ**:
   - `dist\Hancho-vx.y.z-win64\` を新しく作り、次をコピーする: `build\Release` の `Hancho.exe`、`HanchoCore.exe`、`HanchoChat.exe`、`HanchoTerm.exe`、`WinConsoleServer.exe`、`hancho-cli.exe`、`wct.exe`、`conpty.dll`、`OpenConsole.exe`、およびルートの `LICENSE`、`README.md`、`README-ja.md`、`doc\`、`tools\`、`skills\`。
   - PowerShell の `Compress-Archive -Path <そのフォルダ> -DestinationPath dist\Hancho-vx.y.z-win64.zip` で zip を作る。
   - `installer\build_installer.cmd` で `dist\Hancho-vx.y.z-win64-setup.exe` を作る。
6. **GitHub リリース**: `gh release create vx.y.z <setup.exe> <zip> --target <branch> --title "Hancho vx.y.z" --notes-file doc/releases/vx.y.z.md` を実行し、タグが push したコミットを指していること、アセットが 2 つあることを確認する。
   - 公開済みのリリースにもっと新しいバージョンがあるとき（例: 0.10.0 の公開後に 0.9.44 を出すとき）は `--latest=false` を付け、「Latest」を奪わないようにする。
7. **インストール**: setup.exe を `/VERYSILENT /SUPPRESSMSGBOXES /NORESTART /NOCLOSEAPPLICATIONS /LOG=dist\install-x.y.z.log` で実行する。終了コードが 0 で、`%LOCALAPPDATA%\Programs\Hancho\hancho-cli.exe --version` が `x.y.z` を返すことを確認する。
   - ダッシュボードが起動中だとインストーラーは終了コード 1 で中止する。動作中のジョブを巻き込むおそれがあるので、ダッシュボードは勝手に閉じない。閉じてもらうよう頼み、閉じたら再実行する。
8. **stable からのリリースの後始末**: 同じ不具合が `main` にもあれば、`main` 側は別に直す（cherry-pick はしない）。`doc/releases/vx.y.z.md` を `main` にも残す必要がある場合はコピーしてコミットする（`README.md` / `README-ja.md` は更新しない）。終わったら元のブランチに戻る。

最後に、各手順の結果とリリースの URL を報告する。画面で確認していない変更があれば、そのことも伝える。
