#include "win_console_server/wcs_gui.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>
#include <commctrl.h>
#include <shellapi.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

namespace wcs_server {
namespace {

constexpr wchar_t kWcsGuiWndClass[] = L"HanchoWinConsoleServerGuiClass";
constexpr UINT kTrayIconId = 1;
constexpr UINT kWmTray = WM_APP + 101;
constexpr UINT_PTR kTimerStopPoll = 1;
constexpr UINT_PTR kTimerRefresh = 2;

enum {
    IDC_STATIC_ENDPOINT = 1001,
    IDC_EDIT_TOKEN_DISPLAY = 1002,
    IDC_BTN_COPY_TOKEN = 1003,
    IDC_STATIC_ENDPOINT_PATH = 1004,
    IDC_LIST_SESSIONS = 1005,
    IDC_BTN_REFRESH = 1006,
    IDC_BTN_KILL_SESSION = 1007,
    IDC_BTN_OPEN_TERM = 1008,
    IDC_CHK_REMOTE = 1009,
    IDC_EDIT_PORT = 1010,
    IDC_EDIT_TOKEN_CFG = 1011,
    IDC_BTN_REGEN_TOKEN = 1012,
    IDC_BTN_SAVE_RESTART = 1013,
    IDC_STATIC_CONNECT = 1014,
    IDM_TRAY_OPEN = 2001,
    IDM_TRAY_OPEN_TERM = 2002,
    IDM_TRAY_EXIT = 2003,
};

std::wstring Utf8ToWide(const std::string& s) {
    if (s.empty()) return {};
    int needed = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (needed <= 0) return {};
    std::wstring w(static_cast<size_t>(needed), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), &w[0], needed);
    return w;
}

std::string WideToUtf8(const std::wstring& w) {
    if (w.empty()) return {};
    int needed = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    if (needed <= 0) return {};
    std::string s(static_cast<size_t>(needed), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), &s[0], needed, nullptr, nullptr);
    return s;
}

std::string ReadFileUtf8(const std::wstring& path) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return {};
    LARGE_INTEGER sz{};
    std::string out;
    if (GetFileSizeEx(h, &sz) && sz.QuadPart > 0 && sz.QuadPart <= 1024 * 1024) {
        out.resize(static_cast<size_t>(sz.QuadPart));
        DWORD readBytes = 0;
        if (!ReadFile(h, &out[0], static_cast<DWORD>(out.size()), &readBytes, nullptr)) {
            out.clear();
        } else {
            out.resize(readBytes);
        }
    }
    CloseHandle(h);
    return out;
}

