#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <d2d1.h>
#include <dwrite.h>

#include "TerminalBuffer.h"
#include "TerminalEmulator.h"
#ifndef PC_WCSP_ONLY
#include "ConPtySession.h"
#endif
#include "ImageManager.h"
#include "wcsp/iterminal_io.h"
#include "wcsp/protocol.h"

#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

// Posted by the ConPTY reader thread to deliver output on the UI thread.
#define WM_TERMINAL_OUTPUT (WM_USER + 200)

// Posted by the WCSP receiver thread when the server reports an applied size.
// lParam is a heap-allocated wcs::ResizedInfo owned by the window procedure.
#define WM_TERMINAL_RESIZED (WM_USER + 201)

// Sent to parent window to report taskbar progress (lParam = 0–10000, or -1 to clear).
#define WM_TERMINAL_PROGRESS (WM_USER + 299)

#ifndef WM_DPICHANGED
#define WM_DPICHANGED 0x02E0
#endif

// ---------------------------------------------------------------------------
// TerminalView
//
// A self-contained Win32 child window that embeds a full terminal emulator.
// Rendering uses Direct2D / DirectWrite (matching Ecode's existing pipeline).
//
// Usage:
//   TerminalView* tv = new TerminalView();
//   HWND hwnd = tv->Create(parentHwnd);
//   tv->StartSession(L"powershell.exe", {});
// ---------------------------------------------------------------------------
class TerminalView {
public:
    TerminalView();
    ~TerminalView();

    // Create the child HWND (hidden by default).  Returns nullptr on failure.
    HWND Create(HWND parent);

    // Install a remote I/O backend (WCSP RemoteSession). Must be called before
    // StartRemote(). The default backend is the in-process ConPTY session.
    void SetRemoteIo(std::unique_ptr<ITerminalIo> io);

#ifndef PC_WCSP_ONLY
    // Lazy-start the ConPTY session.  Safe to call multiple times.
    bool StartSession(
        const std::wstring& shell = L"powershell.exe",
        UINT codePage = CP_UTF8,
        const std::vector<std::pair<std::wstring,std::wstring>>& extraEnv = {});
#endif

    // Lazy-start the remote session. `target` is the WCSP shell field, e.g.
    // L"attach:42" or L"powershell".
    bool StartRemote(const std::wstring& target, std::wstring* error = nullptr);

    // Server-side job id of the remote session (0 when unknown).
    uint32_t RemoteJobId() const { return remoteIo_ ? remoteIo_->JobId() : 0; }

    // Sends a WCSP CLOSE frame so the server ends a spawned session. A plain
    // close only detaches and keeps the session for reconnect.
    void TerminateRemoteSession();

    bool IsStarted() const {
#ifdef PC_WCSP_ONLY
        return remoteIo_ ? remoteIo_->IsRunning() : false;
#else
        return remoteIo_ ? remoteIo_->IsRunning() : session_.IsRunning();
#endif
    }
    HWND Hwnd()      const { return hwnd_; }
#ifdef PC_WCSP_ONLY
    HANDLE GetProcessHandle() const { return nullptr; }
    DWORD ProcessId() const { return 0; }
    std::wstring LastError()  const {
        return remoteIo_ ? remoteIo_->LastError() : L"";
    }
#else
    HANDLE GetProcessHandle() const { return remoteIo_ ? nullptr : session_.GetProcessHandle(); }
    DWORD ProcessId() const { return remoteIo_ ? 0 : session_.ProcessId(); }
    std::wstring LastError()  const {
        return remoteIo_ ? remoteIo_->LastError() : session_.LastError();
    }
#endif
    std::wstring Title()      const { return title_; }

#ifndef PC_WCSP_ONLY
    void SetWorkingDirectory(const std::wstring& cwd) { session_.SetWorkingDirectory(cwd); }
#else
    void SetWorkingDirectory(const std::wstring&) {}
#endif
    void SetOutputObserver(std::function<void(const char*, size_t)> cb) { onOutputObserver_ = std::move(cb); }

    // Extract rendered screen + scrollback lines from TerminalBuffer
    std::wstring ExtractScreenText(int maxLines = 0) const;
    std::wstring ExtractLastNonEmptyLine() const;