bool WriteFileAtomicUtf8(const std::wstring& path, const std::string& content) {
    std::wstring tmp = path + L".tmp";
    HANDLE h = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr,
                           CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    DWORD written = 0;
    BOOL ok = WriteFile(h, content.data(), static_cast<DWORD>(content.size()), &written, nullptr);
    FlushFileBuffers(h);
    CloseHandle(h);
    if (!ok || written != content.size()) {
        DeleteFileW(tmp.c_str());
        return false;
    }
    if (!MoveFileExW(tmp.c_str(), path.c_str(),
                     MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        DeleteFileW(tmp.c_str());
        return false;
    }
    return true;
}

const wchar_t* SessionStateLabel(uint8_t state) {
    switch (state) {
        case 0: return L"running";
        case 1: return L"completed";
        case 2: return L"failed";
        case 3: return L"timed_out";
        case 4: return L"idle_timed_out";
        case 5: return L"killed";
        default: return L"unknown";
    }
}

struct GuiState {
    WcsServer* server = nullptr;
    WcsServerConfig* config = nullptr;
    std::atomic<bool>* stopRequested = nullptr;
    HANDLE stopEvent = nullptr;

    HWND hwnd = nullptr;
    HFONT font = nullptr;
    HFONT boldFont = nullptr;
    UINT taskbarCreatedMsg = 0;
    UINT showGuiMsg = 0;
    bool trayAdded = false;

    HWND lblEndpoint = nullptr;
    HWND editTokenDisplay = nullptr;
    HWND btnCopyToken = nullptr;
    HWND lblEndpointPath = nullptr;
    HWND listSessions = nullptr;
    HWND btnRefresh = nullptr;
    HWND btnKill = nullptr;
    HWND btnOpenTerm = nullptr;
    HWND chkRemote = nullptr;
    HWND lblConnect = nullptr;
    HWND editPort = nullptr;
    HWND editTokenCfg = nullptr;
    HWND btnRegenToken = nullptr;
    HWND btnSaveRestart = nullptr;
};

void AddTrayIcon(GuiState* st) {
    if (!st || !st->hwnd) return;
    NOTIFYICONDATAW nid{};
    nid.cbSize = sizeof(nid);
    nid.hWnd = st->hwnd;
    nid.uID = kTrayIconId;
    nid.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
    nid.uCallbackMessage = kWmTray;
    nid.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
    std::wstring tip = L"WinConsoleServer";
    if (st->server && st->server->IsRunning()) {
        wchar_t buf[128]{};
        std::swprintf(buf, 128, L"WinConsoleServer (%s:%u)",
                      Utf8ToWide(st->server->BindHost()).c_str(),
                      static_cast<unsigned>(st->server->Port()));
        tip = buf;
    }
    wcsncpy_s(nid.szTip, tip.c_str(), _TRUNCATE);
    if (Shell_NotifyIconW(st->trayAdded ? NIM_MODIFY : NIM_ADD, &nid)) {
        st->trayAdded = true;
    }
}

void RemoveTrayIcon(GuiState* st) {
    if (!st || !st->hwnd || !st->trayAdded) return;
    NOTIFYICONDATAW nid{};
    nid.cbSize = sizeof(nid);
    nid.hWnd = st->hwnd;
    nid.uID = kTrayIconId;
    Shell_NotifyIconW(NIM_DELETE, &nid);
    st->trayAdded = false;
}

std::vector<std::string> LocalIpv4Addresses() {
    std::vector<std::string> out;
    ULONG size = 16 * 1024;
    std::vector<unsigned char> buf(size);
    auto* addrs = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buf.data());
    ULONG rc = GetAdaptersAddresses(AF_INET,
                                    GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST |
                                        GAA_FLAG_SKIP_DNS_SERVER,
                                    nullptr, addrs, &size);
    if (rc == ERROR_BUFFER_OVERFLOW) {
        buf.resize(size);
        addrs = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buf.data());
        rc = GetAdaptersAddresses(AF_INET,
                                  GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST |
                                      GAA_FLAG_SKIP_DNS_SERVER,
                                  nullptr, addrs, &size);
    }
    if (rc != NO_ERROR) return out;

    for (auto* adapter = addrs; adapter; adapter = adapter->Next) {
        if (adapter->OperStatus != IfOperStatusUp) continue;
        if (adapter->IfType == IF_TYPE_SOFTWARE_LOOPBACK) continue;
        for (auto* ua = adapter->FirstUnicastAddress; ua; ua = ua->Next) {
            const sockaddr* sa = ua->Address.lpSockaddr;
            if (!sa || sa->sa_family != AF_INET) continue;
            char ip[INET_ADDRSTRLEN]{};
            const auto* sin = reinterpret_cast<const sockaddr_in*>(sa);
            if (!inet_ntop(AF_INET, &sin->sin_addr, ip, sizeof(ip))) continue;
            std::string s(ip);
            if (s.rfind("169.254.", 0) == 0) continue;
            if (std::find(out.begin(), out.end(), s) == out.end()) out.push_back(s);
        }
    }
    return out;
}