    // Taskbar progress via ITaskbarList3 (requires CoInitializeEx).
    void setProgressCallback(std::function<void(float)> cb) {
        onProgress_ = std::move(cb);
        emulator_.setProgressCallback(onProgress_);
    }

    // Called from parent's WM_SIZE handler.
    void MoveAndResize(int x, int y, int w, int h);

    // Send raw text/bytes to the PTY.
    void SendInput(const std::string& utf8);
    void SendInput(const std::wstring& text);

    // Clipboard helpers for the standalone terminal client's Edit menu.
    void CopySelection();
    void PasteClipboard();
    bool HasSelection() const;

    // Scrollback budget: the effective history line cap is the smaller of
    // maxLines and what fits in maxBytes (0 = no byte limit). Applied again
    // whenever the terminal is resized.
    void SetScrollbackBudget(int maxLines, size_t maxBytes);

    // Window class name for RegisterClassEx
    static constexpr const wchar_t* kClassName = L"EcodeTerminalView";
    static bool RegisterWindowClass(HINSTANCE hInst);

private:
    // Win32 window procedure (dispatches to instance method)
    static LRESULT CALLBACK WndProcStatic(HWND, UINT, WPARAM, LPARAM);
    LRESULT WndProc(HWND, UINT, WPARAM, LPARAM);

    // Message handlers
    LRESULT OnCreate(HWND hwnd);
    void    OnDestroy();
    void    OnSize(int w, int h);
    void    OnRemoteResized(const wcs::ResizedInfo& info);
    void    ReassertSize();
    void    OnPaint();
    void    OnKeyDown(WPARAM vk, LPARAM lParam);
    void    OnChar(wchar_t ch);
    void    OnMouseWheel(int delta);
    void    OnTerminalOutput(const char* data, size_t len);

    // Backend-agnostic PTY operations (local ConPtySession or remote WCSP).
    void PtyWrite(const void* data, size_t len);
    void PtyWriteFront(const void* data, size_t len);
    void PtyResize(int cols, int rows);
    bool PtyIsRunning() const;

    // Rendering
    bool EnsureRenderTarget();
    void ReleaseRenderTarget();
    bool CreateTextFormats();
    void UpdateMetrics();
    float ScalePx(float value) const { return value * dpiScale_; }
    float ScrollBarWidth() const { return kScrollBarWidth * dpiScale_; }
    // Cells that fit in a w x h pixel client area (the scroll bar strip is
    // excluded because OnPaint clips it away). False when metrics are not ready.
    bool GridSizeFor(int w, int h, int& cols, int& rows) const;
    void DrawCell(ID2D1RenderTarget* rt, int row, int col,
                  const TerminalCell& cell, bool isCursor, bool cursorVisible,
                  bool isSelected = false);
    ID2D1SolidColorBrush* GetBrush(const TermColor& c, float alpha = 1.0f);
    D2D1_COLOR_F ToD2DColor(const TermColor& c, float alpha = 1.0f);

    // VT key encoding
    std::string EncodeKey(WPARAM vk, bool ctrl, bool shift, bool alt);

    // Clipboard
    void PasteFromClipboard();
    void OnContextMenu(int screenX, int screenY);

    // Mouse selection
    void OnLButtonDown(int px, int py);
    void OnMouseMove(int px, int py);
    void OnLButtonUp();
    void BufferCoordFromPoint(int px, int py, int& outRow, int& outCol) const;
    bool IsSelected(int logRow, int col) const;
    void CopySelectionToClipboard() const;

    // Mouse
    void SendMouseWheelToPty(int direction, int px, int py); // direction: +1=up -1=down
    void SendMouseClickToPty(int button, int px, int py, bool release);

    // Scrollback
    void ApplyScrollbackBudget();
    int scrollbackMaxLines_ = 100000;
    size_t scrollbackMaxBytes_ = 0;
    static constexpr int kScrollBarWidth = 8;
    int  scrollOffset_ = 0;  // lines scrolled back (0 = bottom)
    int  maxScrollOffset_ = 0; // cached historyLineCount at last paint
    bool scrolledBack_ = false; // true when scrollOffset_ > 0
    void ScrollBy(int lines);
    void ScrollToBottom();
    int  VisibleRows() const;
    void DrawScrollBar(ID2D1RenderTarget* rt);
    void DrawScrollIndicator(ID2D1RenderTarget* rt, const RECT& clientRc);