// Connectable host:port list for the remote listener. A wildcard bind (0.0.0.0 / ::)
// is replaced by this machine's LAN IPv4 addresses; a specific bind address is kept.
std::wstring FormatConnectAddresses(const std::string& bindHost, uint16_t port) {
    std::vector<std::string> hosts;
    if (!bindHost.empty() && bindHost != "0.0.0.0" && bindHost != "::") {
        hosts.push_back(bindHost);
    } else {
        hosts = LocalIpv4Addresses();
        if (hosts.empty()) hosts.push_back("127.0.0.1");
    }
    std::wstring out;
    for (const auto& h : hosts) {
        if (!out.empty()) out += L", ";
        const bool ipv6 = h.find(':') != std::string::npos;
        out += Utf8ToWide(ipv6 ? "[" + h + "]" : h) + L":" + std::to_wstring(port);
    }
    return out;
}

void UpdateConnectAddress(GuiState* st) {
    if (!st || !st->lblConnect) return;
    const bool checked =
        (SendMessageW(st->chkRemote, BM_GETCHECK, 0, 0) == BST_CHECKED);
    if (!checked) {
        SetWindowTextW(st->lblConnect, L"");
        ShowWindow(st->lblConnect, SW_HIDE);
        return;
    }
    bool live = st->server && st->server->IsRunning() && st->server->RemoteEnabled();
    std::string bindHost;
    uint16_t port = 0;
    if (live) {
        bindHost = st->server->BindHost();
        port = st->server->Port();
    } else {
        wchar_t portBuf[32]{};
        GetWindowTextW(st->editPort, portBuf, 32);
        int p = _wtoi(portBuf);
        if (p <= 0 || p > 65535) p = 9139;
        port = static_cast<uint16_t>(p);
    }
    std::wstring text = L"Connect to: " + FormatConnectAddresses(bindHost, port);
    if (!live) text += L"  (after Save && Restart)";
    SetWindowTextW(st->lblConnect, text.c_str());
    ShowWindow(st->lblConnect, SW_SHOW);
}

void UpdateConnectionInfo(GuiState* st) {
    if (!st || !st->server) return;
    std::wstring epText;
    if (st->server->IsRunning()) {
        epText = Utf8ToWide(st->server->BindHost()) + L":" +
                 std::to_wstring(st->server->Port()) +
                 (st->server->RemoteEnabled() ? L"  (Remote enabled)" : L"  (Local only)");
    } else {
        epText = L"Stopped";
    }
    SetWindowTextW(st->lblEndpoint, epText.c_str());

    std::wstring tokW = Utf8ToWide(st->server->Token());
    SetWindowTextW(st->editTokenDisplay, tokW.c_str());
    SetWindowTextW(st->editTokenCfg, tokW.c_str());

    std::wstring epPath = st->server->EndpointPath();
    if (epPath.empty() && st->config) epPath = st->config->endpointPath;
    SetWindowTextW(st->lblEndpointPath, epPath.c_str());

    SendMessageW(st->chkRemote, BM_SETCHECK,
                 st->server->RemoteEnabled() ? BST_CHECKED : BST_UNCHECKED, 0);
    SetWindowTextW(st->editPort, std::to_wstring(st->server->Port()).c_str());
    UpdateConnectAddress(st);

    AddTrayIcon(st);
}

void RefreshSessionsList(GuiState* st) {
    if (!st || !st->listSessions || !st->server) return;
    int selectedId = -1;
    int selIdx = ListView_GetNextItem(st->listSessions, -1, LVNI_SELECTED);
    if (selIdx >= 0) {
        wchar_t idBuf[32]{};
        ListView_GetItemText(st->listSessions, selIdx, 0, idBuf, 32);
        selectedId = _wtoi(idBuf);
    }

    SendMessageW(st->listSessions, WM_SETREDRAW, FALSE, 0);
    ListView_DeleteAllItems(st->listSessions);

    auto sessions = st->server->ListSessions();
    for (size_t i = 0; i < sessions.size(); ++i) {
        const auto& s = sessions[i];
        std::wstring idStr = std::to_wstring(s.id);
        std::wstring stateStr = SessionStateLabel(s.state);
        std::wstring nameStr = Utf8ToWide(s.name);
        std::wstring cmdStr = Utf8ToWide(s.command);

        LVITEMW item{};
        item.mask = LVIF_TEXT | LVIF_PARAM;
        item.iItem = static_cast<int>(i);
        item.lParam = static_cast<LPARAM>(s.id);
        item.pszText = const_cast<LPWSTR>(idStr.c_str());
        int row = ListView_InsertItem(st->listSessions, &item);
        ListView_SetItemText(st->listSessions, row, 1, const_cast<LPWSTR>(stateStr.c_str()));
        ListView_SetItemText(st->listSessions, row, 2, const_cast<LPWSTR>(nameStr.c_str()));
        ListView_SetItemText(st->listSessions, row, 3, const_cast<LPWSTR>(cmdStr.c_str()));
        if (selectedId >= 0 && static_cast<uint32_t>(selectedId) == s.id) {
            ListView_SetItemState(st->listSessions, row,
                                  LVIS_SELECTED | LVIS_FOCUSED,
                                  LVIS_SELECTED | LVIS_FOCUSED);
        }
    }

    SendMessageW(st->listSessions, WM_SETREDRAW, TRUE, 0);
    InvalidateRect(st->listSessions, nullptr, TRUE);
}

void CopyTokenToClipboard(GuiState* st) {
    if (!st || !st->server) return;
    std::wstring tok = Utf8ToWide(st->server->Token());
    if (tok.empty()) return;
    if (!OpenClipboard(st->hwnd)) return;
    EmptyClipboard();
    size_t bytes = (tok.size() + 1) * sizeof(wchar_t);
    HGLOBAL hg = GlobalAlloc(GMEM_MOVEABLE, bytes);
    if (hg) {
        void* p = GlobalLock(hg);
        if (p) {
            memcpy(p, tok.data(), bytes);
            GlobalUnlock(hg);
            SetClipboardData(CF_UNICODETEXT, hg);
        } else {
            GlobalFree(hg);
        }
    }
    CloseClipboard();
}

void LaunchHanchoTerm(GuiState* st) {
    wchar_t exePath[MAX_PATH]{};
    DWORD n = GetModuleFileNameW(nullptr, exePath, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return;
    std::wstring dir(exePath, n);
    size_t slash = dir.find_last_of(L"\\/");
    if (slash == std::wstring::npos) return;
    dir.resize(slash + 1);
    std::wstring termExe = dir + L"HanchoTerm.exe";

    std::wstring epPath = st && st->server ? st->server->EndpointPath() : L"";
    if (epPath.empty() && st && st->config) epPath = st->config->endpointPath;

    std::wstring cmdLine = L"\"" + termExe + L"\"";
    if (!epPath.empty()) {
        cmdLine += L" --endpoint \"" + epPath + L"\"";
    }

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    if (CreateProcessW(termExe.c_str(), &cmdLine[0], nullptr, nullptr, FALSE,
                       0, nullptr, dir.c_str(), &si, &pi)) {
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    } else if (st && st->hwnd) {
        MessageBoxW(st->hwnd,
                    L"Failed to launch HanchoTerm.exe from the WinConsoleServer directory.",
                    L"WinConsoleServer", MB_OK | MB_ICONWARNING);
    }
}

void KillSelectedSession(GuiState* st) {
    if (!st || !st->listSessions || !st->server) return;
    int sel = ListView_GetNextItem(st->listSessions, -1, LVNI_SELECTED);
    if (sel < 0) return;
    wchar_t idBuf[32]{};
    ListView_GetItemText(st->listSessions, sel, 0, idBuf, 32);
    uint32_t sid = static_cast<uint32_t>(_wtoi(idBuf));
    if (sid == 0) return;

    std::string err;
    if (!st->server->KillSession(sid, err)) {
        MessageBoxW(st->hwnd, Utf8ToWide(err).c_str(),
                    L"Kill Session Failed", MB_OK | MB_ICONERROR);
    }
    RefreshSessionsList(st);
}

void SaveAndRestartServer(GuiState* st) {
    if (!st || !st->server || !st->config) return;

    bool newRemote = (SendMessageW(st->chkRemote, BM_GETCHECK, 0, 0) == BST_CHECKED);
    wchar_t portBuf[32]{};
    GetWindowTextW(st->editPort, portBuf, 32);
    int newPortInt = _wtoi(portBuf);
    if (newPortInt < 0 || newPortInt > 65535) {
        MessageBoxW(st->hwnd, L"Port must be between 0 and 65535.",
                    L"Invalid Port", MB_OK | MB_ICONWARNING);
        return;
    }
    uint16_t newPort = static_cast<uint16_t>(newPortInt);

    wchar_t tokBuf[512]{};
    GetWindowTextW(st->editTokenCfg, tokBuf, 512);
    std::string newToken = WideToUtf8(tokBuf);
    if (newToken.empty()) {
        newToken = GenerateWcsToken();
    }

    nlohmann::json j = nlohmann::json::object();
    std::string existing = ReadFileUtf8(st->config->configPath);
    if (!existing.empty()) {
        nlohmann::json parsed = nlohmann::json::parse(existing, nullptr, false);
        if (parsed.is_object()) j = parsed;
    }

    j["remote"] = newRemote;
    j["token"] = newToken;
    if (newRemote) {
        std::string host = "0.0.0.0";
        if (j.contains("host") && j["host"].is_string()) {
            std::string prevHost = j["host"].get<std::string>();
            if (!prevHost.empty() && prevHost != "127.0.0.1") host = prevHost;
        }
        j["host"] = host;
        j["port"] = newPort == 0 ? 9139 : newPort;
        st->config->host = host;
        st->config->port = static_cast<uint16_t>(j["port"].get<int>());
    } else {
        j["local_port"] = newPort;
        st->config->host = "127.0.0.1";
        st->config->port = newPort;
    }
    st->config->remote = newRemote;
    st->config->token = newToken;

    if (!WriteFileAtomicUtf8(st->config->configPath, j.dump(2) + "\n")) {
        MessageBoxW(st->hwnd, L"Failed to save config.json.",
                    L"WinConsoleServer", MB_OK | MB_ICONERROR);
        return;
    }

    st->server->Stop();
    std::string startErr;
    if (!st->server->Start(*st->config, startErr)) {
        MessageBoxW(st->hwnd, Utf8ToWide(startErr).c_str(),
                    L"Restart Failed", MB_OK | MB_ICONERROR);
    }
    UpdateConnectionInfo(st);
    RefreshSessionsList(st);
}

void ShowWindowFromTray(GuiState* st) {
    if (!st || !st->hwnd) return;
    ShowWindow(st->hwnd, SW_SHOW);
    if (IsIconic(st->hwnd)) ShowWindow(st->hwnd, SW_RESTORE);
    SetForegroundWindow(st->hwnd);
    UpdateConnectionInfo(st);
    RefreshSessionsList(st);
}

void ShowTrayContextMenu(GuiState* st) {
    if (!st || !st->hwnd) return;
    POINT pt{};
    GetCursorPos(&pt);
    HMENU menu = CreatePopupMenu();
    if (!menu) return;
    AppendMenuW(menu, MF_STRING, IDM_TRAY_OPEN, L"Open WinConsoleServer");
    AppendMenuW(menu, MF_STRING, IDM_TRAY_OPEN_TERM, L"Open HanchoTerm");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, IDM_TRAY_EXIT, L"Exit WinConsoleServer");
    SetMenuDefaultItem(menu, IDM_TRAY_OPEN, FALSE);
    SetForegroundWindow(st->hwnd);
    TrackPopupMenu(menu, TPM_RIGHTBUTTON, pt.x, pt.y, 0, st->hwnd, nullptr);
    PostMessageW(st->hwnd, WM_NULL, 0, 0);
    DestroyMenu(menu);
}