    // Cursor blink
    void StartCursorTimer();
    void StopCursorTimer();

    // --- OSC 1337 image handlers ---
    void OnImageData(const std::vector<uint8_t>& data,
                     int widthPx, int heightPx,
                     bool preserveAspectRatio,
                     const std::wstring& name);
    void OnFileDownload(const std::vector<uint8_t>& data,
                        const std::wstring& name);

    // --- Sixel handler ---
    void OnSixelData(const std::vector<uint8_t>& data);

    // --- state ---
    HWND hwnd_ = nullptr;

    TerminalBuffer  buffer_;
    TerminalEmulator emulator_;
#ifndef PC_WCSP_ONLY
    ConPtySession   session_;
#endif
    std::unique_ptr<ITerminalIo> remoteIo_;

    // D2D / DWrite
    ID2D1Factory*          d2dFactory_  = nullptr;
    ID2D1HwndRenderTarget* renderTarget_= nullptr;
    IDWriteFactory*        dwFactory_   = nullptr;
    IDWriteTextFormat*     textFormat_  = nullptr;

    // cached brush (one at a time — recreated per-draw-call)
    ID2D1SolidColorBrush*  brush_       = nullptr;

    // Cell metrics
    float cellWidth_  = 8.0f;
    float cellHeight_ = 16.0f;
    float baseline_   = 12.0f;

    // Window DPI scale (physical pixels per DIP). The render target is created
    // at 96 DPI so Direct2D units are physical pixels; text formats are scaled
    // by this factor.
    float dpiScale_ = 1.0f;

    // Set when another WCSP client changed the PTY size. The next focus or
    // keystroke re-asserts this window's size (last-active-client-wins).
    bool sizeMismatch_ = false;

    // Cursor blink
    bool   cursorBlink_   = true;   // current visible state (true = visible; starts visible so cursor shows at startup)
    UINT_PTR cursorTimer_ = 0;

    // Synchronized output (?2026): repaint deadline while updates are batched.
    ULONGLONG syncSinceTick_ = 0;
    UINT_PTR  syncTimer_     = 0;

    // Output mutex (reader thread → UI thread via PostMessage; no lock needed,
    // but we need one for the chunk pointer lifetime)
    std::mutex outputMutex_;

    // Code page for MultiByteToWideChar/WideCharToMultiByte (from settings.ini / --codepage)
    UINT codePage_ = CP_UTF8;

    // Hyperlink config (from settings.ini [Terminal] section)
    bool clickToOpenHyperlink_ = true;
    int  hyperlinkModifier_    = 3;     // 0=Ctrl, 1=Alt, 2=Shift, 3=no modifier
    std::wstring hyperlinkOpenCommand_; // empty = ShellExecuteW, else {url} template

    // Tooltip for hyperlinks
    HWND tooltip_ = nullptr;
    bool tooltipActive_ = false;
    std::wstring tooltipText_;

    // Is there a hyperlink at the given client-area point?
    bool IsHyperlinkAt(int px, int py) const;

    // Selection state
    bool selecting_    = false;
    int  selAnchorRow_ = -1;
    int  selAnchorCol_ = -1;
    int  selEndRow_    = -1;
    int  selEndCol_    = -1;

    // IME インライン入力
    std::wstring     imeComposition_;   // 変換中の文字列（空 = 非アクティブ）
    std::vector<BYTE> imeCompAttr_;     // 各文字の属性（ATTR_INPUT/ATTR_CONVERTED）
    bool             imeActive_ = false;
    int              imeShift_ = 0;     // 編集中の右シフト量（セル単位）

    // OSC 1337 image manager
    ImageManager* imageManager_ = nullptr;

    // Progress callback (OSC 9;4)
    std::function<void(float)> onProgress_;
    std::function<void(const char*, size_t)> onOutputObserver_;
    std::wstring title_;
    mutable std::mutex bufferMutex_;

    // Partial multi-byte sequence buffer (跨ぐチャンク間の不完全なマルチバイトシーケンス)
    std::string pendingPartial_;

};