HWND MakeCtrl(HWND parent, const wchar_t* cls, const wchar_t* text,
              DWORD style, int x, int y, int w, int h, int id, HFONT font) {
    HWND ctrl = CreateWindowExW(0, cls, text, WS_CHILD | WS_VISIBLE | style,
                                x, y, w, h, parent,
                                reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)),
                                GetModuleHandleW(nullptr), nullptr);
    if (ctrl && font) {
        SendMessageW(ctrl, WM_SETFONT, reinterpret_cast<WPARAM>(font), TRUE);
    }
    return ctrl;
}

void InitControls(HWND hwnd, GuiState* st) {
    st->font = CreateFontW(-14, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                           DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                           CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, L"Segoe UI");
    st->boldFont = CreateFontW(-14, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE,
                               DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                               CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, L"Segoe UI");

    int x = 14;
    int y = 12;
    MakeCtrl(hwnd, L"STATIC", L"Connection Info", 0, x, y, 200, 20, 0, st->boldFont);
    y += 24;
    MakeCtrl(hwnd, L"STATIC", L"Endpoint:", 0, x, y + 2, 85, 20, 0, st->font);
    st->lblEndpoint = MakeCtrl(hwnd, L"STATIC", L"", SS_LEFT, x + 90, y + 2, 480, 20, IDC_STATIC_ENDPOINT, st->font);
    y += 26;
    MakeCtrl(hwnd, L"STATIC", L"Token:", 0, x, y + 3, 85, 20, 0, st->font);
    st->editTokenDisplay = MakeCtrl(hwnd, L"EDIT", L"", WS_BORDER | ES_AUTOHSCROLL | ES_READONLY,
                                    x + 90, y, 360, 24, IDC_EDIT_TOKEN_DISPLAY, st->font);
    st->btnCopyToken = MakeCtrl(hwnd, L"BUTTON", L"Copy Token", BS_PUSHBUTTON,
                                x + 458, y - 1, 110, 26, IDC_BTN_COPY_TOKEN, st->font);
    y += 30;
    MakeCtrl(hwnd, L"STATIC", L"Endpoint File:", 0, x, y + 2, 85, 20, 0, st->font);
    st->lblEndpointPath = MakeCtrl(hwnd, L"STATIC", L"", SS_LEFT | SS_PATHELLIPSIS,
                                   x + 90, y + 2, 480, 20, IDC_STATIC_ENDPOINT_PATH, st->font);

    y += 30;
    MakeCtrl(hwnd, L"STATIC", L"Active PTY Sessions", 0, x, y, 200, 20, 0, st->boldFont);
    y += 24;
    st->listSessions = CreateWindowExW(
        WS_EX_CLIENTEDGE, WC_LISTVIEWW, L"",
        WS_CHILD | WS_VISIBLE | LVS_REPORT | LVS_SINGLESEL | LVS_SHOWSELALWAYS,
        x, y, 592, 185, hwnd,
        reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_LIST_SESSIONS)),
        GetModuleHandleW(nullptr), nullptr);
    SendMessageW(st->listSessions, WM_SETFONT, reinterpret_cast<WPARAM>(st->font), TRUE);
    ListView_SetExtendedListViewStyle(st->listSessions,
                                      LVS_EX_FULLROWSELECT | LVS_EX_GRIDLINES);

    LVCOLUMNW col{};
    col.mask = LVCF_TEXT | LVCF_WIDTH;
    col.cx = 55;
    col.pszText = const_cast<LPWSTR>(L"ID");
    ListView_InsertColumn(st->listSessions, 0, &col);
    col.cx = 95;
    col.pszText = const_cast<LPWSTR>(L"State");
    ListView_InsertColumn(st->listSessions, 1, &col);
    col.cx = 165;
    col.pszText = const_cast<LPWSTR>(L"Name");
    ListView_InsertColumn(st->listSessions, 2, &col);
    col.cx = 265;
    col.pszText = const_cast<LPWSTR>(L"Command");
    ListView_InsertColumn(st->listSessions, 3, &col);

    y += 193;
    st->btnRefresh = MakeCtrl(hwnd, L"BUTTON", L"Refresh", BS_PUSHBUTTON,
                              x, y, 90, 28, IDC_BTN_REFRESH, st->font);
    st->btnKill = MakeCtrl(hwnd, L"BUTTON", L"Kill Session", BS_PUSHBUTTON,
                           x + 98, y, 110, 28, IDC_BTN_KILL_SESSION, st->font);
    st->btnOpenTerm = MakeCtrl(hwnd, L"BUTTON", L"Open HanchoTerm", BS_PUSHBUTTON,
                               x + 452, y, 140, 28, IDC_BTN_OPEN_TERM, st->font);

    y += 38;
    MakeCtrl(hwnd, L"STATIC", L"Server Settings (config.json)", 0, x, y, 250, 20, 0, st->boldFont);
    y += 24;
    st->chkRemote = MakeCtrl(hwnd, L"BUTTON", L"Allow Remote Connections (TCP)",
                             BS_AUTOCHECKBOX, x, y, 260, 22, IDC_CHK_REMOTE, st->font);
    MakeCtrl(hwnd, L"STATIC", L"Port:", 0, x + 280, y + 2, 40, 20, 0, st->font);
    st->editPort = MakeCtrl(hwnd, L"EDIT", L"", WS_BORDER | ES_NUMBER,
                            x + 324, y - 1, 80, 24, IDC_EDIT_PORT, st->font);
    y += 28;
    st->lblConnect = MakeCtrl(hwnd, L"STATIC", L"", SS_LEFT | SS_PATHELLIPSIS,
                              x, y, 592, 20, IDC_STATIC_CONNECT, st->font);
    y += 26;
    MakeCtrl(hwnd, L"STATIC", L"Token:", 0, x, y + 3, 55, 20, 0, st->font);
    st->editTokenCfg = MakeCtrl(hwnd, L"EDIT", L"", WS_BORDER | ES_AUTOHSCROLL,
                                x + 60, y, 300, 24, IDC_EDIT_TOKEN_CFG, st->font);
    st->btnRegenToken = MakeCtrl(hwnd, L"BUTTON", L"Regenerate", BS_PUSHBUTTON,
                                 x + 368, y - 1, 95, 26, IDC_BTN_REGEN_TOKEN, st->font);
    st->btnSaveRestart = MakeCtrl(hwnd, L"BUTTON", L"Save && Restart", BS_PUSHBUTTON,
                                  x + 472, y - 1, 120, 26, IDC_BTN_SAVE_RESTART, st->font);
}

LRESULT CALLBACK WcsGuiWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    auto* st = reinterpret_cast<GuiState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (st && st->taskbarCreatedMsg != 0 && msg == st->taskbarCreatedMsg) {
        st->trayAdded = false;
        AddTrayIcon(st);
        return 0;
    }
    if (st && st->showGuiMsg != 0 && msg == st->showGuiMsg) {
        ShowWindowFromTray(st);
        return 0;
    }

    switch (msg) {
        case WM_CREATE: {
            auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
            st = reinterpret_cast<GuiState*>(cs->lpCreateParams);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(st));
            st->hwnd = hwnd;
            st->taskbarCreatedMsg = RegisterWindowMessageW(L"TaskbarCreated");
            st->showGuiMsg = RegisterWindowMessageW(L"HanchoShowWinConsoleServerGui");
            InitControls(hwnd, st);
            UpdateConnectionInfo(st);
            RefreshSessionsList(st);
            SetTimer(hwnd, kTimerStopPoll, 250, nullptr);
            SetTimer(hwnd, kTimerRefresh, 2000, nullptr);
            return 0;
        }
        case WM_TIMER:
            if (!st) break;
            if (wParam == kTimerStopPoll) {
                bool shouldStop = (st->stopRequested && st->stopRequested->load()) ||
                                  (st->stopEvent && WaitForSingleObject(st->stopEvent, 0) == WAIT_OBJECT_0);
                if (shouldStop) {
                    DestroyWindow(hwnd);
                }
                return 0;
            }
            if (wParam == kTimerRefresh) {
                if (IsWindowVisible(hwnd)) {
                    RefreshSessionsList(st);
                }
                return 0;
            }
            break;
        case kWmTray:
            if (!st) break;
            if (lParam == WM_LBUTTONUP || lParam == WM_LBUTTONDBLCLK) {
                ShowWindowFromTray(st);
                return 0;
            }
            if (lParam == WM_RBUTTONUP || lParam == WM_CONTEXTMENU) {
                ShowTrayContextMenu(st);
                return 0;
            }
            break;
        case WM_COMMAND: {
            if (!st) break;
            const int id = LOWORD(wParam);
            switch (id) {
                case IDC_BTN_COPY_TOKEN:
                    CopyTokenToClipboard(st);
                    return 0;
                case IDC_BTN_REFRESH:
                    RefreshSessionsList(st);
                    return 0;
                case IDC_BTN_KILL_SESSION:
                    KillSelectedSession(st);
                    return 0;
                case IDC_BTN_OPEN_TERM:
                case IDM_TRAY_OPEN_TERM:
                    LaunchHanchoTerm(st);
                    return 0;
                case IDC_BTN_REGEN_TOKEN: {
                    std::wstring tok = Utf8ToWide(GenerateWcsToken());
                    SetWindowTextW(st->editTokenCfg, tok.c_str());
                    return 0;
                }
                case IDC_BTN_SAVE_RESTART:
                    SaveAndRestartServer(st);
                    return 0;
                case IDC_CHK_REMOTE:
                    if (HIWORD(wParam) == BN_CLICKED) UpdateConnectAddress(st);
                    return 0;
                case IDC_EDIT_PORT:
                    if (HIWORD(wParam) == EN_CHANGE) UpdateConnectAddress(st);
                    return 0;
                case IDM_TRAY_OPEN:
                    ShowWindowFromTray(st);
                    return 0;
                case IDM_TRAY_EXIT:
                    if (st->stopRequested) st->stopRequested->store(true);
                    DestroyWindow(hwnd);
                    return 0;
                default:
                    break;
            }
            break;
        }
        case WM_CLOSE:
            // Hide to tray so active PTY sessions stay alive.
            ShowWindow(hwnd, SW_HIDE);
            return 0;
        case WM_DESTROY:
            KillTimer(hwnd, kTimerStopPoll);
            KillTimer(hwnd, kTimerRefresh);
            if (st) {
                RemoveTrayIcon(st);
                if (st->font) { DeleteObject(st->font); st->font = nullptr; }
                if (st->boldFont) { DeleteObject(st->boldFont); st->boldFont = nullptr; }
            }
            PostQuitMessage(0);
            return 0;
        default:
            break;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

} // namespace

int RunWcsGui(WcsServer& server,
              WcsServerConfig& config,
              std::atomic<bool>& stopRequested,
              HANDLE stopEvent,
              bool showWindowOnStart) {
    INITCOMMONCONTROLSEX icc{};
    icc.dwSize = sizeof(icc);
    icc.dwICC = ICC_LISTVIEW_CLASSES | ICC_STANDARD_CLASSES;
    InitCommonControlsEx(&icc);

    HINSTANCE hInst = GetModuleHandleW(nullptr);
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = WcsGuiWndProc;
    wc.hInstance = hInst;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1);
    wc.lpszClassName = kWcsGuiWndClass;
    wc.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
    wc.hIconSm = LoadIconW(nullptr, IDI_APPLICATION);
    RegisterClassExW(&wc);

    GuiState st;
    st.server = &server;
    st.config = &config;
    st.stopRequested = &stopRequested;
    st.stopEvent = stopEvent;

    DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX;
    RECT rc{0, 0, 622, 496};
    AdjustWindowRectEx(&rc, style, FALSE, 0);

    HWND hwnd = CreateWindowExW(
        0, kWcsGuiWndClass, L"WinConsoleServer", style,
        CW_USEDEFAULT, CW_USEDEFAULT,
        rc.right - rc.left, rc.bottom - rc.top,
        nullptr, nullptr, hInst, &st);
    if (!hwnd) return 1;

    if (showWindowOnStart) {
        ShowWindow(hwnd, SW_SHOW);
        UpdateWindow(hwnd);
    }

    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    return 0;
}

} // namespace wcs_server
