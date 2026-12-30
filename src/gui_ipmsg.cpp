// Chat dialog (IPMsg compatible protocol). Standalone Win32 window that talks to the
// Hancho core over the Named Pipe IPC (chat_* actions). It can be launched from
// the dashboard toolbar (`Hancho.exe chat`) or directly and runs without the
// main dashboard window. Tray icon, balloon notifications, host/message lists,
// file download, conversation log and settings live here.

#include "gui_ipmsg.h"
#include "gui_theme.h"
#include "ipc_client.h"
#include "nlohmann/json.hpp"
#include "trusted_peers.h"
#include "remote_hosts.h"
#include "llm_config.h"

#include <commctrl.h>
#include <commdlg.h>
#include <ole2.h>
#include <shellapi.h>
#include <shlobj.h>
#include <uxtheme.h>
#include <windowsx.h>

#include <algorithm>
#include <climits>
#include <cstdlib>
#include <map>
#include <set>
#include <string>
#include <vector>

#ifndef WM_DPICHANGED
#define WM_DPICHANGED 0x02E0
#endif

namespace pc {

namespace {

// ---------------------------------------------------------------------------
// Localization
// ---------------------------------------------------------------------------

enum class UiLang { Ja, En, Es };
UiLang g_lang = UiLang::En;

const wchar_t* T(const wchar_t* ja, const wchar_t* en, const wchar_t* es = nullptr) {
    if (g_lang == UiLang::Ja) return ja;
    if (g_lang == UiLang::Es) return es ? es : en;
    return en;
}

std::string ReadConfigText() {
    return ReadFileUtf8Wide(PathJoinWide(GetEffectiveDataDirectoryWide(), L"config.json"));
}

nlohmann::json ChatBlock(const nlohmann::json& cfg) {
    if (cfg.is_object() && cfg.contains("chat") && cfg["chat"].is_object()) return cfg["chat"];
    if (cfg.is_object() && cfg.contains("ipmsg") && cfg["ipmsg"].is_object()) return cfg["ipmsg"];
    return nlohmann::json::object();
}

// Agent names default to "<nickname>-llm"; the name follows the nickname until it is
// overridden explicitly.
std::string AutoAgentName(const std::string& nick) {
    std::string n = Trim(nick);
    if (n.empty()) n = "noname";
    return n + "-llm";
}

UiLang DetectLanguage() {
    std::string code;
    std::string content = ReadConfigText();
    if (!content.empty()) {
        nlohmann::json j = nlohmann::json::parse(content, nullptr, false);
        if (j.is_object()) code = j.value("language", std::string());
    }
    if (code.empty()) {
        wchar_t buf[16] = {};
        if (GetEnvironmentVariableW(L"PC_UI_LANG", buf, 16) > 0) {
            if (_wcsnicmp(buf, L"ja", 2) == 0) return UiLang::Ja;
            if (_wcsnicmp(buf, L"es", 2) == 0) return UiLang::Es;
            return UiLang::En;
        }
        switch (PRIMARYLANGID(GetUserDefaultUILanguage())) {
            case LANG_JAPANESE: return UiLang::Ja;
            case LANG_SPANISH: return UiLang::Es;
            default: return UiLang::En;
        }
    }
    if (code.rfind("ja", 0) == 0) return UiLang::Ja;
    if (code.rfind("es", 0) == 0) return UiLang::Es;
    return UiLang::En;
}

// ---------------------------------------------------------------------------
// Small helpers
// ---------------------------------------------------------------------------

bool IpcCall(const nlohmann::json& req, nlohmann::json& out) {
    std::string resp;
    std::string err;
    if (!SendIpcRequest(req.dump(), resp, err, false)) return false;
    out = nlohmann::json::parse(resp, nullptr, false);
    return !out.is_discarded() && out.is_object();
}

std::string JsonError(const nlohmann::json& j, const std::string& fallback) {
    if (j.is_object() && j.contains("error") && j["error"].is_string()) {
        return j["error"].get<std::string>();
    }
    return fallback;
}

std::wstring GetTextW(HWND h) {
    if (!h) return std::wstring();
    int n = GetWindowTextLengthW(h);
    if (n <= 0) return std::wstring();
    std::wstring s(static_cast<size_t>(n) + 1, L'\0');
    int got = GetWindowTextW(h, s.data(), n + 1);
    s.resize(got > 0 ? static_cast<size_t>(got) : 0);
    return s;
}

std::string GetTextUtf8(HWND h) {
    return WideToUtf8(GetTextW(h));
}

void SetTextUtf8(HWND h, const std::string& text) {
    if (h) SetWindowTextW(h, Utf8ToWide(text).c_str());
}

std::wstring TruncateW(std::wstring s, size_t maxChars) {
    if (s.size() > maxChars) {
        s.resize(maxChars);
        s += L"...";
    }
    return s;
}

std::wstring PreviewOf(const std::string& text, size_t maxChars = 120) {
    std::string line;
    for (char c : text) {
        if (c == '\r') continue;
        if (c == '\n') {
            if (!Trim(line).empty()) break;
            line.clear();
            continue;
        }
        if (static_cast<unsigned char>(c) < 0x20 && c != '\t') continue;
        line.push_back(c);
    }
    return TruncateW(Utf8ToWide(Trim(line)), maxChars);
}

std::wstring TimeText(const nlohmann::json& m) {
    std::string t = m.value("time", std::string());
    if (t.size() >= 19) return Utf8ToWide(t.substr(11, 8));
    return Utf8ToWide(t);
}

std::wstring PeerText(const nlohmann::json& msgOrPeer) {
    nlohmann::json p = msgOrPeer;
    if (msgOrPeer.contains("peer") && msgOrPeer["peer"].is_object()) p = msgOrPeer["peer"];
    std::string nick = p.value("nickname", std::string());
    std::string key = p.value("key", std::string());
    std::string host = p.value("host", std::string());
    std::wstring out = Utf8ToWide(!nick.empty() ? nick : host);
    if (out.empty()) out = Utf8ToWide(key);
    if (out.empty()) out = L"?";
    return out;
}

std::string MsgFlow(const nlohmann::json& m) {
    std::string f = m.value("flow", std::string());
    if (f.empty()) f = m.value("direction", std::string());
    return f;
}

std::wstring AgentsText(const nlohmann::json& m) {
    std::string from = m.value("from_peer", std::string());
    if (from.empty()) from = m.value("from_agent", std::string());
    std::string to = m.value("to_peer", std::string());
    if (to.empty()) to = m.value("to_agent", std::string());
    std::wstring out;
    if (!from.empty()) out += Utf8ToWide(from);
    if (!to.empty()) {
        if (!out.empty()) out += L" -> ";
        out += Utf8ToWide(to);
    }
    return out;
}

std::wstring FilesText(const nlohmann::json& m) {
    if (!m.contains("files") || !m["files"].is_array()) return std::wstring();
    std::wstring out;
    size_t count = 0;
    for (const auto& f : m["files"]) {
        if (!f.is_object()) continue;
        if (count) out += L", ";
        out += Utf8ToWide(f.value("name", std::string("?")));
        ++count;
        if (count >= 4) {
            if (m["files"].size() > count) out += L", ...";
            break;
        }
    }
    return out;
}

std::wstring FormatSize(uint64_t bytes) {
    wchar_t buf[64] = {};
    if (bytes >= 1024ull * 1024 * 1024) {
        swprintf_s(buf, L"%.1f GB", static_cast<double>(bytes) / (1024.0 * 1024.0 * 1024.0));
    } else if (bytes >= 1024ull * 1024) {
        swprintf_s(buf, L"%.1f MB", static_cast<double>(bytes) / (1024.0 * 1024.0));
    } else if (bytes >= 1024) {
        swprintf_s(buf, L"%.1f KB", static_cast<double>(bytes) / 1024.0);
    } else {
        swprintf_s(buf, L"%llu B", static_cast<unsigned long long>(bytes));
    }
    return buf;
}

// ---------------------------------------------------------------------------
// Window / control ids
// ---------------------------------------------------------------------------

const wchar_t* kWndClass = L"HanchoIpmsgWnd";
const wchar_t* kPropDataDir = L"HanchoIpmsgDataDir";

constexpr UINT_PTR TIMER_POLL = 1;
constexpr UINT_PTR TIMER_PEERS = 2;
constexpr UINT_PTR TIMER_RELOAD = 3;
constexpr UINT_PTR TIMER_TOAST = 4;  // hides the in-window notice for new messages
constexpr int kChatAppIconResourceId = 2;

enum ControlId : int {
    IDC_TAB = 2100,
    IDC_PEERS_LABEL = 2101,
    IDC_PEERS = 2102,
    IDC_BTN_REFRESH_PEERS = 2103,
    IDC_PEER_COUNT = 2104,
    IDC_MSG_LABEL = 2105,
    IDC_MESSAGES = 2106,
    IDC_DETAIL_LABEL = 2107,
    IDC_MSG_TEXT = 2108,
    IDC_FILES_LABEL = 2109,
    IDC_FILES = 2110,
    IDC_BTN_DOWNLOAD = 2111,
    IDC_BTN_OPEN_FOLDER = 2112,
    IDC_COMPOSE_TO_LABEL = 2113,
    IDC_COMPOSE_TO = 2114,
    IDC_BTN_ATTACH = 2121,
    IDC_BTN_REMOVE_ATTACH = 2122,
    IDC_ATTACH_LIST = 2123,
    IDC_COMPOSE_TEXT = 2124,
    IDC_COMPOSE_HINT = 2125,
    IDC_BTN_SEND = 2126,
    IDC_LOG_SINCE_LABEL = 2130,
    IDC_LOG_SINCE = 2131,
    IDC_LOG_SEARCH_LABEL = 2132,
    IDC_LOG_SEARCH = 2133,
    IDC_LOG_EVENT_LABEL = 2134,
    IDC_LOG_EVENT = 2135,
    IDC_BTN_LOG_REFRESH = 2136,
    IDC_BTN_LOG_FOLDER = 2137,
    IDC_LOG_LIST = 2138,
    IDC_LOG_COUNT = 2139,
    IDC_SET_ENABLED = 2140,
    IDC_SET_PORT_LABEL = 2141,
    IDC_SET_PORT = 2142,
    IDC_SET_NICK_LABEL = 2143,
    IDC_SET_NICK = 2144,
    IDC_SET_GROUP_LABEL = 2145,
    IDC_SET_GROUP = 2146,
    IDC_SET_HOSTS_LABEL = 2147,
    IDC_SET_HOSTS = 2148,
    IDC_SET_HANDLER_ENABLED = 2149,
    IDC_SET_ENGINE_LABEL = 2150,
    IDC_SET_ENGINE = 2151,
    IDC_SET_MODEL_LABEL = 2152,
    IDC_SET_MODEL = 2153,
    IDC_SET_AGENT_LABEL = 2154,
    IDC_SET_AGENT = 2155,
    IDC_SET_AUTO_REPLY = 2156,
    IDC_BTN_APPLY = 2157,
    IDC_SET_STATUS = 2158,
    IDC_SET_WARNING = 2159,
    IDC_SET_SKIP_PERMISSIONS = 2162,
    IDC_SET_DOWNLOAD_LABEL = 2163,
    IDC_SET_DOWNLOAD = 2164,
    IDC_SET_HIDDEN_JOBS = 2195,
    IDC_BTN_BROWSE_DOWNLOAD = 2165,
    IDC_TRUST_LABEL = 2166,
    IDC_TRUST_LIST = 2167,
    IDC_TRUST_NAME_LABEL = 2168,
    IDC_TRUST_NAME = 2169,
    IDC_TRUST_ADDR_LABEL = 2170,
    IDC_TRUST_ADDR = 2171,
    IDC_TRUST_PASS_LABEL = 2172,
    IDC_TRUST_PASS = 2173,
    IDC_TRUST_ENABLED = 2174,
    IDC_BTN_TRUST_SAVE = 2175,
    IDC_BTN_TRUST_REMOVE = 2176,
    IDC_TRUST_HINT = 2177,
    IDC_HOST_LIST = 2180,
    IDC_HOST_NAME_LABEL = 2181,
    IDC_HOST_NAME = 2182,
    IDC_HOST_ADDR_LABEL = 2183,
    IDC_HOST_ADDR = 2184,
    IDC_HOST_TRUST_LABEL = 2185,
    IDC_HOST_TRUST = 2186,
    IDC_HOST_PASS_LABEL = 2187,
    IDC_HOST_PASS = 2188,
    IDC_BTN_HOST_SAVE = 2189,
    IDC_BTN_HOST_REMOVE = 2190,
    IDC_HOST_HINT = 2191,
    IDC_TRUST_ALL = 2192,
    IDC_CHAT_TOAST = 2193,
    IDC_MSG_FILTER = 2194,
};

struct DialogState {
    HINSTANCE inst = nullptr;
    HWND hwnd = nullptr;
    HWND hwndTab = nullptr;
    bool hasWindowPlacement = false;
    WINDOWPLACEMENT windowPlacement = {sizeof(WINDOWPLACEMENT)};

    HWND peersLabel = nullptr;
    HWND peers = nullptr;
    HWND btnRefreshPeers = nullptr;
    HWND peerCount = nullptr;
    HWND msgLabel = nullptr;
    HWND msgFilter = nullptr;
    HWND messages = nullptr;
    HWND detailLabel = nullptr;
    HWND msgText = nullptr;
    HWND filesLabel = nullptr;
    HWND files = nullptr;
    HWND btnDownload = nullptr;
    HWND btnOpenFolder = nullptr;
    HWND composeToLabel = nullptr;
    HWND composeTo = nullptr;
    HWND btnAttach = nullptr;
    HWND btnRemoveAttach = nullptr;
    HWND attachList = nullptr;
    HWND composeText = nullptr;
    HWND composeHint = nullptr;
    HWND btnSend = nullptr;

    HWND logSinceLabel = nullptr;
    HWND logSince = nullptr;
    HWND logSearchLabel = nullptr;
    HWND logSearch = nullptr;
    HWND logEventLabel = nullptr;
    HWND logEvent = nullptr;
    HWND btnLogRefresh = nullptr;
    HWND btnLogFolder = nullptr;
    HWND logList = nullptr;
    HWND logCount = nullptr;

    HWND setEnabled = nullptr;
    HWND setPortLabel = nullptr;
    HWND setPort = nullptr;
    HWND setNickLabel = nullptr;
    HWND setNick = nullptr;
    HWND setGroupLabel = nullptr;
    HWND setGroup = nullptr;
    HWND setHostsLabel = nullptr;
    HWND setHosts = nullptr;
    HWND setDownloadLabel = nullptr;
    HWND setDownload = nullptr;
    HWND btnBrowseDownload = nullptr;
    HWND setHandlerEnabled = nullptr;
    HWND setEngineLabel = nullptr;
    HWND setEngine = nullptr;
    HWND setModelLabel = nullptr;
    HWND setModel = nullptr;
    HWND setAgentLabel = nullptr;
    HWND setAgent = nullptr;
    HWND setSkipPermissions = nullptr;
    std::string autoAgentAtLoad;
    HWND setAutoReply = nullptr;
    HWND setHiddenJobs = nullptr;
    HWND btnApply = nullptr;
    HWND setStatus = nullptr;
    HWND setWarning = nullptr;

    std::vector<HWND> pageChat;
    std::vector<HWND> pageLog;
    std::vector<HWND> pageSettings;
    int currentPage = 0;

    std::vector<nlohmann::json> peersJson;
    std::vector<nlohmann::json> allMessagesJson; // every message from the last chat_inbox
    std::vector<nlohmann::json> messagesJson;    // allMessagesJson filtered by the peer filter
    std::vector<std::string> filterKeys;         // combo index -> peer key ("" = all)
    std::string messageFilterKey;                // selected peer filter key ("" = all)
    bool msgFilterRefreshing = false;            // suppress CBN_SELCHANGE while rebuilding combo
    uint64_t seenIncomingId = 0;      // newest incoming message id already seen
    bool inboxBaselineDone = false;   // the first load only sets the baseline; no toast
    HWND toast = nullptr;             // in-window notice for new incoming messages
    std::vector<std::string> logPaths; // attachment path of each log row ("" if none)
    nlohmann::json selectedMessage;
    std::vector<std::string> attachFiles;
    bool fileDragPending = false;
    POINT fileDragPt = {};
    int fileDragRow = -1;
    uint64_t lastVersion = 0;
    bool haveVersion = false;
    bool running = false;
    int unread = 0;
    std::string nickname;
    std::string downloadDir;
    std::string logDir;
    std::wstring currentTitle;
    std::wstring currentPeerCount;
    std::wstring currentComposeHint;
    int64_t lastPollMs = 0;

    bool replyActive = false;
    bool peerRefreshActive = false;    // suppress selection events while rebuilding the host list
    bool messageRefreshActive = false; // suppress reply mode while restoring the message selection
    uint64_t focusMessageId = 0;       // select this message when the list is (re)loaded
    std::string replyPeerKey;
    std::wstring replyLabel;
    uint64_t replyToId = 0;

    bool exiting = false;

    UINT dpi = 96;
    HFONT font = nullptr;
    HANDLE mutex = nullptr;
    ATOM dataDirAtom = 0;

    DashboardPalette palette;
    HBRUSH bgBrush = nullptr;
    HBRUSH panelBrush = nullptr;
    bool themeApplied = false;
    int64_t lastThemeCheckMs = 0;
    std::map<HWND, bool> checkState;

    // Trust list (Settings page, right column). Saved with "適用" as chat.trusted_peers.
    std::vector<TrustedPeer> trustPeers;
    HWND trustLabel = nullptr;
    HWND trustList = nullptr;
    HWND trustNameLabel = nullptr;
    HWND trustName = nullptr;
    HWND trustAddrLabel = nullptr;
    HWND trustAddr = nullptr;
    HWND trustPassLabel = nullptr;
    HWND trustPass = nullptr;
    HWND trustEnabled = nullptr;
    HWND btnTrustSave = nullptr;
    HWND btnTrustRemove = nullptr;
    HWND trustHint = nullptr;

    // Remote hosts tab: the hosts this PC connects to (hosts.json).
    std::vector<pc::RemoteHost> hostEntries;
    std::vector<HWND> pageHosts;
    HWND hostList = nullptr;
    HWND hostNameLabel = nullptr;
    HWND hostName = nullptr;
    HWND hostAddrLabel = nullptr;
    HWND hostAddr = nullptr;
    HWND hostTrustLabel = nullptr;
    HWND hostTrust = nullptr;
    HWND hostPassLabel = nullptr;
    HWND hostPass = nullptr;
    HWND btnHostSave = nullptr;
    HWND btnHostRemove = nullptr;
    HWND hostHint = nullptr;
    HWND trustAll = nullptr;  // "trust everyone": login without the password check
};

DialogState* g_state = nullptr;
UINT g_showMessage = 0;
bool g_dragOleReady = false;

int S(int value) {
    const UINT dpi = g_state ? g_state->dpi : 96;
    return MulDiv(value, static_cast<int>(dpi), 96);
}

bool IsCheckboxControl(const DialogState* st, HWND h) {
    if (!st || !h) return false;
    return h == st->setEnabled || h == st->setHandlerEnabled || h == st->setAutoReply ||
           h == st->setSkipPermissions || h == st->setHiddenJobs || h == st->trustEnabled || h == st->trustAll;
}

COLORREF BlendColor(COLORREF from, COLORREF to, float t) {
    auto mix = [t](int a, int b) { return static_cast<int>(a + (b - a) * t + 0.5f); };
    return RGB(mix(GetRValue(from), GetRValue(to)),
               mix(GetGValue(from), GetGValue(to)),
               mix(GetBValue(from), GetBValue(to)));
}

// List header background: the window colour with a slight tint of the theme accent.
COLORREF ChatHeaderBgColor(const DashboardPalette& p) {
    return BlendColor(p.windowBg, p.accent, 0.12f);
}

// Owner-draws one list header item so its text and background follow the theme.
void DrawChatHeaderItem(DRAWITEMSTRUCT* dis) {
    if (!dis || !dis->hwndItem || !g_state) return;
    const DashboardPalette& p = g_state->palette;
    wchar_t text[256] = {};
    HDITEMW hdiText = {};
    hdiText.mask = HDI_TEXT;
    hdiText.pszText = text;
    hdiText.cchTextMax = 256;
    SendMessageW(dis->hwndItem, HDM_GETITEMW, dis->itemID, reinterpret_cast<LPARAM>(&hdiText));
    HBRUSH bgBrush = CreateSolidBrush(ChatHeaderBgColor(p));
    FillRect(dis->hDC, &dis->rcItem, bgBrush);
    DeleteObject(bgBrush);

    SetBkMode(dis->hDC, TRANSPARENT);
    SetTextColor(dis->hDC, p.text);
    HFONT font = reinterpret_cast<HFONT>(SendMessageW(GetParent(dis->hwndItem), WM_GETFONT, 0, 0));
    HGDIOBJ oldFont = SelectObject(dis->hDC, font ? font : GetStockObject(DEFAULT_GUI_FONT));
    RECT rc = dis->rcItem;
    InflateRect(&rc, -8, -1);
    DrawTextW(dis->hDC, text, -1, &rc, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
    SelectObject(dis->hDC, oldFont);

    HPEN borderPen = CreatePen(PS_SOLID, 1, p.border);
    HGDIOBJ oldPen = SelectObject(dis->hDC, borderPen);
    MoveToEx(dis->hDC, dis->rcItem.right - 1, dis->rcItem.top, nullptr);
    LineTo(dis->hDC, dis->rcItem.right - 1, dis->rcItem.bottom);
    MoveToEx(dis->hDC, dis->rcItem.left, dis->rcItem.bottom - 1, nullptr);
    LineTo(dis->hDC, dis->rcItem.right, dis->rcItem.bottom - 1);
    SelectObject(dis->hDC, oldPen);
    DeleteObject(borderPen);
}

LRESULT CALLBACK ChatHeaderSubclassProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam,
                                        UINT_PTR, DWORD_PTR) {
    if (msg == WM_ERASEBKGND && g_state) {
        HDC hdc = reinterpret_cast<HDC>(wParam);
        RECT rc = {};
        GetClientRect(hwnd, &rc);
        HBRUSH brush = CreateSolidBrush(ChatHeaderBgColor(g_state->palette));
        FillRect(hdc, &rc, brush);
        DeleteObject(brush);
        return 1;
    }
    LRESULT res = DefSubclassProc(hwnd, msg, wParam, lParam);
    if (msg == WM_PAINT && g_state) {
        int count = Header_GetItemCount(hwnd);
        if (count > 0) {
            RECT rcLast = {};
            if (Header_GetItemRect(hwnd, count - 1, &rcLast)) {
                RECT rcClient = {};
                GetClientRect(hwnd, &rcClient);
                if (rcLast.right < rcClient.right) {
                    HDC hdc = GetDC(hwnd);
                    RECT rcEmpty = { rcLast.right, rcClient.top, rcClient.right, rcClient.bottom };
                    HBRUSH brush = CreateSolidBrush(ChatHeaderBgColor(g_state->palette));
                    FillRect(hdc, &rcEmpty, brush);
                    DeleteObject(brush);
                    HPEN borderPen = CreatePen(PS_SOLID, 1, g_state->palette.border);
                    HGDIOBJ oldPen = SelectObject(hdc, borderPen);
                    MoveToEx(hdc, rcEmpty.left, rcEmpty.bottom - 1, nullptr);
                    LineTo(hdc, rcEmpty.right, rcEmpty.bottom - 1);
                    SelectObject(hdc, oldPen);
                    DeleteObject(borderPen);
                    ReleaseDC(hwnd, hdc);
                }
            }
        }
    }
    return res;
}

// Draws the thumb of one native scrollbar inside its track rectangle, from the control's scroll info.
void PaintListScrollThumb(HDC hdc, HWND hwnd, int which, const RECT& bar, HBRUSH thumbBrush) {
    SCROLLINFO si = {};
    si.cbSize = sizeof(si);
    si.fMask = SIF_ALL;
    if (!GetScrollInfo(hwnd, which, &si)) return;
    int range = si.nMax - si.nMin + 1;
    if (si.nPage == 0 || range <= 0 || static_cast<int>(si.nPage) >= range) return;
    bool vert = which == SB_VERT;
    int trackLen = vert ? (bar.bottom - bar.top) : (bar.right - bar.left);
    int thumbLen = (std::max)(16, trackLen * static_cast<int>(si.nPage) / range);
    int scrollable = range - static_cast<int>(si.nPage);
    int thumbPos = (trackLen - thumbLen) * (si.nPos - si.nMin) / scrollable;
    thumbPos = (std::clamp)(thumbPos, 0, trackLen - thumbLen);
    RECT thumb = bar;
    if (vert) {
        thumb.top += thumbPos;
        thumb.bottom = thumb.top + thumbLen;
        thumb.left += 3;
        thumb.right -= 3;
    } else {
        thumb.left += thumbPos;
        thumb.right = thumb.left + thumbLen;
        thumb.top += 3;
        thumb.bottom -= 3;
    }
    FillRect(hdc, &thumb, thumbBrush);
}

// Composes one scrollbar off screen and copies it in one step, so the bare track is never visible.
void PaintListScrollBarBuffered(HDC hdc, HWND hwnd, int which, const RECT& bar,
                                HBRUSH trackBrush, HBRUSH thumbBrush) {
    int w = bar.right - bar.left;
    int h = bar.bottom - bar.top;
    if (w <= 0 || h <= 0) return;
    HDC memDc = CreateCompatibleDC(hdc);
    HBITMAP bmp = CreateCompatibleBitmap(hdc, w, h);
    if (memDc && bmp) {
        HGDIOBJ oldBmp = SelectObject(memDc, bmp);
        RECT local = {0, 0, w, h};
        FillRect(memDc, &local, trackBrush);
        PaintListScrollThumb(memDc, hwnd, which, local, thumbBrush);
        BitBlt(hdc, bar.left, bar.top, w, h, memDc, 0, 0, SRCCOPY);
        SelectObject(memDc, oldBmp);
    }
    if (bmp) DeleteObject(bmp);
    if (memDc) DeleteDC(memDc);
}

// The native list scrollbars are painted by the system in the default colours. Repaint them
// over with the active theme after each message, so the track and thumb follow the theme.
void PaintThemedListScrollBars(HWND hwnd) {
    if (!g_state) return;
    DWORD style = static_cast<DWORD>(GetWindowLongPtrW(hwnd, GWL_STYLE));
    bool vert = (style & WS_VSCROLL) != 0;
    bool horz = (style & WS_HSCROLL) != 0;
    if (!vert && !horz) return;
    HDC hdc = GetWindowDC(hwnd);
    if (!hdc) return;
    RECT wr = {};
    GetWindowRect(hwnd, &wr);
    RECT cr = {};
    GetClientRect(hwnd, &cr);
    POINT origin = {0, 0};
    ClientToScreen(hwnd, &origin);
    int offX = origin.x - wr.left;
    int offY = origin.y - wr.top;
    int cw = cr.right - cr.left;
    int ch = cr.bottom - cr.top;
    int sbw = GetSystemMetrics(SM_CXVSCROLL);
    int sbh = GetSystemMetrics(SM_CYHSCROLL);
    HBRUSH trackBrush = CreateSolidBrush(g_state->palette.panel);
    HBRUSH thumbBrush = CreateSolidBrush(g_state->palette.border);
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
        HBRUSH cornerBrush = CreateSolidBrush(g_state->palette.windowBg);
        FillRect(hdc, &corner, cornerBrush);
        DeleteObject(cornerBrush);
    }
    DeleteObject(trackBrush);
    DeleteObject(thumbBrush);
    ReleaseDC(hwnd, hdc);
}

LRESULT CALLBACK ChatListSubclassProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam,
                                      UINT_PTR, DWORD_PTR) {
    if (msg == WM_DRAWITEM) {
        auto* dis = reinterpret_cast<DRAWITEMSTRUCT*>(lParam);
        if (dis && dis->CtlType == ODT_HEADER) {
            DrawChatHeaderItem(dis);
            return TRUE;
        }
    }
    LRESULT res = DefSubclassProc(hwnd, msg, wParam, lParam);
    // Pointer movement does not change the scroll position. Repainting the bars on every
    // move redrew the list frame under the pointer, so only repaint for other messages.
    switch (msg) {
        case WM_MOUSEMOVE:
        case WM_NCMOUSEMOVE:
        case WM_SETCURSOR:
        case WM_NCHITTEST:
        case WM_MOUSELEAVE:
        case WM_NCMOUSELEAVE:
        case WM_MOUSEHOVER:
        case WM_NCDESTROY:
        case WM_DESTROY:
            return res;
        default:
            break;
    }
    PaintThemedListScrollBars(hwnd);
    return res;
}

// Makes a list's header owner-drawn so its text/background follow the theme, and hooks its
// scrollbars so they are repainted with the same palette.
void ApplyThemedChatList(HWND list) {
    if (!list) return;
    HWND header = ListView_GetHeader(list);
    if (header) {
        const int count = Header_GetItemCount(header);
        for (int i = 0; i < count; ++i) {
            HDITEMW hdi = {};
            hdi.mask = HDI_FORMAT;
            if (Header_GetItem(header, i, &hdi)) {
                hdi.fmt |= HDF_OWNERDRAW;
                Header_SetItem(header, i, &hdi);
            }
        }
        SetWindowSubclass(header, ChatHeaderSubclassProc, 1, 0);
        ApplyNativeControlTheme(header, g_state ? g_state->palette.dark : false);
        InvalidateRect(header, nullptr, TRUE);
    }
    SetWindowSubclass(list, ChatListSubclassProc, 1, 0);
}

// Applies the dashboard palette to the dialog, its lists and its controls.
// The dialog is a separate process, so the theme is read from config.json.
void ApplyDialogTheme(DialogState* st, bool force = false) {
    if (!st || !st->hwnd) return;
    const DashboardPalette p = GetDashboardPalette();
    if (!force && st->themeApplied && p == st->palette) return;
    st->palette = p;
    st->themeApplied = true;
    if (st->bgBrush) DeleteObject(st->bgBrush);
    if (st->panelBrush) DeleteObject(st->panelBrush);
    st->bgBrush = CreateSolidBrush(p.windowBg);
    st->panelBrush = CreateSolidBrush(p.panel);
    auto styleList = [&p](HWND list) {
        if (!list) return;
        ListView_SetBkColor(list, p.panel);
        ListView_SetTextBkColor(list, p.panel);
        ListView_SetTextColor(list, p.listText);
        InvalidateRect(list, nullptr, TRUE);
    };
    styleList(st->peers);
    styleList(st->messages);
    styleList(st->files);
    styleList(st->logList);
    ApplyDashboardNativeTheme(st->hwnd);
    if (p.dark) {
        auto themeList = [](HWND list) {
            if (!list) return;
            SetWindowTheme(list, L"DarkMode_ItemsView", nullptr);
            if (HWND header = ListView_GetHeader(list)) {
                SetWindowTheme(header, L"DarkMode_ItemsView", nullptr);
            }
        };
        themeList(st->peers);
        themeList(st->messages);
        themeList(st->files);
        themeList(st->logList);
        // Buttons and the tab strip need an explicit dark-mode theme + change
        // notification; otherwise they keep the light system colours.
        for (HWND child = GetWindow(st->hwnd, GW_CHILD); child; child = GetWindow(child, GW_HWNDNEXT)) {
            wchar_t cls[64] = {};
            GetClassNameW(child, cls, 64);
            if (_wcsicmp(cls, L"ComboBox") == 0) {
                SetWindowTheme(child, L"DarkMode_CFD", nullptr);
                SendMessageW(child, WM_THEMECHANGED, 0, 0);
            } else if (_wcsicmp(cls, L"Button") == 0 || _wcsicmp(cls, L"SysTabControl32") == 0) {
                SetWindowTheme(child, L"DarkMode_Explorer", nullptr);
                SendMessageW(child, WM_THEMECHANGED, 0, 0);
            }
        }
    } else {
        auto clearList = [](HWND list) {
            if (!list) return;
            SetWindowTheme(list, L"", L"");
            if (HWND header = ListView_GetHeader(list)) SetWindowTheme(header, L"", L"");
        };
        clearList(st->peers);
        clearList(st->messages);
        clearList(st->files);
        clearList(st->logList);
        for (HWND child = GetWindow(st->hwnd, GW_CHILD); child; child = GetWindow(child, GW_HWNDNEXT)) {
            wchar_t cls[64] = {};
            GetClassNameW(child, cls, 64);
            if (_wcsicmp(cls, L"ComboBox") == 0) {
                SetWindowTheme(child, L"", L"");
                SendMessageW(child, WM_THEMECHANGED, 0, 0);
            } else if (_wcsicmp(cls, L"Button") == 0 || _wcsicmp(cls, L"SysTabControl32") == 0) {
                SetWindowTheme(child, L"", L"");
                SendMessageW(child, WM_THEMECHANGED, 0, 0);
            }
        }
    }
    // Edit boxes keep the classic border in both themes. The themed Explorer border of an edit
    // box draws a thick frame while the mouse is over it (the settings page showed this).
    for (HWND child = GetWindow(st->hwnd, GW_CHILD); child; child = GetWindow(child, GW_HWNDNEXT)) {
        wchar_t cls[64] = {};
        GetClassNameW(child, cls, 64);
        if (_wcsicmp(cls, L"Edit") == 0) {
            SetWindowTheme(child, L"", L"");
            InvalidateRect(child, nullptr, TRUE);
        }
    }
    ApplyThemedChatList(st->peers);
    ApplyThemedChatList(st->messages);
    ApplyThemedChatList(st->files);
    ApplyThemedChatList(st->logList);
    InvalidateRect(st->hwnd, nullptr, TRUE);
}

void DestroyDialogTheme(DialogState* st) {
    if (!st) return;
    if (st->bgBrush) DeleteObject(st->bgBrush);
    if (st->panelBrush) DeleteObject(st->panelBrush);
    st->bgBrush = nullptr;
    st->panelBrush = nullptr;
}

// ---------------------------------------------------------------------------
// Control creation helpers
// ---------------------------------------------------------------------------

HWND MakeStatic(HWND parent, int id, const wchar_t* text, DWORD style = SS_LEFT) {
    return CreateWindowExW(0, L"STATIC", text, WS_CHILD | style, 0, 0, 10, 10,
                           parent, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)),
                           GetModuleHandleW(nullptr), nullptr);
}

HWND MakeButton(HWND parent, int id, const wchar_t* text) {
    return CreateWindowExW(0, L"BUTTON", text, WS_CHILD | WS_VISIBLE | BS_OWNERDRAW,
                           0, 0, 10, 10, parent,
                           reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)),
                           GetModuleHandleW(nullptr), nullptr);
}

HWND MakeCheck(HWND parent, int id, const wchar_t* text) {
    return CreateWindowExW(0, L"BUTTON", text, WS_CHILD | WS_VISIBLE | BS_OWNERDRAW,
                           0, 0, 10, 10, parent,
                           reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)),
                           GetModuleHandleW(nullptr), nullptr);
}

// One tooltip window per dialog, created on first use, so each button can explain itself.
HWND EnsureControlTip(HWND parent) {
    if (!parent) return nullptr;
    HWND tip = reinterpret_cast<HWND>(GetPropW(parent, L"HanchoControlTip"));
    if (tip && IsWindow(tip)) return tip;
    tip = CreateWindowExW(WS_EX_TOPMOST, TOOLTIPS_CLASSW, nullptr,
                          WS_POPUP | TTS_ALWAYSTIP | TTS_NOPREFIX,
                          CW_USEDEFAULT, CW_USEDEFAULT, CW_USEDEFAULT, CW_USEDEFAULT,
                          parent, nullptr, GetModuleHandleW(nullptr), nullptr);
    if (!tip) return nullptr;
    SetWindowPos(tip, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    SendMessageW(tip, TTM_SETMAXTIPWIDTH, 0, 440);
    SendMessageW(tip, TTM_SETDELAYTIME, TTDT_INITIAL, 400);
    SetPropW(parent, L"HanchoControlTip", tip);
    return tip;
}

void AddControlHelp(HWND parent, HWND ctrl, const wchar_t* text) {
    if (!parent || !ctrl || !text || !*text) return;
    HWND tip = EnsureControlTip(parent);
    if (!tip) return;
    TOOLINFOW ti = {};
    ti.cbSize = sizeof(ti);
    ti.hwnd = parent;
    ti.uId = reinterpret_cast<UINT_PTR>(ctrl);
    ti.uFlags = TTF_SUBCLASS | TTF_IDISHWND;
    ti.lpszText = const_cast<wchar_t*>(text);
    SendMessageW(tip, TTM_ADDTOOLW, 0, reinterpret_cast<LPARAM>(&ti));
}

HWND MakeEdit(HWND parent, int id, DWORD style, DWORD exStyle = WS_EX_CLIENTEDGE) {
    return CreateWindowExW(exStyle, L"EDIT", L"", WS_CHILD | WS_VISIBLE | style,
                           0, 0, 10, 10, parent,
                           reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)),
                           GetModuleHandleW(nullptr), nullptr);
}

HWND MakeComboEdit(HWND parent, int id) {
    return CreateWindowExW(0, L"COMBOBOX", L"", WS_CHILD | WS_VISIBLE | WS_VSCROLL |
                           CBS_DROPDOWN | CBS_AUTOHSCROLL, 0, 0, 10, 10, parent,
                           reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)),
                           GetModuleHandleW(nullptr), nullptr);
}

HWND MakeCombo(HWND parent, int id) {
    return CreateWindowExW(0, L"COMBOBOX", L"", WS_CHILD | WS_VISIBLE | WS_VSCROLL |
                           CBS_DROPDOWNLIST, 0, 0, 10, 10, parent,
                           reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)),
                           GetModuleHandleW(nullptr), nullptr);
}

HWND MakeList(HWND parent, int id) {
    return CreateWindowExW(WS_EX_CLIENTEDGE, WC_LISTVIEWW, L"",
                           WS_CHILD | WS_VISIBLE | LVS_REPORT | LVS_SHOWSELALWAYS,
                           0, 0, 10, 10, parent,
                           reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)),
                           GetModuleHandleW(nullptr), nullptr);
}

void AddColumn(HWND list, int index, const wchar_t* title, int width) {
    LVCOLUMNW col = {};
    col.mask = LVCF_TEXT | LVCF_WIDTH | LVCF_SUBITEM;
    col.pszText = const_cast<wchar_t*>(title);
    col.cx = width;
    col.iSubItem = index;
    ListView_InsertColumn(list, index, &col);
}

int InsertRow(HWND list, const std::vector<std::wstring>& cells, LPARAM data) {
    if (!list) return -1;
    LVITEMW item = {};
    item.mask = LVIF_TEXT | LVIF_PARAM;
    item.iItem = ListView_GetItemCount(list);
    item.lParam = data;
    item.pszText = const_cast<wchar_t*>(cells.empty() ? L"" : cells[0].c_str());
    int row = static_cast<int>(SendMessageW(list, LVM_INSERTITEMW, 0,
                                            reinterpret_cast<LPARAM>(&item)));
    if (row < 0) return row;
    for (size_t c = 1; c < cells.size(); ++c) {
        ListView_SetItemText(list, row, static_cast<int>(c),
                             const_cast<wchar_t*>(cells[c].c_str()));
    }
    return row;
}

int SelectedIndex(HWND list) {
    if (!list) return -1;
    int item = ListView_GetNextItem(list, -1, LVNI_SELECTED);
    if (item < 0) return -1;
    LVITEMW info = {};
    info.mask = LVIF_PARAM;
    info.iItem = item;
    if (!ListView_GetItem(list, &info)) return -1;
    return static_cast<int>(info.lParam);
}

void SelectRowByData(HWND list, LPARAM data) {
    if (!list) return;
    int count = ListView_GetItemCount(list);
    for (int i = 0; i < count; ++i) {
        LVITEMW info = {};
        info.mask = LVIF_PARAM;
        info.iItem = i;
        if (ListView_GetItem(list, &info) && info.lParam == data) {
            ListView_SetItemState(list, i, LVIS_SELECTED | LVIS_FOCUSED,
                                  LVIS_SELECTED | LVIS_FOCUSED);
            ListView_EnsureVisible(list, i, FALSE);
            return;
        }
    }
}

// ---------------------------------------------------------------------------
// Layout
// ---------------------------------------------------------------------------

RECT PageRect(const DialogState* st) {
    RECT rc = {};
    if (!st->hwnd) return rc;
    GetClientRect(st->hwnd, &rc);
    int margin = S(10);
    int tabHeader = S(26);
    RECT page = {margin + S(6), margin + tabHeader + S(4), rc.right - margin - S(6),
                 rc.bottom - margin - S(6)};
    if (page.right < page.left) page.right = page.left;
    if (page.bottom < page.top) page.bottom = page.top;
    return page;
}

void Place(HWND h, int x, int y, int w, int hgt) {
    if (!h || w <= 0 || hgt <= 0) return;
    MoveWindow(h, x, y, w, hgt, TRUE);
}

// The received body and attachments are shown for the selected message, whether or
// not the lower pane is composing a reply.
bool ShowMessageDetail(const DialogState* st) {
    return st && st->currentPage == 0 &&
           (st->replyActive || st->selectedMessage.is_object());
}

void UpdateReplyDetailVisibility(DialogState* st) {
    if (!st) return;
    const bool show = ShowMessageDetail(st);
    HWND controls[] = {st->detailLabel, st->msgText, st->filesLabel, st->files,
                       st->btnDownload, st->btnOpenFolder};
    for (HWND h : controls) {
        if (h) ShowWindow(h, show ? SW_SHOW : SW_HIDE);
    }
}

void LayoutChat(DialogState* st, const RECT& pr) {
    const int w = pr.right - pr.left;
    const int hgt = pr.bottom - pr.top;
    if (w < 60 || hgt < 60) return;

    const int composeH = S(172);
    const int rightW = (std::min)(S(460), w / 2);
    const int rx = pr.right - rightW;
    const int lw = rx - pr.left - S(8);
    if (lw < S(120)) return;
    const int hostBottom = pr.bottom - composeH - S(8);

    // Right upper: hosts.
    Place(st->peersLabel, rx, pr.top, rightW - S(80), S(20));
    Place(st->btnRefreshPeers, rx + rightW - S(76), pr.top, S(76), S(22));
    Place(st->peerCount, rx, pr.top + S(24), rightW, S(18));
    Place(st->peers, rx, pr.top + S(44), rightW,
          (std::max)(S(40), hostBottom - static_cast<int>(pr.top) - S(44)));

    // Left: the message list, plus the selected message body and attachments.
    const int msgTop = pr.top;
    const int msgLabelW = S(76);
    Place(st->msgLabel, pr.left, msgTop + S(2), msgLabelW, S(20));
    const int filterW = (std::max)(S(80), (std::min)(S(220), lw - msgLabelW - S(4)));
    Place(st->msgFilter, pr.left + msgLabelW + S(4), msgTop, filterW, S(24));
    const int msgListTop = msgTop + S(28);
    if (ShowMessageDetail(st)) {
        int msgH = (pr.bottom - msgListTop - S(8)) * 45 / 100;
        if (msgH < S(60)) msgH = S(60);
        Place(st->messages, pr.left, msgListTop, lw, msgH);

        const int dy = msgListTop + msgH + S(8);
        const int dh = pr.bottom - dy;
        Place(st->detailLabel, pr.left, dy, lw, S(18));
        int textH = (dh - S(18)) * 55 / 100;
        if (textH < S(40)) textH = S(40);
        Place(st->msgText, pr.left, dy + S(18), lw, textH);

        const int fy = dy + S(18) + textH + S(4);
        Place(st->filesLabel, pr.left, fy, S(200), S(18));
        Place(st->btnDownload, pr.left + lw - S(186), fy, S(88), S(20));
        Place(st->btnOpenFolder, pr.left + lw - S(94), fy, S(94), S(20));
        int filesH = pr.bottom - (fy + S(24));
        if (filesH < S(30)) filesH = S(30);
        Place(st->files, pr.left, fy + S(24), lw, filesH);
    } else {
        int msgH = pr.bottom - msgListTop;
        if (msgH < S(60)) msgH = S(60);
        Place(st->messages, pr.left, msgListTop, lw, msgH);
    }

    // Right lower: compose.
    const int cy = pr.bottom - composeH;
    int x = rx;
    int y = cy;
    const int labelH = S(22);
    Place(st->composeToLabel, x, y + S(3), S(48), labelH);
    x += S(50);
    Place(st->composeTo, x, y, (std::max)(S(160), rightW - S(50)), S(24));

    const int row2 = y + S(30);
    int attachW = S(190);
    int textW = rightW - attachW - S(8);
    if (textW < S(120)) {
        textW = S(120);
        attachW = (std::max)(S(90), rightW - textW - S(8));
    }
    const int attachX = rx + textW + S(8);
    Place(st->composeText, rx, row2, textW, S(84));
    const int abtnW = (std::max)(S(48), (attachW - S(6)) / 2);
    Place(st->btnAttach, attachX, row2, abtnW, S(22));
    Place(st->btnRemoveAttach, attachX + abtnW + S(6), row2, abtnW, S(22));
    Place(st->attachList, attachX, row2 + S(26), attachW, S(84) - S(26));

    const int row3 = row2 + S(88);
    Place(st->composeHint, rx, row3 + S(1), (std::max)(S(80), rightW - S(104)), S(34));
    Place(st->btnSend, rx + rightW - S(96), row3, S(96), S(28));
}

void LayoutLog(DialogState* st, const RECT& pr) {
    const int w = pr.right - pr.left;
    if (w < 60) return;
    int y = pr.top;
    int x = pr.left;
    Place(st->logSinceLabel, x, y + S(4), S(58), S(20));
    x += S(60);
    Place(st->logSince, x, y, S(110), S(24));
    x += S(110) + S(10);
    Place(st->logSearchLabel, x, y + S(4), S(46), S(20));
    x += S(48);
    int searchW = (std::max)(S(120), w - static_cast<int>(x - pr.left) - S(400));
    Place(st->logSearch, x, y, searchW, S(24));
    x += searchW + S(10);
    Place(st->logEventLabel, x, y + S(4), S(42), S(20));
    x += S(44);
    Place(st->logEvent, x, y, S(130), S(24));
    Place(st->btnLogRefresh, pr.right - S(210), y, S(96), S(24));
    Place(st->btnLogFolder, pr.right - S(108), y, S(108), S(24));

    const int listTop = y + S(32);
    Place(st->logList, pr.left, listTop, w, pr.bottom - listTop - S(22));
    Place(st->logCount, pr.left, pr.bottom - S(20), w, S(18));
}

// Right-hand column of the Settings page, beside the LLM handler rows.
// Right-hand column of the Settings page: the trusted peers list and its fields.
// It takes the full page height and shares no rows with the left column, so the
// list never sits under the warning, the apply status or the download row.
void LayoutTrustColumn(DialogState* st, const RECT& pr, int x, int w) {
    if (w < S(160)) return;
    // Wide enough for the "照合するパスワード" label.
    const int labelW = S(124);
    const int fieldX = x + labelW;
    const int fieldW = (std::max)(S(60), w - labelW);
    // Rows below the list: name, address, password, enabled, buttons, hint.
    const int tailH = S(30) * 5 + S(36) + S(48);
    int listH = pr.bottom - pr.top - S(24) - S(8) - tailH;
    if (listH < S(60)) listH = S(60);
    int y = pr.top;
    Place(st->trustLabel, x, y, w, S(20));
    y += S(24);
    Place(st->trustList, x, y, w, listH);
    y += listH + S(8);
    Place(st->trustNameLabel, x, y + S(3), labelW - S(6), S(20));
    Place(st->trustName, fieldX, y, fieldW, S(24));
    y += S(30);
    Place(st->trustAddrLabel, x, y + S(3), labelW - S(6), S(20));
    Place(st->trustAddr, fieldX, y, fieldW, S(24));
    y += S(30);
    Place(st->trustPassLabel, x, y + S(3), labelW - S(6), S(20));
    Place(st->trustPass, fieldX, y, fieldW, S(24));
    y += S(30);
    Place(st->trustEnabled, x, y, S(200), S(24));
    y += S(30);
    Place(st->trustAll, x, y, w, S(24));
    y += S(30);
    Place(st->btnTrustSave, x, y, S(120), S(28));
    Place(st->btnTrustRemove, x + S(128), y, S(90), S(28));
    y += S(36);
    Place(st->trustHint, x, y, w, S(48));
}

void LayoutSettings(DialogState* st, const RECT& pr) {
    const int w = pr.right - pr.left;
    if (w < 60) return;
    const int x = pr.left;
    // Left column: the chat and handler settings. Right column: the trusted peers.
    // Every row of the left column stays inside leftW, so nothing crosses into the
    // trusted peers column.
    const int leftW = (std::max)(S(300), (std::min)(S(420), w - S(260)));
    const int rightX = x + leftW + S(16);
    const int rightW = pr.right - rightX;
    int y = pr.top;

    Place(st->setEnabled, x, y, leftW, S(24));
    y += S(30);
    Place(st->setPortLabel, x, y + S(3), S(70), S(20));
    Place(st->setPort, x + S(76), y, S(90), S(24));
    y += S(30);
    Place(st->setNickLabel, x, y + S(3), S(70), S(20));
    Place(st->setNick, x + S(76), y, leftW - S(76), S(24));
    y += S(30);
    Place(st->setGroupLabel, x, y + S(3), S(70), S(20));
    Place(st->setGroup, x + S(76), y, leftW - S(76), S(24));
    y += S(30);
    Place(st->setHostsLabel, x, y + S(3), S(70), S(20));
    Place(st->setHosts, x + S(76), y, leftW - S(76), S(24));
    y += S(30);
    Place(st->setDownloadLabel, x, y + S(3), S(70), S(20));
    const int browseX = x + leftW - S(94);
    Place(st->setDownload, x + S(76), y,
          (std::max)(S(60), browseX - S(6) - (x + S(76))), S(24));
    Place(st->btnBrowseDownload, browseX, y, S(94), S(24));
    y += S(40);

    Place(st->setHandlerEnabled, x, y, leftW, S(24));
    y += S(30);
    Place(st->setEngineLabel, x, y + S(3), S(70), S(20));
    Place(st->setEngine, x + S(76), y, S(160), S(24));
    y += S(30);
    Place(st->setModelLabel, x, y + S(3), S(70), S(20));
    Place(st->setModel, x + S(76), y, leftW - S(76), S(24));
    y += S(30);
    Place(st->setAgentLabel, x, y + S(3), S(70), S(20));
    Place(st->setAgent, x + S(76), y, leftW - S(76), S(24));
    y += S(30);
    Place(st->setAutoReply, x, y, leftW / 2 - S(4), S(24));
    Place(st->setHiddenJobs, x + leftW / 2, y, leftW - leftW / 2, S(24));
    y += S(30);
    Place(st->setSkipPermissions, x, y, leftW, S(24));
    y += S(40);

    Place(st->btnApply, x, y, S(110), S(28));
    Place(st->setStatus, x + S(120), y + S(5), (std::max)(S(60), leftW - S(120)), S(20));
    y += S(40);

    int warnTop = y;
    int warnBottom = pr.bottom - S(4);
    if (warnBottom - warnTop < S(36)) warnTop = warnBottom - S(36);
    Place(st->setWarning, x, warnTop, leftW, warnBottom - warnTop);

    LayoutTrustColumn(st, pr, rightX, rightW);
}

// Remote hosts page: the host list fills the top, its fields and buttons sit below it.
void LayoutHosts(DialogState* st, const RECT& pr) {
    const int w = pr.right - pr.left;
    if (w < S(200)) return;
    const int x = pr.left;
    const int labelW = S(124);
    const int fieldX = x + labelW;
    const int fieldW = (std::max)(S(60), w - labelW);
    // Rows below the list: name, address, trust name, password, buttons, hint.
    const int tailH = S(30) * 4 + S(36) + S(48);
    int listH = pr.bottom - pr.top - S(8) - tailH;
    if (listH < S(60)) listH = S(60);
    int y = pr.top;
    Place(st->hostList, x, y, w, listH);
    y += listH + S(8);
    Place(st->hostNameLabel, x, y + S(3), labelW - S(6), S(20));
    Place(st->hostName, fieldX, y, fieldW, S(24));
    y += S(30);
    Place(st->hostAddrLabel, x, y + S(3), labelW - S(6), S(20));
    Place(st->hostAddr, fieldX, y, fieldW, S(24));
    y += S(30);
    Place(st->hostTrustLabel, x, y + S(3), labelW - S(6), S(20));
    Place(st->hostTrust, fieldX, y, fieldW, S(24));
    y += S(30);
    Place(st->hostPassLabel, x, y + S(3), labelW - S(6), S(20));
    Place(st->hostPass, fieldX, y, fieldW, S(24));
    y += S(30);
    Place(st->btnHostSave, x, y, S(120), S(28));
    Place(st->btnHostRemove, x + S(128), y, S(90), S(28));
    y += S(36);
    Place(st->hostHint, x, y, w, S(48));
}

void LayoutCurrentPage(DialogState* st) {
    if (!st || !st->hwnd) return;
    RECT rc = {};
    GetClientRect(st->hwnd, &rc);
    int margin = S(10);
    if (st->hwndTab) {
        MoveWindow(st->hwndTab, margin, margin,
                   (std::max)(0, static_cast<int>(rc.right) - margin * 2),
                   (std::max)(0, static_cast<int>(rc.bottom) - margin * 2), TRUE);
    }
    RECT pr = PageRect(st);
    if (st->currentPage == 1) LayoutLog(st, pr);
    else if (st->currentPage == 2) LayoutSettings(st, pr);
    else if (st->currentPage == 3) LayoutHosts(st, pr);
    else LayoutChat(st, pr);
}

void ShowPage(DialogState* st, int page) {
    if (!st) return;
    st->currentPage = page;
    auto show = [](const std::vector<HWND>& list, bool visible) {
        for (HWND h : list) {
            if (h) ShowWindow(h, visible ? SW_SHOW : SW_HIDE);
        }
    };
    show(st->pageChat, page == 0);
    show(st->pageLog, page == 1);
    show(st->pageSettings, page == 2);
    show(st->pageHosts, page == 3);
    if (page == 0) UpdateReplyDetailVisibility(st);
    LayoutCurrentPage(st);
}

// ---------------------------------------------------------------------------
// Tray icon
// ---------------------------------------------------------------------------

void UpdateTitle(DialogState* st) {
    if (!st || !st->hwnd) return;
    std::wstring name = Utf8ToWide(st->nickname);
    if (name.empty()) name = L"Hancho";
    std::wstring title = L"Hancho Chat";
    if (st->unread > 0) {
        title += L" [";
        title += std::to_wstring(st->unread);
        title += L"]";
    }
    title += L" - ";
    title += name;
    if (!st->running) title += T(L" (無効)", L" (disabled)", L" (desactivado)");
    if (title != st->currentTitle) {
        st->currentTitle = title;
        SetWindowTextW(st->hwnd, title.c_str());
    }
}

void ShowMainWindow(DialogState* st) {
    if (!st || !st->hwnd) return;
    if (IsIconic(st->hwnd)) ShowWindow(st->hwnd, SW_RESTORE);
    else ShowWindow(st->hwnd, SW_SHOW);
    BringWindowToTop(st->hwnd);
    // A background process cannot normally take the foreground: attach to the
    // current foreground thread for the call, then detach.
    DWORD fgThread = GetWindowThreadProcessId(GetForegroundWindow(), nullptr);
    DWORD myThread = GetCurrentThreadId();
    bool attached = (fgThread != 0 && fgThread != myThread &&
                     AttachThreadInput(fgThread, myThread, TRUE) != FALSE);
    SetForegroundWindow(st->hwnd);
    BringWindowToTop(st->hwnd);
    SetActiveWindow(st->hwnd);
    if (attached) AttachThreadInput(fgThread, myThread, FALSE);
}

// ---------------------------------------------------------------------------
// Peers / messages
// ---------------------------------------------------------------------------

std::set<std::string> SelectedPeerKeys(DialogState* st) {
    std::set<std::string> keys;
    if (!st || !st->peers) return keys;
    int item = -1;
    while ((item = ListView_GetNextItem(st->peers, item, LVNI_SELECTED)) >= 0) {
        LVITEMW info = {};
        info.mask = LVIF_PARAM;
        info.iItem = item;
        if (!ListView_GetItem(st->peers, &info)) continue;
        int idx = static_cast<int>(info.lParam);
        if (idx < 0 || static_cast<size_t>(idx) >= st->peersJson.size()) continue;
        std::string key = st->peersJson[static_cast<size_t>(idx)].value("key", std::string());
        if (!key.empty()) keys.insert(key);
    }
    return keys;
}

void UpdatePeerCount(DialogState* st) {
    if (!st || !st->peerCount) return;
    wchar_t buf[160] = {};
    swprintf_s(buf, T(L"ホスト: %d  未読: %d", L"Peers: %d  Unread: %d",
                      L"Equipos: %d  Sin leer: %d"),
               static_cast<int>(st->peersJson.size()), st->unread);
    std::wstring text(buf);
    if (text != st->currentPeerCount) {
        st->currentPeerCount = std::move(text);
        SetWindowTextW(st->peerCount, st->currentPeerCount.c_str());
    }
}

void LoadPeers(DialogState* st) {
    if (!st) return;
    nlohmann::json resp;
    if (!IpcCall({{"action", "chat_peers"}}, resp)) return;
    if (!resp.contains("peers") || !resp["peers"].is_array()) return;
    std::set<std::string> selected = SelectedPeerKeys(st);
    st->peerRefreshActive = true;
    st->peersJson.clear();
    for (const auto& p : resp["peers"]) {
        if (p.is_object()) st->peersJson.push_back(p);
    }
    if (st->peers) ListView_DeleteAllItems(st->peers);
    for (size_t i = 0; i < st->peersJson.size(); ++i) {
        const auto& p = st->peersJson[i];
        std::vector<std::wstring> cells = {
            Utf8ToWide(p.value("nickname", std::string())),
            Utf8ToWide(p.value("group", std::string())),
            Utf8ToWide(p.value("host", std::string())),
            p.value("hancho", false) ? L"Hancho" : L""
        };
        InsertRow(st->peers, cells, static_cast<LPARAM>(i));
    }
    for (const auto& key : selected) {
        int count = st->peers ? ListView_GetItemCount(st->peers) : 0;
        for (int i = 0; i < count; ++i) {
            LVITEMW info = {};
            info.mask = LVIF_PARAM;
            info.iItem = i;
            if (!ListView_GetItem(st->peers, &info)) continue;
            int idx = static_cast<int>(info.lParam);
            if (idx < 0 || static_cast<size_t>(idx) >= st->peersJson.size()) continue;
            if (st->peersJson[static_cast<size_t>(idx)].value("key", std::string()) == key) {
                ListView_SetItemState(st->peers, i, LVIS_SELECTED, LVIS_SELECTED);
                break;
            }
        }
    }
    st->peerRefreshActive = false;
    UpdatePeerCount(st);
}

int SelectedMessageIndex(DialogState* st) {
    int idx = SelectedIndex(st ? st->messages : nullptr);
    if (idx < 0 || static_cast<size_t>(idx) >= st->messagesJson.size()) return -1;
    return idx;
}

void UpdateDetailLabels(DialogState* st) {
    if (!st) return;
    const bool outgoing = st->selectedMessage.is_object() &&
                          MsgFlow(st->selectedMessage) == "out";
    if (st->detailLabel) {
        SetWindowTextW(st->detailLabel,
                       outgoing ? T(L"送信本文", L"SENT MESSAGE", L"MENSAJE ENVIADO")
                                : T(L"受信本文", L"RECEIVED MESSAGE", L"MENSAJE RECIBIDO"));
    }
    if (st->filesLabel) {
        SetWindowTextW(st->filesLabel,
                       outgoing ? T(L"送信添付ファイル", L"SENT ATTACHMENTS", L"ADJUNTOS ENVIADOS")
                                : T(L"受信添付ファイル", L"RECEIVED ATTACHMENTS", L"ADJUNTOS RECIBIDOS"));
    }
}

void ClearMessageDetail(DialogState* st) {
    if (!st) return;
    st->selectedMessage = nlohmann::json();
    if (st->msgText) SetWindowTextW(st->msgText, L"");
    if (st->files) ListView_DeleteAllItems(st->files);
    UpdateDetailLabels(st);
    UpdateReplyDetailVisibility(st);
}

void PopulateFiles(DialogState* st, const nlohmann::json& message) {
    if (!st || !st->files) return;
    ListView_DeleteAllItems(st->files);
    if (!message.contains("files") || !message["files"].is_array()) return;
    int i = 0;
    for (const auto& f : message["files"]) {
        if (!f.is_object()) continue;
        uint64_t size = f.value("size", 0ULL);
        uint64_t bytes = f.value("bytes", 0ULL);
        std::wstring progress;
        if (bytes && size) {
            progress = FormatSize(bytes) + L" / " + FormatSize(size);
        } else if (f.contains("error") && f["error"].is_string()) {
            progress = Utf8ToWide(f["error"].get<std::string>());
        }
        std::vector<std::wstring> cells = {
            Utf8ToWide(f.value("name", std::string())),
            FormatSize(size),
            Utf8ToWide(f.value("status", std::string())),
            progress,
            Utf8ToWide(f.value("path", std::string()))
        };
        InsertRow(st->files, cells, static_cast<LPARAM>(i));
        ++i;
    }
}

void SetMessageTimeCell(DialogState* st, int row, const nlohmann::json& msg) {
    if (!st || !st->messages || row < 0) return;
    std::wstring time = TimeText(msg);
    if (!msg.value("read", false) && MsgFlow(msg) != "out") {
        time = L"● " + time;
    }
    ListView_SetItemText(st->messages, row, 0, const_cast<wchar_t*>(time.c_str()));
}

void SelectMessage(DialogState* st, int idx) {
    if (!st || idx < 0 || static_cast<size_t>(idx) >= st->messagesJson.size()) {
        ClearMessageDetail(st);
        return;
    }
    nlohmann::json& msg = st->messagesJson[static_cast<size_t>(idx)];
    st->selectedMessage = msg;
    SetWindowTextW(st->msgText,
                   NormalizeCrLfWide(msg.value("text", std::string())).c_str());
    PopulateFiles(st, msg);
    if (MsgFlow(msg) != "out" && !msg.value("read", false)) {
        uint64_t id = msg.value("id", 0ULL);
        nlohmann::json resp;
        IpcCall({{"action", "chat_read"}, {"ids", nlohmann::json::array({id})}}, resp);
        msg["read"] = true;
        st->selectedMessage = msg;
        for (auto& am : st->allMessagesJson) {
            if (am.value("id", 0ULL) == id) am["read"] = true;
        }
        int row = ListView_GetNextItem(st->messages, -1, LVNI_SELECTED);
        SetMessageTimeCell(st, row, msg);
        InvalidateRect(st->messages, nullptr, FALSE);
    }
    UpdateDetailLabels(st);
    UpdateReplyDetailVisibility(st);
}

// Peer identity used by the message filter. Incoming and outgoing messages both
// carry the counterpart peer in "peer"; local agent messages use key "local".
std::string MessagePeerKey(const nlohmann::json& m) {
    if (m.contains("peer") && m["peer"].is_object()) {
        const auto& p = m["peer"];
        std::string key = p.value("key", std::string());
        if (key.empty()) key = p.value("addr", std::string());
        if (key.empty()) key = p.value("host", std::string());
        if (!key.empty()) return key;
    }
    std::string key = m.value("peer_key", std::string());
    if (!key.empty()) return key;
    return "?";
}

// Rebuilds the peer filter combo (keeps the current selection when the peer still
// exists). Index 0 is "all peers" and maps to an empty filter key.
void RebuildPeerFilterCombo(DialogState* st) {
    if (!st) return;
    std::vector<std::pair<std::string, std::wstring>> options;
    std::set<std::string> seen;
    std::map<std::wstring, int> labelCounts;
    for (const auto& m : st->allMessagesJson) {
        const std::string key = MessagePeerKey(m);
        if (!seen.insert(key).second) continue;
        std::wstring label = PeerText(m);
        options.push_back({key, label});
        ++labelCounts[label];
    }
    bool filterFound = st->messageFilterKey.empty();
    for (const auto& opt : options) {
        if (opt.first == st->messageFilterKey) filterFound = true;
    }
    if (!filterFound) st->messageFilterKey.clear();

    st->filterKeys.clear();
    st->filterKeys.push_back(std::string());
    st->msgFilterRefreshing = true;
    int selected = 0;
    if (st->msgFilter) {
        ComboBox_ResetContent(st->msgFilter);
        ComboBox_AddString(st->msgFilter, T(L"すべてのピア", L"All peers", L"Todos los pares"));
    }
    for (size_t i = 0; i < options.size(); ++i) {
        std::wstring label = options[i].second;
        if (labelCounts[label] > 1) label += L" (" + Utf8ToWide(options[i].first) + L")";
        if (st->msgFilter) ComboBox_AddString(st->msgFilter, label.c_str());
        st->filterKeys.push_back(options[i].first);
        if (options[i].first == st->messageFilterKey) selected = static_cast<int>(i) + 1;
    }
    if (st->msgFilter) ComboBox_SetCurSel(st->msgFilter, selected);
    st->msgFilterRefreshing = false;
}

// Rebuilds messagesJson and the message list rows from allMessagesJson using the
// selected peer filter. Selection and the message detail pane are preserved when
// the selected message is still visible.
void ApplyMessageFilter(DialogState* st) {
    if (!st) return;
    uint64_t selectedId = 0;
    int oldSel = SelectedMessageIndex(st);
    if (oldSel >= 0) selectedId = st->messagesJson[static_cast<size_t>(oldSel)].value("id", 0ULL);

    st->messagesJson.clear();
    for (const auto& m : st->allMessagesJson) {
        if (!st->messageFilterKey.empty() && MessagePeerKey(m) != st->messageFilterKey) continue;
        st->messagesJson.push_back(m);
    }
    if (st->messages) ListView_DeleteAllItems(st->messages);
    // Newest first: the core returns oldest first, so rows are inserted from the end. The row
    // carries the message index in its lParam, so selection does not depend on the row order.
    for (size_t i = st->messagesJson.size(); i-- > 0;) {
        const auto& m = st->messagesJson[i];
        std::wstring time = TimeText(m);
        const std::string flow = MsgFlow(m);
        if (!m.value("read", false) && flow != "out") {
            time = L"● " + time;
        }
        std::vector<std::wstring> cells = {
            time,
            Utf8ToWide(flow),
            PeerText(m),
            AgentsText(m),
            PreviewOf(m.value("text", std::string())),
            FilesText(m),
            Utf8ToWide(m.value("status", std::string()))
        };
        InsertRow(st->messages, cells, static_cast<LPARAM>(i));
    }

    if (selectedId) {
        // Restoring the selection must not re-enter reply mode: the user may
        // have pressed New (or picked a host) after selecting a received message.
        st->messageRefreshActive = true;
        bool restored = false;
        for (size_t i = 0; i < st->messagesJson.size(); ++i) {
            if (st->messagesJson[i].value("id", 0ULL) == selectedId) {
                SelectRowByData(st->messages, static_cast<LPARAM>(i));
                SelectMessage(st, static_cast<int>(i));
                restored = true;
                break;
            }
        }
        st->messageRefreshActive = false;
        if (!restored) ClearMessageDetail(st);
    } else {
        ClearMessageDetail(st);
    }
    if (st->hwnd && st->currentPage == 0) LayoutCurrentPage(st);
}

bool FocusMessageById(DialogState* st, uint64_t id) {
    if (!st || !id || !st->messages) return false;
    for (size_t i = 0; i < st->messagesJson.size(); ++i) {
        if (st->messagesJson[i].value("id", 0ULL) != id) continue;
        ListView_SetItemState(st->messages, -1, 0, LVIS_SELECTED | LVIS_FOCUSED);
        st->messageRefreshActive = true;
        SelectRowByData(st->messages, static_cast<LPARAM>(i));
        SelectMessage(st, static_cast<int>(i));
        st->messageRefreshActive = false;
        ShowPage(st, 0);
        ShowMainWindow(st);
        SetFocus(st->messages);
        return true;
    }
    return false;
}

// Shows the in-window notice at the bottom right of the dialog for a few seconds.
void ShowChatToast(DialogState* st, int count, const nlohmann::json& msg) {
    if (!st || !st->toast) return;
    std::wstring text = count > 1
        ? T(L"新着 ", L"New: ", L"Nuevos: ") + std::to_wstring(count) +
              T(L" 件 ", L" messages ", L" mensajes ")
        : T(L"新着: ", L"New message: ", L"Nuevo mensaje: ");
    text += PeerText(msg) + L" - " + PreviewOf(msg.value("text", std::string()), 60);
    SetWindowTextW(st->toast, text.c_str());
    RECT client{};
    GetClientRect(st->hwnd, &client);
    const int width = std::min<int>(S(440), static_cast<int>(client.right) - S(16));
    const int height = S(30);
    SetWindowPos(st->toast, HWND_TOP, client.right - width - S(8),
                 client.bottom - height - S(8), width, height, SWP_NOACTIVATE);
    ShowWindow(st->toast, SW_SHOWNOACTIVATE);
    SetTimer(st->hwnd, TIMER_TOAST, 5000, nullptr);
}

void LoadMessages(DialogState* st) {
    if (!st) return;
    nlohmann::json req = {
        {"action", "chat_inbox"},
        {"since_id", 0},
        {"include_outgoing", true},
        {"include_unaddressed", true},
        {"limit", 500}
    };
    nlohmann::json resp;
    if (!IpcCall(req, resp)) return;
    if (!resp.contains("messages") || !resp["messages"].is_array()) return;

    st->allMessagesJson.clear();
    for (const auto& m : resp["messages"]) {
        if (m.is_object()) st->allMessagesJson.push_back(m);
    }

    // New incoming messages: toast the newest one and scroll the list to its row. The first
    // load only sets the baseline, so existing messages are not announced.
    int newCount = 0;
    size_t newestIndex = 0;
    uint64_t newestId = 0;
    for (size_t i = 0; i < st->allMessagesJson.size(); ++i) {
        const auto& m = st->allMessagesJson[i];
        if (MsgFlow(m) == "out") continue;
        const uint64_t id = m.value("id", 0ULL);
        if (st->inboxBaselineDone && id > st->seenIncomingId) {
            ++newCount;
            if (id > newestId) {
                newestId = id;
                newestIndex = i;
            }
        }
        st->seenIncomingId = std::max(st->seenIncomingId, id);
    }
    st->inboxBaselineDone = true;

    RebuildPeerFilterCombo(st);
    ApplyMessageFilter(st);

    if (newCount > 0 && st->messages && !st->allMessagesJson.empty()) {
        // Rows run newest first, so the row of messagesJson[i] counts from the end. If the
        // new message is hidden by the peer filter, only show the toast.
        for (size_t i = 0; i < st->messagesJson.size(); ++i) {
            if (st->messagesJson[i].value("id", 0ULL) == newestId) {
                ListView_EnsureVisible(st->messages,
                                       static_cast<int>(st->messagesJson.size() - 1 - i), FALSE);
                break;
            }
        }
        ShowChatToast(st, newCount, st->allMessagesJson[newestIndex]);
    }

    if (st->focusMessageId) {
        bool focused = FocusMessageById(st, st->focusMessageId);
        if (!focused && !st->messageFilterKey.empty()) {
            // The message may be hidden by the peer filter; show all peers and retry.
            st->messageFilterKey.clear();
            RebuildPeerFilterCombo(st);
            ApplyMessageFilter(st);
            focused = FocusMessageById(st, st->focusMessageId);
        }
        if (focused) st->focusMessageId = 0;
    }
}

void PollStatus(DialogState* st) {
    if (!st) return;
    nlohmann::json status;
    if (!IpcCall({{"action", "chat_status"}}, status)) return;
    st->running = status.value("running", false);
    st->unread = static_cast<int>(status.value("unread", 0ULL));
    st->nickname = status.value("nickname", std::string());
    st->downloadDir = status.value("download_dir", std::string());
    uint64_t version = status.value("version", 0ULL);
    UpdateTitle(st);
    UpdatePeerCount(st);
    if (!st->haveVersion || version != st->lastVersion) {
        st->haveVersion = true;
        st->lastVersion = version;
        LoadPeers(st);
        LoadMessages(st);
    }
    if (st->composeHint) {
        std::wstring hint = !st->running
            ? T(L"チャットは無効です（設定タブで有効にしてください）",
                L"Chat is disabled (enable it in Settings)",
                L"El chat está desactivado (actívalo en Ajustes)")
            : T(L"Ctrl+Enter で送信 / 宛先は選択中のホスト、未選択ならローカルエージェント",
                L"Ctrl+Enter sends / To = selected hosts, or local agents when none",
                L"Ctrl+Enter envía / Para = equipos seleccionados o agentes locales");
        if (hint != st->currentComposeHint) {
            st->currentComposeHint = std::move(hint);
            SetWindowTextW(st->composeHint, st->currentComposeHint.c_str());
        }
    }
}

// ---------------------------------------------------------------------------
// Compose
// ---------------------------------------------------------------------------

void RefreshAttachList(DialogState* st) {
    if (!st || !st->attachList) return;
    SendMessageW(st->attachList, LB_RESETCONTENT, 0, 0);
    for (const auto& path : st->attachFiles) {
        std::wstring w = Utf8ToWide(path);
        size_t slash = w.find_last_of(L"\\/");
        std::wstring name = (slash == std::wstring::npos) ? w : w.substr(slash + 1);
        SendMessageW(st->attachList, LB_ADDSTRING, 0,
                     reinterpret_cast<LPARAM>(name.c_str()));
    }
}

void DoAttach(DialogState* st) {
    if (!st) return;
    std::vector<wchar_t> buffer(65536, L'\0');
    OPENFILENAMEW ofn = {};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = st->hwnd;
    ofn.lpstrFilter = L"All files\0*.*\0\0";
    ofn.lpstrFile = buffer.data();
    ofn.nMaxFile = static_cast<DWORD>(buffer.size());
    ofn.Flags = OFN_ALLOWMULTISELECT | OFN_EXPLORER | OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST;
    if (!GetOpenFileNameW(&ofn)) return;
    wchar_t* p = buffer.data();
    std::wstring first = p;
    p += first.size() + 1;
    if (*p == L'\0') {
        st->attachFiles.push_back(WideToUtf8(first));
    } else {
        while (*p) {
            std::wstring name = p;
            p += name.size() + 1;
            st->attachFiles.push_back(WideToUtf8(first + L"\\" + name));
        }
    }
    RefreshAttachList(st);
}

void RemoveSelectedAttachment(DialogState* st) {
    if (!st || !st->attachList) return;
    int sel = static_cast<int>(SendMessageW(st->attachList, LB_GETCURSEL, 0, 0));
    if (sel < 0 || static_cast<size_t>(sel) >= st->attachFiles.size()) return;
    st->attachFiles.erase(st->attachFiles.begin() + sel);
    RefreshAttachList(st);
}

void ResetReply(DialogState* st) {
    if (!st) return;
    st->replyActive = false;
    st->replyPeerKey.clear();
    st->replyLabel.clear();
    st->replyToId = 0;
    if (st->composeTo) {
        ComboBox_DeleteString(st->composeTo, 2);
        ComboBox_InsertString(st->composeTo, 2, T(L"返信", L"Reply", L"Responder"));
        ComboBox_SetCurSel(st->composeTo, 0);
        EnableWindow(st->composeTo, TRUE);
    }
    UpdateReplyDetailVisibility(st);
}

void DoSend(DialogState* st) {
    if (!st) return;
    std::string text = GetTextUtf8(st->composeText);
    if (Trim(text).empty() && st->attachFiles.empty()) {
        MessageBeep(MB_ICONWARNING);
        return;
    }
    // The sender identity is the agent name configured in Settings (chat.handler.agent).
    std::string fromAgent;
    {
        nlohmann::json cfg = nlohmann::json::parse(ReadConfigText(), nullptr, false);
        nlohmann::json chat = ChatBlock(cfg);
        if (chat.contains("handler") && chat["handler"].is_object()) {
            fromAgent = Trim(chat["handler"].value("agent", std::string()));
        }
        const std::string nick = Trim(chat.value("nickname", std::string()));
        if (fromAgent.empty() || fromAgent == "noname-llm") {
            fromAgent = AutoAgentName(nick);
        }
    }
    int target = st->composeTo ? ComboBox_GetCurSel(st->composeTo) : 0;
    if (st->replyActive && !st->replyPeerKey.empty()) target = 2;
    std::vector<std::string> targets;
    if (target == 1) {
        targets.push_back("local");
    } else if (target == 2 && !st->replyPeerKey.empty()) {
        targets.push_back(st->replyPeerKey);
    } else {
        std::set<std::string> keys = SelectedPeerKeys(st);
        targets.assign(keys.begin(), keys.end());
        if (targets.empty()) targets.push_back("local");
    }

    bool allOk = true;
    std::string firstError;
    for (const auto& to : targets) {
        nlohmann::json req = {
            {"action", "chat_send"},
            {"to", to},
            {"text", text},
            {"from_peer", fromAgent},
            {"from_agent", fromAgent}
        };
        if (!st->attachFiles.empty()) req["files"] = st->attachFiles;
        if (target == 2 && st->replyToId) req["reply_to"] = st->replyToId;
        nlohmann::json resp;
        if (!IpcCall(req, resp) || !resp.value("ok", false)) {
            allOk = false;
            if (firstError.empty()) firstError = JsonError(resp, "IPC request failed");
        }
    }
    if (!allOk) {
        MessageBoxW(st->hwnd, Utf8ToWide(firstError).c_str(),
                    T(L"送信できませんでした", L"Send failed", L"Error al enviar"),
                    MB_ICONERROR | MB_OK);
        return;
    }
    SetWindowTextW(st->composeText, L"");
    st->attachFiles.clear();
    RefreshAttachList(st);
    ResetReply(st);
    SetTimer(st->hwnd, TIMER_RELOAD, 400, nullptr);
}

// Reply mode: the message list picks the counterpart, so the destination cannot be
// changed here. The lower pane stays in reply mode until New is pressed or a send succeeds.
void EnterReplyMode(DialogState* st, int idx) {
    if (!st || idx < 0 || static_cast<size_t>(idx) >= st->messagesJson.size()) return;
    const nlohmann::json& m = st->messagesJson[static_cast<size_t>(idx)];
    if (MsgFlow(m) == "out") return;
    std::string peerKey;
    if (m.contains("peer") && m["peer"].is_object()) {
        peerKey = m["peer"].value("key", std::string());
    }
    if (peerKey.empty()) peerKey = "local";
    st->replyActive = true;
    st->replyPeerKey = peerKey;
    st->replyToId = m.value("id", 0ULL);
    st->replyLabel = PeerText(m);
    if (m.contains("peer") && m["peer"].is_object()) {
        const auto& p = m["peer"];
        const std::string nick = p.value("nickname", std::string());
        const std::string host = p.value("host", std::string());
        if (!nick.empty() && !host.empty() && host != nick) {
            st->replyLabel += L"  ";
            st->replyLabel += Utf8ToWide(host);
        }
    }
    if (st->composeTo) {
        std::wstring label = T(L"返信: ", L"Reply to: ", L"Responder a: ");
        label += st->replyLabel;
        ComboBox_DeleteString(st->composeTo, 2);
        ComboBox_InsertString(st->composeTo, 2, label.c_str());
        ComboBox_SetCurSel(st->composeTo, 2);
    }
    UpdateReplyDetailVisibility(st);
}

// Reply mode without a message (nothing selected): show empty body/attachments.
void EnterEmptyReplyMode(DialogState* st) {
    if (!st) return;
    st->replyActive = true;
    st->replyPeerKey.clear();
    st->replyToId = 0;
    st->replyLabel.clear();
    if (st->msgText) SetWindowTextW(st->msgText, L"");
    if (st->files) ListView_DeleteAllItems(st->files);
    if (st->composeTo) {
        ComboBox_DeleteString(st->composeTo, 2);
        ComboBox_InsertString(st->composeTo, 2, T(L"返信", L"Reply", L"Responder"));
        ComboBox_SetCurSel(st->composeTo, 2);
    }
    UpdateReplyDetailVisibility(st);
}

// ---------------------------------------------------------------------------
// Attachments
// ---------------------------------------------------------------------------

int SelectedFileIndex(DialogState* st) {
    return SelectedIndex(st ? st->files : nullptr);
}

void DoDownload(DialogState* st) {
    if (!st) return;
    int idx = SelectedMessageIndex(st);
    if (idx < 0) {
        MessageBeep(MB_ICONWARNING);
        return;
    }
    const nlohmann::json& m = st->messagesJson[static_cast<size_t>(idx)];
    uint64_t id = m.value("id", 0ULL);
    int64_t fileId = -1;
    int fi = SelectedFileIndex(st);
    if (fi >= 0 && m.contains("files") && m["files"].is_array() &&
        static_cast<size_t>(fi) < m["files"].size()) {
        fileId = m["files"][static_cast<size_t>(fi)].value("file_id", static_cast<int64_t>(-1));
    }
    nlohmann::json resp;
    nlohmann::json req = {
        {"action", "chat_download"},
        {"message_id", id},
        {"file_id", fileId},
        {"wait", false}
    };
    if (!IpcCall(req, resp) || !resp.value("ok", false)) {
        std::string err = JsonError(resp, "IPC request failed");
        MessageBoxW(st->hwnd, Utf8ToWide(err).c_str(),
                    T(L"ダウンロードできません", L"Download failed", L"Error al descargar"),
                    MB_ICONERROR | MB_OK);
        return;
    }
    SetTimer(st->hwnd, TIMER_RELOAD, 900, nullptr);
}

void OpenFolder(const std::wstring& path) {
    if (path.empty()) return;
    ShellExecuteW(nullptr, L"open", path.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
}

void DoOpenDownloadFolder(DialogState* st) {
    if (!st) return;
    std::wstring target;
    int fi = SelectedFileIndex(st);
    if (fi >= 0 && st->selectedMessage.contains("files") &&
        st->selectedMessage["files"].is_array() &&
        static_cast<size_t>(fi) < st->selectedMessage["files"].size()) {
        std::string p = st->selectedMessage["files"][static_cast<size_t>(fi)]
                            .value("path", std::string());
        if (!p.empty()) {
            std::wstring w = Utf8ToWide(p);
            size_t slash = w.find_last_of(L"\\/");
            if (slash != std::wstring::npos) target = w.substr(0, slash);
        }
    }
    if (target.empty() && !st->downloadDir.empty()) target = Utf8ToWide(st->downloadDir);
    if (target.empty()) target = PathJoinWide(GetEffectiveDataDirectoryWide(), L"chat\\files");
    OpenFolder(target);
}

// ---------------------------------------------------------------------------
// Drag and drop
// ---------------------------------------------------------------------------

void AddAttachmentPaths(DialogState* st, const std::vector<std::wstring>& paths) {
    if (!st || paths.empty()) return;
    for (const auto& path : paths) {
        std::string utf8 = WideToUtf8(path);
        if (utf8.empty()) continue;
        if (std::find(st->attachFiles.begin(), st->attachFiles.end(), utf8) ==
            st->attachFiles.end()) {
            st->attachFiles.push_back(utf8);
        }
    }
    RefreshAttachList(st);
}

LRESULT CALLBACK AttachListProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam,
                                UINT_PTR, DWORD_PTR) {
    if (msg == WM_DROPFILES) {
        HDROP drop = reinterpret_cast<HDROP>(wParam);
        std::vector<std::wstring> paths;
        UINT count = DragQueryFileW(drop, 0xFFFFFFFF, nullptr, 0);
        for (UINT i = 0; i < count; ++i) {
            UINT len = DragQueryFileW(drop, i, nullptr, 0);
            if (!len) continue;
            std::wstring path(len + 1, L'\0');
            DragQueryFileW(drop, i, &path[0], len + 1);
            path.resize(len);
            DWORD attr = GetFileAttributesW(path.c_str());
            if (attr == INVALID_FILE_ATTRIBUTES || (attr & FILE_ATTRIBUTE_DIRECTORY)) continue;
            paths.push_back(path);
        }
        DragFinish(drop);
        if (g_state) AddAttachmentPaths(g_state, paths);
        return 0;
    }
    return DefSubclassProc(hwnd, msg, wParam, lParam);
}

class ChatFileEnumFormatEtc : public IEnumFORMATETC {
public:
    STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == IID_IUnknown || riid == IID_IEnumFORMATETC) {
            *ppv = static_cast<IEnumFORMATETC*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return ++ref_; }
    STDMETHODIMP_(ULONG) Release() override {
        ULONG remaining = --ref_;
        if (!remaining) delete this;
        return remaining;
    }
    STDMETHODIMP Next(ULONG celt, FORMATETC* rgelt, ULONG* pceltFetched) override {
        if (pceltFetched) *pceltFetched = 0;
        if (!rgelt || !celt || pos_) return S_FALSE;
        rgelt[0] = {CF_HDROP, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL};
        if (pceltFetched) *pceltFetched = 1;
        pos_ = 1;
        return S_OK;
    }
    STDMETHODIMP Skip(ULONG celt) override {
        if (celt > 1 - pos_) {
            pos_ = 1;
            return S_FALSE;
        }
        pos_ += celt;
        return S_OK;
    }
    STDMETHODIMP Reset() override {
        pos_ = 0;
        return S_OK;
    }
    STDMETHODIMP Clone(IEnumFORMATETC** ppEnum) override {
        if (!ppEnum) return E_POINTER;
        *ppEnum = new ChatFileEnumFormatEtc();
        return S_OK;
    }

private:
    ULONG ref_ = 1;
    ULONG pos_ = 0;
};

class ChatFileDataObject : public IDataObject {
public:
    explicit ChatFileDataObject(HGLOBAL drop) : drop_(drop) {}
    ~ChatFileDataObject() {
        if (drop_) GlobalFree(drop_);
    }

    STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == IID_IUnknown || riid == IID_IDataObject) {
            *ppv = static_cast<IDataObject*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return ++ref_; }
    STDMETHODIMP_(ULONG) Release() override {
        ULONG remaining = --ref_;
        if (!remaining) delete this;
        return remaining;
    }

    STDMETHODIMP GetData(FORMATETC* pfe, STGMEDIUM* pmed) override {
        if (!pfe || !pmed) return E_POINTER;
        if (pfe->cfFormat != CF_HDROP || !(pfe->tymed & TYMED_HGLOBAL) ||
            pfe->dwAspect != DVASPECT_CONTENT || pfe->lindex != -1) {
            return DV_E_FORMATETC;
        }
        HGLOBAL copy = reinterpret_cast<HGLOBAL>(
            OleDuplicateData(drop_, CF_HDROP, GMEM_MOVEABLE));
        if (!copy) return E_OUTOFMEMORY;
        pmed->tymed = TYMED_HGLOBAL;
        pmed->hGlobal = copy;
        pmed->pUnkForRelease = nullptr;
        return S_OK;
    }
    STDMETHODIMP GetDataHere(FORMATETC*, STGMEDIUM*) override { return E_NOTIMPL; }
    STDMETHODIMP QueryGetData(FORMATETC* pfe) override {
        if (!pfe) return E_POINTER;
        if (pfe->cfFormat == CF_HDROP && (pfe->tymed & TYMED_HGLOBAL) &&
            pfe->dwAspect == DVASPECT_CONTENT && pfe->lindex == -1) {
            return S_OK;
        }
        return S_FALSE;
    }
    STDMETHODIMP GetCanonicalFormatEtc(FORMATETC* pfeIn, FORMATETC* pfeOut) override {
        if (!pfeIn || !pfeOut) return E_POINTER;
        *pfeOut = *pfeIn;
        return DATA_S_SAMEFORMATETC;
    }
    STDMETHODIMP SetData(FORMATETC*, STGMEDIUM*, BOOL) override { return E_NOTIMPL; }
    STDMETHODIMP EnumFormatEtc(DWORD dir, IEnumFORMATETC** ppEnum) override {
        if (!ppEnum) return E_POINTER;
        *ppEnum = nullptr;
        if (dir != DATADIR_GET) return E_NOTIMPL;
        *ppEnum = new ChatFileEnumFormatEtc();
        return S_OK;
    }
    STDMETHODIMP DAdvise(FORMATETC*, DWORD, IAdviseSink*, DWORD*) override {
        return OLE_E_ADVISENOTSUPPORTED;
    }
    STDMETHODIMP DUnadvise(DWORD) override { return OLE_E_ADVISENOTSUPPORTED; }
    STDMETHODIMP EnumDAdvise(IEnumSTATDATA**) override { return OLE_E_ADVISENOTSUPPORTED; }

private:
    ULONG ref_ = 1;
    HGLOBAL drop_ = nullptr;
};

class ChatFileDropSource : public IDropSource {
public:
    STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == IID_IUnknown || riid == IID_IDropSource) {
            *ppv = static_cast<IDropSource*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return ++ref_; }
    STDMETHODIMP_(ULONG) Release() override {
        ULONG remaining = --ref_;
        if (!remaining) delete this;
        return remaining;
    }
    STDMETHODIMP QueryContinueDrag(BOOL fEscapePressed, DWORD grfKeyState) override {
        if (fEscapePressed) return DRAGDROP_S_CANCEL;
        if (!(grfKeyState & MK_LBUTTON)) return DRAGDROP_S_DROP;
        return S_OK;
    }
    STDMETHODIMP GiveFeedback(DWORD) override { return DRAGDROP_S_USEDEFAULTCURSORS; }

private:
    ULONG ref_ = 1;
};

HGLOBAL MakeFileDrop(const std::wstring& path) {
    SIZE_T bytes = (path.size() + 1) * sizeof(wchar_t);
    HGLOBAL drop = GlobalAlloc(GMEM_MOVEABLE | GMEM_ZEROINIT,
                               sizeof(DROPFILES) + bytes + sizeof(wchar_t));
    if (!drop) return nullptr;
    auto* files = static_cast<DROPFILES*>(GlobalLock(drop));
    if (!files) {
        GlobalFree(drop);
        return nullptr;
    }
    files->pFiles = sizeof(DROPFILES);
    files->fWide = TRUE;
    CopyMemory(reinterpret_cast<BYTE*>(files) + sizeof(DROPFILES), path.c_str(), bytes);
    GlobalUnlock(drop);
    return drop;
}

void StartReceivedFileDrag(DialogState* st, int row) {
    if (!st || !g_dragOleReady || row < 0) return;
    auto it = st->selectedMessage.find("files");
    if (it == st->selectedMessage.end() || !it->is_array() ||
        static_cast<size_t>(row) >= it->size()) {
        return;
    }
    std::wstring path = Utf8ToWide(
        (*it)[static_cast<size_t>(row)].value("path", std::string()));
    if (path.empty()) {
        MessageBeep(MB_ICONWARNING);
        return;
    }
    DWORD attr = GetFileAttributesW(path.c_str());
    if (attr == INVALID_FILE_ATTRIBUTES || (attr & FILE_ATTRIBUTE_DIRECTORY)) {
        MessageBeep(MB_ICONWARNING);
        return;
    }
    HGLOBAL drop = MakeFileDrop(path);
    if (!drop) return;
    auto data = new ChatFileDataObject(drop);
    auto source = new ChatFileDropSource();
    DWORD effect = 0;
    DoDragDrop(data, source, DROPEFFECT_COPY, &effect);
    source->Release();
    data->Release();
}

LRESULT CALLBACK ReceivedFilesProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam,
                                   UINT_PTR, DWORD_PTR) {
    DialogState* st = g_state;
    if (st) {
        if (msg == WM_LBUTTONDOWN) {
            POINT pt = {GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
            LVHITTESTINFO hit = {};
            hit.pt = pt;
            int row = ListView_HitTest(hwnd, &hit);
            st->fileDragPt = pt;
            st->fileDragRow = (row >= 0 && (hit.flags & LVHT_ONITEM)) ? row : -1;
            st->fileDragPending = st->fileDragRow >= 0;
        } else if (msg == WM_MOUSEMOVE && st->fileDragPending && (wParam & MK_LBUTTON)) {
            int dx = GET_X_LPARAM(lParam) - st->fileDragPt.x;
            int dy = GET_Y_LPARAM(lParam) - st->fileDragPt.y;
            int threshold = (std::max)(1, GetSystemMetrics(SM_CXDRAG));
            if (dx * dx + dy * dy >= threshold * threshold) {
                st->fileDragPending = false;
                StartReceivedFileDrag(st, st->fileDragRow);
                return 0;
            }
        } else if (msg == WM_LBUTTONUP || msg == WM_CANCELMODE) {
            st->fileDragPending = false;
        }
    }
    return DefSubclassProc(hwnd, msg, wParam, lParam);
}

// ---------------------------------------------------------------------------
// Log
// ---------------------------------------------------------------------------

// Opens the saved attachment of a log row (file_sent / file_received) in its default app.
void OpenLogAttachment(DialogState* st, int row) {
    if (!st || row < 0 || static_cast<size_t>(row) >= st->logPaths.size()) return;
    const std::string& path = st->logPaths[static_cast<size_t>(row)];
    if (path.empty()) {
        MessageBeep(MB_ICONWARNING);
        return;
    }
    const std::wstring wpath = Utf8ToWide(path);
    if (GetFileAttributesW(wpath.c_str()) == INVALID_FILE_ATTRIBUTES) {
        MessageBoxW(st->hwnd, wpath.c_str(),
                    T(L"ファイルが見つかりません", L"File not found", L"Archivo no encontrado"),
                    MB_ICONWARNING | MB_OK);
        return;
    }
    ShellExecuteW(nullptr, L"open", wpath.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
}

void LoadLog(DialogState* st) {
    if (!st) return;
    std::string since = "7d";
    int sinceIdx = st->logSince ? ComboBox_GetCurSel(st->logSince) : 1;
    if (sinceIdx == 0) since = "today";
    else if (sinceIdx == 2) since = "30d";
    std::string query = GetTextUtf8(st->logSearch);
    std::string event;
    int eventIdx = st->logEvent ? ComboBox_GetCurSel(st->logEvent) : 0;
    static const char* events[] = {"", "recv", "send", "local", "status", "file_sent",
                                   "file_received"};
    if (eventIdx > 0 && eventIdx < static_cast<int>(sizeof(events) / sizeof(events[0]))) {
        event = events[eventIdx];
    }
    nlohmann::json req = {
        {"action", "chat_log"},
        {"since", since},
        {"query", query},
        {"limit", 1000}
    };
    if (!event.empty()) req["event"] = event;
    nlohmann::json resp;
    if (!IpcCall(req, resp)) return;
    st->logDir = resp.value("log_dir", std::string());
    if (st->logList) ListView_DeleteAllItems(st->logList);
    st->logPaths.clear();
    if (!resp.contains("entries") || !resp["entries"].is_array()) return;
    int count = 0;
    for (const auto& e : resp["entries"]) {
        if (!e.is_object()) continue;
        std::wstring peer;
        if (e.contains("peer")) {
            if (e["peer"].is_object()) peer = PeerText(e["peer"]);
            else if (e["peer"].is_string()) peer = Utf8ToWide(e["peer"].get<std::string>());
        }
        const std::string attachPath = e.value("path", std::string());
        st->logPaths.push_back(attachPath);
        std::wstring detail = Utf8ToWide(e.value("text", std::string()));
        if (detail.empty()) {
            std::string status = e.value("status", std::string());
            std::string error = e.value("error", std::string());
            // A file row shows its saved path; double-click opens it.
            detail = Utf8ToWide(!attachPath.empty() ? attachPath
                                : (!status.empty() ? status : error));
        }
        std::string fromStr = e.value("from_peer", std::string());
        if (fromStr.empty()) fromStr = e.value("from_agent", std::string());
        std::string toStr = e.value("to_peer", std::string());
        if (toStr.empty()) toStr = e.value("to_agent", std::string());
        std::wstring from = Utf8ToWide(fromStr);
        std::wstring to = Utf8ToWide(toStr);
        std::vector<std::wstring> cells = {
            Utf8ToWide(e.value("logged_at", e.value("time", std::string()))),
            Utf8ToWide(e.value("event", std::string())),
            peer,
            from,
            to,
            TruncateW(detail, 160)
        };
        InsertRow(st->logList, cells, static_cast<LPARAM>(count));
        ++count;
    }
    if (st->logCount) {
        wchar_t buf[160] = {};
        swprintf_s(buf, T(L"%d 件のログ", L"%d log entries", L"%d entradas de registro"),
                   count);
        SetWindowTextW(st->logCount, buf);
    }
}

// ---------------------------------------------------------------------------
// Settings
// ---------------------------------------------------------------------------

void SetCheck(HWND h, bool on) {
    if (!h) return;
    if (g_state) g_state->checkState[h] = on;
    InvalidateRect(h, nullptr, TRUE);
}

bool GetCheck(HWND h) {
    if (!h || !g_state) return false;
    auto it = g_state->checkState.find(h);
    return it != g_state->checkState.end() && it->second;
}

// ---------------------------------------------------------------------------
// Trust list (Settings page)
// ---------------------------------------------------------------------------

void TrustListSelectionChanged(DialogState* st) {
    if (!st || !st->trustList) return;
    const int sel = static_cast<int>(SendMessageW(st->trustList, LB_GETCURSEL, 0, 0));
    if (sel < 0 || sel >= static_cast<int>(st->trustPeers.size())) return;
    const TrustedPeer& p = st->trustPeers[static_cast<size_t>(sel)];
    SetTextUtf8(st->trustName, p.name);
    SetTextUtf8(st->trustAddr, p.address);
    SetTextUtf8(st->trustPass, std::string());
    SetCheck(st->trustEnabled, p.enabled);
}

void RefreshTrustList(DialogState* st, const std::string& selectName = std::string()) {
    if (!st || !st->trustList) return;
    SendMessageW(st->trustList, LB_RESETCONTENT, 0, 0);
    int select = -1;
    for (size_t i = 0; i < st->trustPeers.size(); ++i) {
        const TrustedPeer& p = st->trustPeers[i];
        std::wstring label = Utf8ToWide(p.name);
        if (!p.address.empty()) label += L"  (" + Utf8ToWide(p.address) + L")";
        if (!p.enabled) {
            label += T(L"  [無効]", L"  [disabled]", L"  [desactivado]");
        }
        SendMessageW(st->trustList, LB_ADDSTRING, 0, reinterpret_cast<LPARAM>(label.c_str()));
        if (!selectName.empty() && p.name == selectName) select = static_cast<int>(i);
    }
    if (select >= 0) SendMessageW(st->trustList, LB_SETCURSEL, select, 0);
    TrustListSelectionChanged(st);
}

// Writes only chat.trusted_peers to the config. The other Settings fields keep their saved
// values until "適用", so a trusted peer change is stored at once without applying them.
bool SaveTrustedPeersNow(DialogState* st) {
    nlohmann::json patch = {{"chat", {{"trusted_peers", TrustedPeersToJson(st->trustPeers)}}}};
    nlohmann::json resp;
    if (!IpcCall({{"action", "config_set"}, {"config", patch}}, resp) ||
        !resp.value("ok", false)) {
        std::string err = JsonError(resp, "IPC request failed");
        MessageBoxW(st->hwnd, Utf8ToWide(err).c_str(),
                    T(L"信頼リストを保存できません", L"Could not save trusted peers",
                      L"No se pudo guardar la lista de confianza"),
                    MB_ICONWARNING | MB_OK);
        return false;
    }
    return true;
}

void DoSaveTrustPeer(DialogState* st) {
    if (!st) return;
    const std::string name = Trim(GetTextUtf8(st->trustName));
    const std::string address = Trim(GetTextUtf8(st->trustAddr));
    const std::string password = GetTextUtf8(st->trustPass);
    const bool enabled = GetCheck(st->trustEnabled);

    auto existing = std::find_if(st->trustPeers.begin(), st->trustPeers.end(),
                                 [&name](const TrustedPeer& p) { return p.name == name; });
    if (existing != st->trustPeers.end() && password.empty()) {
        // Same name and no new password: keep the stored hash, change only address and enabled.
        existing->address = address;
        existing->enabled = enabled;
    } else {
        TrustedPeer peer;
        std::string err;
        if (!MakeTrustedPeer(name, address, password, peer, err)) {
            MessageBoxW(st->hwnd, Utf8ToWide(err).c_str(),
                        T(L"信頼リスト", L"Trusted peers", L"Equipos de confianza"),
                        MB_ICONWARNING | MB_OK);
            return;
        }
        peer.enabled = enabled;
        UpsertTrustedPeer(st->trustPeers, peer);
    }
    SetTextUtf8(st->trustPass, std::string());
    RefreshTrustList(st, name);
    if (SaveTrustedPeersNow(st) && st->setStatus) {
        SetWindowTextW(st->setStatus,
                       T(L"信頼リストを保存しました",
                         L"Trusted peers saved",
                         L"Lista de confianza guardada"));
    }
}

void DoRemoveTrustPeer(DialogState* st) {
    if (!st || !st->trustList) return;
    const int sel = static_cast<int>(SendMessageW(st->trustList, LB_GETCURSEL, 0, 0));
    if (sel < 0 || sel >= static_cast<int>(st->trustPeers.size())) return;
    st->trustPeers.erase(st->trustPeers.begin() + sel);
    SetTextUtf8(st->trustName, std::string());
    SetTextUtf8(st->trustAddr, std::string());
    SetTextUtf8(st->trustPass, std::string());
    RefreshTrustList(st);
    if (SaveTrustedPeersNow(st) && st->setStatus) {
        SetWindowTextW(st->setStatus,
                       T(L"信頼リストを保存しました",
                         L"Trusted peers saved",
                         L"Lista de confianza guardada"));
    }
}

// ---------------------------------------------------------------------------
// Remote hosts page: the hosts this PC connects to, with the trust name and the password
// used to log in. Stored in hosts.json, the app settings file.
// ---------------------------------------------------------------------------

void ShowHostError(HWND owner, const std::wstring& text) {
    MessageBoxW(owner, text.c_str(), T(L"接続先", L"Remote hosts", L"Equipos remotos"),
                MB_ICONWARNING | MB_OK);
}

void RefreshHostList(DialogState* st, const std::string& selectName) {
    if (!st || !st->hostList) return;
    SendMessageW(st->hostList, LB_RESETCONTENT, 0, 0);
    int select = -1;
    for (size_t i = 0; i < st->hostEntries.size(); ++i) {
        const pc::RemoteHost& h = st->hostEntries[i];
        std::string label = h.name + "  " + h.address;
        if (!h.trustName.empty()) label += "  [" + h.trustName + "]";
        SendMessageW(st->hostList, LB_ADDSTRING, 0,
                     reinterpret_cast<LPARAM>(Utf8ToWide(label).c_str()));
        if (!selectName.empty() && h.name == selectName) select = static_cast<int>(i);
    }
    if (select >= 0) SendMessageW(st->hostList, LB_SETCURSEL, select, 0);
}

void CreateHostControls(DialogState* st) {
    HWND hwnd = st->hwnd;
    st->hostList = CreateWindowExW(WS_EX_CLIENTEDGE, L"LISTBOX", L"",
                                   WS_CHILD | WS_VISIBLE | WS_VSCROLL | LBS_NOTIFY |
                                       LBS_NOINTEGRALHEIGHT,
                                   0, 0, 10, 10, hwnd,
                                   reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_HOST_LIST)),
                                   GetModuleHandleW(nullptr), nullptr);
    st->hostNameLabel = MakeStatic(hwnd, IDC_HOST_NAME_LABEL, T(L"接続先名", L"Host name", L"Nombre"));
    st->hostName = MakeEdit(hwnd, IDC_HOST_NAME, ES_AUTOHSCROLL);
    st->hostAddrLabel = MakeStatic(hwnd, IDC_HOST_ADDR_LABEL, T(L"アドレス", L"Address", L"Dirección"));
    st->hostAddr = MakeEdit(hwnd, IDC_HOST_ADDR, ES_AUTOHSCROLL);
    SendMessageW(st->hostAddr, EM_SETCUEBANNER, TRUE,
                 reinterpret_cast<LPARAM>(T(L"例: 192.168.1.20:9137", L"e.g. 192.168.1.20:9137",
                                            L"p. ej. 192.168.1.20:9137")));
    st->hostTrustLabel = MakeStatic(hwnd, IDC_HOST_TRUST_LABEL,
                                    T(L"信頼名", L"Trust name", L"Nombre de confianza"));
    st->hostTrust = MakeEdit(hwnd, IDC_HOST_TRUST, ES_AUTOHSCROLL);
    st->hostPassLabel = MakeStatic(hwnd, IDC_HOST_PASS_LABEL,
                                   T(L"照合するパスワード", L"Password to verify",
                                     L"Contraseña a comprobar"));
    st->hostPass = MakeEdit(hwnd, IDC_HOST_PASS, ES_AUTOHSCROLL | ES_PASSWORD);
    SendMessageW(st->hostPass, EM_SETCUEBANNER, TRUE,
                 reinterpret_cast<LPARAM>(T(L"変更するときだけ入力", L"Type only to change it",
                                            L"Escribe solo para cambiarla")));
    st->btnHostSave = MakeButton(hwnd, IDC_BTN_HOST_SAVE,
                                 T(L"追加・更新", L"Add / update", L"Añadir / actualizar"));
    st->btnHostRemove = MakeButton(hwnd, IDC_BTN_HOST_REMOVE,
                                   T(L"削除", L"Remove", L"Quitar"));
    st->hostHint = MakeStatic(hwnd, IDC_HOST_HINT,
        T(L"信頼リストに登録した信頼名とパスワードを、接続先ごとに入れます。\n"
          L"パスワードは hosts.json（アプリの設定ファイル）に平文で保存されます。",
          L"Enter the trust name and the password registered in the trusted peers list.\n"
          L"The password is stored in plain text in hosts.json (the app settings file).",
          L"Introduce el nombre de confianza y la contraseña registrados en la lista de confianza.\n"
          L"La contraseña se guarda en texto plano en hosts.json (archivo de ajustes)."));
    st->pageHosts = {st->hostList, st->hostNameLabel, st->hostName, st->hostAddrLabel,
                     st->hostAddr, st->hostTrustLabel, st->hostTrust, st->hostPassLabel,
                     st->hostPass, st->btnHostSave, st->btnHostRemove, st->hostHint};
}

void LoadHostPage(DialogState* st) {
    if (!st) return;
    pc::HostRegistry registry;
    std::string err;
    if (!registry.Load(err)) ShowHostError(st->hwnd, Utf8ToWide(err));
    st->hostEntries = registry.List();
    RefreshHostList(st, std::string());
}

void HostListSelectionChanged(DialogState* st) {
    if (!st || !st->hostList) return;
    const int sel = static_cast<int>(SendMessageW(st->hostList, LB_GETCURSEL, 0, 0));
    if (sel < 0 || sel >= static_cast<int>(st->hostEntries.size())) return;
    const pc::RemoteHost& h = st->hostEntries[static_cast<size_t>(sel)];
    SetTextUtf8(st->hostName, h.name);
    SetTextUtf8(st->hostAddr, h.address);
    SetTextUtf8(st->hostTrust, h.trustName);
    SetTextUtf8(st->hostPass, std::string());
}

void DoSaveRemoteHost(DialogState* st) {
    if (!st) return;
    pc::RemoteHost host;
    host.name = Trim(GetTextUtf8(st->hostName));
    host.address = Trim(GetTextUtf8(st->hostAddr));
    host.trustName = Trim(GetTextUtf8(st->hostTrust));
    const std::string password = GetTextUtf8(st->hostPass);

    pc::HostRegistry registry;
    std::string err;
    if (!registry.Load(err)) {
        ShowHostError(st->hwnd, Utf8ToWide(err));
        return;
    }
    pc::RemoteHost current;
    if (registry.Get(host.name, current)) {
        // Keep the stored fields that this page does not edit.
        host.tokenEnv = current.tokenEnv;
        host.tokenCredential = current.tokenCredential;
        host.enabled = current.enabled;
        host.trustPassword = current.trustPassword;
    }
    if (!password.empty()) host.trustPassword = password;
    if (host.trustName.empty()) {
        ShowHostError(st->hwnd, T(L"信頼名を入力してください。", L"Enter a trust name.",
                                  L"Introduce un nombre de confianza."));
        return;
    }
    if (host.trustPassword.empty()) {
        ShowHostError(st->hwnd, T(L"パスワードを入力してください。", L"Enter a password.",
                                  L"Introduce una contraseña."));
        return;
    }
    if (!registry.Add(host, err)) {
        ShowHostError(st->hwnd, Utf8ToWide(err));
        return;
    }
    SetTextUtf8(st->hostPass, std::string());
    st->hostEntries = registry.List();
    RefreshHostList(st, host.name);
}

void DoRemoveRemoteHost(DialogState* st) {
    if (!st || !st->hostList) return;
    const int sel = static_cast<int>(SendMessageW(st->hostList, LB_GETCURSEL, 0, 0));
    if (sel < 0 || sel >= static_cast<int>(st->hostEntries.size())) return;
    const std::string name = st->hostEntries[static_cast<size_t>(sel)].name;
    pc::HostRegistry registry;
    std::string err;
    if (!registry.Load(err) || !registry.Remove(name, err)) {
        ShowHostError(st->hwnd, Utf8ToWide(err));
        return;
    }
    SetTextUtf8(st->hostName, std::string());
    SetTextUtf8(st->hostAddr, std::string());
    SetTextUtf8(st->hostTrust, std::string());
    SetTextUtf8(st->hostPass, std::string());
    st->hostEntries = registry.List();
    RefreshHostList(st, std::string());
}

// Writes only chat.trust_all, so the switch takes effect at once without applying the
// other Settings fields.
bool SaveTrustAllNow(DialogState* st) {
    nlohmann::json patch = {{"chat", {{"trust_all", GetCheck(st->trustAll)}}}};
    nlohmann::json resp;
    if (!IpcCall({{"action", "config_set"}, {"config", patch}}, resp) ||
        !resp.value("ok", false)) {
        std::string err = JsonError(resp, "IPC request failed");
        MessageBoxW(st->hwnd, Utf8ToWide(err).c_str(),
                    T(L"信頼リストを保存できません", L"Could not save trusted peers",
                      L"No se pudo guardar la lista de confianza"),
                    MB_ICONWARNING | MB_OK);
        return false;
    }
    return true;
}

// Selects an engine in the Chat handler combo box. Unknown values (for example the old
// default "agy") select the first entry, claude.
void SelectHandlerEngine(DialogState* st, const std::string& engine) {
    int idx = ComboBox_FindStringExact(st->setEngine, -1, Utf8ToWide(engine).c_str());
    if (idx == CB_ERR) idx = 0;
    ComboBox_SetCurSel(st->setEngine, idx);
}

// Refills the model list with the models of the LLM list (llms.json): the worker (agent),
// consult and supervisor categories, duplicates removed. The model box is editable, so a
// model that is not in the list can still be typed.
void RefillHandlerModels(DialogState* st) {
    const std::string typed = GetTextUtf8(st->setModel);
    llm::Config cfg;
    std::string err;
    if (!llm::Load(llm::DefaultPath(), cfg, err)) cfg = llm::Config();

    std::vector<std::string> models;
    for (const char* list : {"worker", "consult", "supervisor"}) {
        for (const llm::Entry& e : cfg.List(list)) {
            if (e.model.empty()) continue;
            if (std::find(models.begin(), models.end(), e.model) == models.end()) {
                models.push_back(e.model);
            }
        }
    }

    ComboBox_ResetContent(st->setModel);
    for (const std::string& m : models) {
        ComboBox_AddString(st->setModel, Utf8ToWide(m).c_str());
    }
    SetTextUtf8(st->setModel, typed);
}

void LoadSettings(DialogState* st) {
    if (!st) return;
    nlohmann::json resp;
    nlohmann::json chat = nlohmann::json::object();
    if (IpcCall({{"action", "config_get"}}, resp) && resp.value("ok", false) &&
        resp.contains("config") && resp["config"].is_object()) {
        chat = ChatBlock(resp["config"]);
    }
    if (chat.empty()) {
        const std::string content = ReadConfigText();
        if (!content.empty()) {
            chat = ChatBlock(nlohmann::json::parse(content, nullptr, false));
        }
    }
    auto placementIt = chat.find("window_placement");
    if (placementIt != chat.end() && placementIt->is_object()) {
        const auto readPlacementInt = [&placementIt](const char* key, int fallback) {
            auto it = placementIt->find(key);
            if (it == placementIt->end() || !it->is_number_integer()) return fallback;
            int64_t value = it->get<int64_t>();
            if (value < INT_MIN || value > INT_MAX) return fallback;
            return static_cast<int>(value);
        };
        WINDOWPLACEMENT& wp = st->windowPlacement;
        wp.length = sizeof(wp);
        wp.flags = static_cast<UINT>(readPlacementInt("flags", 0));
        wp.showCmd = static_cast<UINT>(readPlacementInt("show_cmd", SW_SHOW));
        wp.ptMinPosition.x = readPlacementInt("min_x", -1);
        wp.ptMinPosition.y = readPlacementInt("min_y", -1);
        wp.ptMaxPosition.x = readPlacementInt("max_x", -1);
        wp.ptMaxPosition.y = readPlacementInt("max_y", -1);
        wp.rcNormalPosition.left = readPlacementInt("left", 100);
        wp.rcNormalPosition.top = readPlacementInt("top", 100);
        wp.rcNormalPosition.right = readPlacementInt("right", 1280);
        wp.rcNormalPosition.bottom = readPlacementInt("bottom", 920);
        st->hasWindowPlacement = true;
    }
    SetCheck(st->setEnabled, chat.value("enabled", false));
    SetTextUtf8(st->setPort, std::to_string(chat.value("port", 2426)));
    SetTextUtf8(st->setNick, chat.value("nickname", std::string()));
    SetTextUtf8(st->setGroup, chat.value("group", std::string("Hancho")));
    std::string hosts;
    if (chat.contains("hosts") && chat["hosts"].is_array()) {
        for (const auto& h : chat["hosts"]) {
            if (!h.is_string()) continue;
            if (!hosts.empty()) hosts += ", ";
            hosts += h.get<std::string>();
        }
    }
    SetTextUtf8(st->setHosts, hosts);
    SetTextUtf8(st->setDownload, chat.value("download_dir", std::string()));

    nlohmann::json handler = nlohmann::json::object();
    if (chat.contains("handler") && chat["handler"].is_object()) handler = chat["handler"];
    SetCheck(st->setHandlerEnabled, handler.value("enabled", false));
    SelectHandlerEngine(st, handler.value("engine", std::string("claude")));
    SetTextUtf8(st->setModel, handler.value("model", std::string()));
    RefillHandlerModels(st);
    {
        std::string agent = handler.value("agent", std::string());
        if (agent.empty()) agent = AutoAgentName(chat.value("nickname", std::string()));
        st->autoAgentAtLoad = agent;
        SetTextUtf8(st->setAgent, agent);
    }
    SetCheck(st->setAutoReply, handler.value("auto_reply", true));
    SetCheck(st->setSkipPermissions, handler.value("skip_permissions", false));
    SetCheck(st->setHiddenJobs, handler.value("hidden_jobs", false));
    st->trustPeers = TrustedPeersFromJson(chat);
    RefreshTrustList(st);
    SetCheck(st->trustAll, chat.value("trust_all", false));
}

void SaveWindowPlacement(DialogState* st) {
    if (!st || !st->hwnd || !IsWindow(st->hwnd)) return;
    WINDOWPLACEMENT wp = {sizeof(wp)};
    if (!GetWindowPlacement(st->hwnd, &wp)) return;

    nlohmann::json chat = nlohmann::json::object();
    nlohmann::json resp;
    if (IpcCall({{"action", "config_get"}}, resp) && resp.value("ok", false) &&
        resp.contains("config") && resp["config"].is_object()) {
        chat = ChatBlock(resp["config"]);
    } else {
        const std::string content = ReadConfigText();
        if (!content.empty()) {
            chat = ChatBlock(nlohmann::json::parse(content, nullptr, false));
        }
    }
    if (!chat.is_object()) chat = nlohmann::json::object();
    chat["window_placement"] = {
        {"flags", wp.flags},
        {"show_cmd", wp.showCmd},
        {"min_x", wp.ptMinPosition.x},
        {"min_y", wp.ptMinPosition.y},
        {"max_x", wp.ptMaxPosition.x},
        {"max_y", wp.ptMaxPosition.y},
        {"left", wp.rcNormalPosition.left},
        {"top", wp.rcNormalPosition.top},
        {"right", wp.rcNormalPosition.right},
        {"bottom", wp.rcNormalPosition.bottom}
    };
    nlohmann::json setResp;
    IpcCall({{"action", "config_set"}, {"config", {{"chat", chat}}}}, setResp);
}

std::vector<std::string> SplitCsv(const std::string& text) {
    std::vector<std::string> out;
    std::string cur;
    for (char c : text) {
        if (c == ',') {
            std::string t = Trim(cur);
            if (!t.empty()) out.push_back(t);
            cur.clear();
        } else {
            cur.push_back(c);
        }
    }
    std::string t = Trim(cur);
    if (!t.empty()) out.push_back(t);
    return out;
}

int CALLBACK BrowseDownloadProc(HWND hwnd, UINT msg, LPARAM, LPARAM lpData) {
    if (msg == BFFM_INITIALIZED) {
        const wchar_t* initial = reinterpret_cast<const wchar_t*>(lpData);
        if (initial && *initial) {
            SendMessageW(hwnd, BFFM_SETSELECTIONW, TRUE, reinterpret_cast<LPARAM>(initial));
        }
    }
    return 0;
}

void DoBrowseDownloadFolder(DialogState* st) {
    if (!st) return;
    std::wstring initial = Utf8ToWide(GetTextUtf8(st->setDownload));
    if (initial.empty()) initial = Utf8ToWide(st->downloadDir);
    wchar_t display[MAX_PATH] = {};
    BROWSEINFOW bi = {};
    bi.hwndOwner = st->hwnd;
    bi.pszDisplayName = display;
    bi.lpszTitle = T(L"受信ファイルの保存先フォルダーを選択",
                     L"Choose the folder where received files are saved",
                     L"Elige la carpeta donde se guardan los archivos recibidos");
    bi.ulFlags = BIF_RETURNONLYFSDIRS | BIF_NEWDIALOGSTYLE | BIF_EDITBOX;
    bi.lpfn = BrowseDownloadProc;
    bi.lParam = reinterpret_cast<LPARAM>(initial.c_str());
    PIDLIST_ABSOLUTE pidl = SHBrowseForFolderW(&bi);
    if (!pidl) return;
    wchar_t chosen[MAX_PATH] = {};
    if (SHGetPathFromIDListW(pidl, chosen)) {
        SetTextUtf8(st->setDownload, WideToUtf8(chosen));
    }
    CoTaskMemFree(pidl);
}

void DoApplySettings(DialogState* st) {
    if (!st) return;
    std::string portText = Trim(GetTextUtf8(st->setPort));
    int port = std::atoi(portText.c_str());
    if (port <= 0 || port > 65535) {
        MessageBoxW(st->hwnd,
                    T(L"ポートは 1 から 65535 の範囲で指定してください。",
                      L"Port must be between 1 and 65535.",
                      L"El puerto debe estar entre 1 y 65535."),
                    T(L"設定", L"Settings", L"Ajustes"), MB_ICONWARNING | MB_OK);
        return;
    }

    nlohmann::json base = nlohmann::json::object();
    nlohmann::json resp;
    if (IpcCall({{"action", "config_get"}}, resp) && resp.value("ok", false) &&
        resp.contains("config") && resp["config"].is_object()) {
        base = ChatBlock(resp["config"]);
    } else {
        const std::string content = ReadConfigText();
        if (!content.empty()) {
            base = ChatBlock(nlohmann::json::parse(content, nullptr, false));
        }
    }

    nlohmann::json chat = base.is_object() ? base : nlohmann::json::object();
    chat["enabled"] = GetCheck(st->setEnabled);
    chat["port"] = port;
    chat["nickname"] = GetTextUtf8(st->setNick);
    chat["group"] = GetTextUtf8(st->setGroup);
    chat["hosts"] = nlohmann::json::array();
    for (const auto& host : SplitCsv(GetTextUtf8(st->setHosts))) {
        chat["hosts"].push_back(host);
    }
    chat["download_dir"] = Trim(GetTextUtf8(st->setDownload));
    nlohmann::json handler = nlohmann::json::object();
    if (chat.contains("handler") && chat["handler"].is_object()) handler = chat["handler"];
    handler["enabled"] = GetCheck(st->setHandlerEnabled);
    handler["engine"] = GetTextUtf8(st->setEngine);
    handler["model"] = GetTextUtf8(st->setModel);
    {
        std::string agent = Trim(GetTextUtf8(st->setAgent));
        const std::string autoAgent = AutoAgentName(GetTextUtf8(st->setNick));
        handler["agent"] = (agent.empty() || agent == autoAgent || agent == st->autoAgentAtLoad)
                               ? std::string()
                               : agent;
    }
    handler["auto_reply"] = GetCheck(st->setAutoReply);
    handler["skip_permissions"] = GetCheck(st->setSkipPermissions);
    handler["hidden_jobs"] = GetCheck(st->setHiddenJobs);
    chat["handler"] = handler;
    chat["trusted_peers"] = TrustedPeersToJson(st->trustPeers);

    nlohmann::json req = {
        {"action", "config_set"},
        {"config", {{"chat", chat}}}
    };
    nlohmann::json setResp;
    if (!IpcCall(req, setResp) || !setResp.value("ok", false)) {
        std::string err = JsonError(setResp, "IPC request failed");
        MessageBoxW(st->hwnd, Utf8ToWide(err).c_str(),
                    T(L"設定を保存できません", L"Could not save settings",
                      L"No se pudo guardar la configuración"),
                    MB_ICONERROR | MB_OK);
        return;
    }
    if (st->setStatus) {
        SetWindowTextW(st->setStatus, T(L"適用しました", L"Applied", L"Aplicado"));
    }
    SetTimer(st->hwnd, TIMER_RELOAD, 300, nullptr);
}


// ---------------------------------------------------------------------------
// Fonts and control creation
// ---------------------------------------------------------------------------

HFONT MakeFont(UINT dpi) {
    return CreateFontW(-MulDiv(9, static_cast<int>(dpi), 72), 0, 0, 0, FW_NORMAL, FALSE,
                       FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                       CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH,
                       L"Segoe UI");
}

void ApplyFont(DialogState* st) {
    if (!st || !st->font) return;
    std::vector<HWND> all;
    auto push = [&](HWND h) { if (h) all.push_back(h); };
    push(st->hwndTab);
    push(st->peersLabel); push(st->peers); push(st->btnRefreshPeers); push(st->peerCount);
    push(st->msgLabel); push(st->msgFilter); push(st->messages); push(st->detailLabel); push(st->msgText);
    push(st->filesLabel); push(st->files); push(st->btnDownload); push(st->btnOpenFolder);
    push(st->composeToLabel); push(st->composeTo);
    push(st->btnAttach);
    push(st->btnRemoveAttach); push(st->attachList); push(st->composeText);
    push(st->composeHint); push(st->btnSend);
    push(st->logSinceLabel); push(st->logSince); push(st->logSearchLabel);
    push(st->logSearch); push(st->logEventLabel); push(st->logEvent);
    push(st->btnLogRefresh); push(st->btnLogFolder); push(st->logList); push(st->logCount);
    push(st->setEnabled); push(st->setPortLabel); push(st->setPort);
    push(st->setNickLabel); push(st->setNick); push(st->setGroupLabel); push(st->setGroup);
    push(st->setHostsLabel); push(st->setHosts); push(st->setHandlerEnabled);
    push(st->setEngineLabel); push(st->setEngine); push(st->setModelLabel); push(st->setModel);
    push(st->setAgentLabel); push(st->setAgent); push(st->setAutoReply);
    push(st->setSkipPermissions); push(st->setHiddenJobs);
    push(st->trustLabel); push(st->trustList); push(st->trustNameLabel); push(st->trustName);
    push(st->trustAddrLabel); push(st->trustAddr); push(st->trustPassLabel); push(st->trustPass);
    push(st->trustEnabled); push(st->btnTrustSave); push(st->btnTrustRemove); push(st->trustHint);
    push(st->btnApply); push(st->setStatus); push(st->setWarning);
    push(st->hostList); push(st->hostNameLabel); push(st->hostName); push(st->hostAddrLabel);
    push(st->hostAddr); push(st->hostTrustLabel); push(st->hostTrust); push(st->hostPassLabel);
    push(st->hostPass); push(st->btnHostSave); push(st->btnHostRemove); push(st->hostHint);
    for (HWND h : all) {
        SendMessageW(h, WM_SETFONT, reinterpret_cast<WPARAM>(st->font), TRUE);
    }
}

void RecreateFont(DialogState* st) {
    if (!st) return;
    HFONT old = st->font;
    st->font = MakeFont(st->dpi);
    ApplyFont(st);
    if (old) DeleteObject(old);
}

LRESULT CALLBACK ComposeEditProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam,
                                 UINT_PTR, DWORD_PTR) {
    const bool ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
    if (msg == WM_KEYDOWN && wParam == VK_RETURN && ctrl) {
        PostMessageW(GetParent(hwnd), WM_COMMAND,
                     MAKEWPARAM(IDC_BTN_SEND, BN_CLICKED), 0);
        return 0;
    }
    if (msg == WM_CHAR && ctrl && (wParam == L'\r' || wParam == L'\n')) return 0;
    return DefSubclassProc(hwnd, msg, wParam, lParam);
}

LRESULT CALLBACK TabSubclassProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam,
                                   UINT_PTR, DWORD_PTR) {
    if (msg == WM_ERASEBKGND && g_state && g_state->bgBrush) {
        RECT rc = {};
        GetClientRect(hwnd, &rc);
        FillRect(reinterpret_cast<HDC>(wParam), &rc, g_state->bgBrush);
        return 1;
    }
    return DefSubclassProc(hwnd, msg, wParam, lParam);
}

void CreateChatControls(DialogState* st) {
    HWND hwnd = st->hwnd;
    st->peersLabel = MakeStatic(hwnd, IDC_PEERS_LABEL, T(L"ホスト", L"HOSTS", L"EQUIPOS"));
    st->peers = MakeList(hwnd, IDC_PEERS);
    ListView_SetExtendedListViewStyle(st->peers, LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER);
    AddColumn(st->peers, 0, T(L"ニックネーム", L"Nickname", L"Apodo"), S(110));
    AddColumn(st->peers, 1, T(L"グループ", L"Group", L"Grupo"), S(80));
    AddColumn(st->peers, 2, T(L"ホスト", L"Host", L"Host"), S(110));
    AddColumn(st->peers, 3, T(L"マーク", L"Mark", L"Marca"), S(60));
    st->btnRefreshPeers = MakeButton(hwnd, IDC_BTN_REFRESH_PEERS,
                                     T(L"更新", L"Refresh", L"Actualizar"));
    AddControlHelp(hwnd, st->btnRefreshPeers,
        T(L"LAN 上のピア一覧を再検索します。\nピアの追加・離脱を反映したいときに使います。",
          L"Rescans for peers on the LAN.\nUse it to pick up peers that joined or left.",
          L"Vuelve a buscar equipos en la LAN.\nÚtil para detectar equipos que entran o salen."));
    st->peerCount = MakeStatic(hwnd, IDC_PEER_COUNT, L"");

    st->msgLabel = MakeStatic(hwnd, IDC_MSG_LABEL, T(L"メッセージ", L"MESSAGES", L"MENSAJES"));
    st->msgFilter = MakeCombo(hwnd, IDC_MSG_FILTER);
    ComboBox_AddString(st->msgFilter, T(L"すべてのピア", L"All peers", L"Todos los pares"));
    ComboBox_SetCurSel(st->msgFilter, 0);
    AddControlHelp(hwnd, st->msgFilter,
        T(L"メッセージ一覧をピアごとに絞り込みます。\n「すべてのピア」で全件表示に戻ります。",
          L"Filters the message list by peer.\nChoose \"All peers\" to show every message.",
          L"Filtra la lista de mensajes por par.\nElige \"Todos los pares\" para mostrarlos todos."));
    st->messages = MakeList(hwnd, IDC_MESSAGES);
    ListView_SetExtendedListViewStyle(st->messages,
                                      LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER);
    AddColumn(st->messages, 0, T(L"時刻", L"Time", L"Hora"), S(72));
    AddColumn(st->messages, 1, T(L"方向", L"Dir", L"Dir"), S(50));
    AddColumn(st->messages, 2, T(L"ピア", L"Peer", L"Par"), S(120));
    AddColumn(st->messages, 3, T(L"エージェント", L"Agents", L"Agentes"), S(110));
    AddColumn(st->messages, 4, T(L"プレビュー", L"Preview", L"Vista previa"), S(240));
    AddColumn(st->messages, 5, T(L"ファイル", L"Files", L"Archivos"), S(120));
    AddColumn(st->messages, 6, T(L"状態", L"Status", L"Estado"), S(90));

    st->detailLabel = MakeStatic(hwnd, IDC_DETAIL_LABEL,
                                 T(L"受信本文", L"RECEIVED MESSAGE", L"MENSAJE RECIBIDO"));
    st->msgText = MakeEdit(hwnd, IDC_MSG_TEXT,
                           ES_MULTILINE | ES_READONLY | ES_AUTOVSCROLL | WS_VSCROLL);
    st->filesLabel = MakeStatic(hwnd, IDC_FILES_LABEL,
                                T(L"受信添付ファイル", L"RECEIVED ATTACHMENTS", L"ADJUNTOS RECIBIDOS"));
    st->files = MakeList(hwnd, IDC_FILES);
    ListView_SetExtendedListViewStyle(st->files, LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER);
    SetWindowSubclass(st->files, ReceivedFilesProc, 1, 0);
    AddColumn(st->files, 0, T(L"名前", L"Name", L"Nombre"), S(200));
    AddColumn(st->files, 1, T(L"サイズ", L"Size", L"Tamaño"), S(90));
    AddColumn(st->files, 2, T(L"状態", L"Status", L"Estado"), S(90));
    AddColumn(st->files, 3, T(L"進捗", L"Progress", L"Progreso"), S(160));
    AddColumn(st->files, 4, T(L"パス", L"Path", L"Ruta"), S(240));
    AddControlHelp(hwnd, st->files,
        T(L"保存済みのファイルをここからドラッグして、他のアプリや送信添付一覧に渡せます。",
          L"Drag a downloaded file from here to another app or to the outgoing attachment list.",
          L"Arrastra un archivo descargado a otra aplicación o a la lista de adjuntos de envío."));
    st->btnDownload = MakeButton(hwnd, IDC_BTN_DOWNLOAD,
                                 T(L"ダウンロード", L"Download", L"Descargar"));
    AddControlHelp(hwnd, st->btnDownload,
        T(L"選択した受信添付ファイルを保存します。\n進捗は添付一覧の「進捗」列に表示されます。",
          L"Downloads the selected received attachment.\nProgress is shown in the Progress column.",
          L"Descarga el adjunto recibido seleccionado.\nEl progreso aparece en la columna Progreso."));
    st->btnOpenFolder = MakeButton(hwnd, IDC_BTN_OPEN_FOLDER,
                                   T(L"フォルダを開く", L"Open folder", L"Abrir carpeta"));
    AddControlHelp(hwnd, st->btnOpenFolder,
        T(L"受信した添付ファイルの保存フォルダーを開きます。\n保存済みファイルをすぐに確認できます。",
          L"Opens the folder where received attachments are saved.\nCheck downloaded files right away.",
          L"Abre la carpeta donde se guardan los adjuntos recibidos.\nConsulta los archivos descargados."));

    st->composeToLabel = MakeStatic(hwnd, IDC_COMPOSE_TO_LABEL,
                                    T(L"送信先", L"Send to", L"Enviar a"));
    st->composeTo = MakeCombo(hwnd, IDC_COMPOSE_TO);
    ComboBox_AddString(st->composeTo,
                       T(L"選択中のホスト", L"Selected host(s)", L"Equipos seleccionados"));
    ComboBox_AddString(st->composeTo,
                       T(L"ローカルエージェント", L"Local agents", L"Agentes locales"));
    ComboBox_AddString(st->composeTo, T(L"返信", L"Reply", L"Responder"));
    ComboBox_SetCurSel(st->composeTo, 0);
    st->btnAttach = MakeButton(hwnd, IDC_BTN_ATTACH,
                               T(L"添付...", L"Attach...", L"Adjuntar..."));
    AddControlHelp(hwnd, st->btnAttach,
        T(L"送信メッセージに添付するファイルを選びます。\n下の添付一覧にファイルをドラッグ&ドロップしても追加できます。",
          L"Chooses files to attach to the outgoing message.\nYou can also drop files onto the list below, or drag them from the received attachments.",
          L"Elige archivos para adjuntar al mensaje.\nTambién puedes soltar archivos en la lista inferior o arrastrarlos desde los adjuntos recibidos."));
    st->btnRemoveAttach = MakeButton(hwnd, IDC_BTN_REMOVE_ATTACH,
                                     T(L"削除", L"Remove", L"Quitar"));
    AddControlHelp(hwnd, st->btnRemoveAttach,
        T(L"選択した添付ファイルを送信リストから外します。\nディスク上の元ファイルは削除されません。",
          L"Removes the selected attachment from the outgoing list.\nThe original file on disk is not deleted.",
          L"Quita el adjunto seleccionado de la lista de envío.\nNo borra el archivo original del disco."));
    st->attachList = CreateWindowExW(WS_EX_CLIENTEDGE, L"LISTBOX", L"",
                                     WS_CHILD | WS_VISIBLE | WS_VSCROLL |
                                     LBS_NOINTEGRALHEIGHT | LBS_HASSTRINGS,
                                     0, 0, 10, 10, hwnd,
                                     reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_ATTACH_LIST)),
                                      GetModuleHandleW(nullptr), nullptr);
    SetWindowSubclass(st->attachList, AttachListProc, 1, 0);
    DragAcceptFiles(st->attachList, TRUE);
    AddControlHelp(hwnd, st->attachList,
        T(L"エクスプローラーや受信添付一覧からファイルをドロップすると送信対象に追加されます。",
          L"Drop files here from Explorer or the received attachments to add them to the outgoing message.",
          L"Suelta aquí archivos del Explorador o de los adjuntos recibidos para añadirlos al mensaje."));
    st->composeText = MakeEdit(hwnd, IDC_COMPOSE_TEXT,
                               ES_MULTILINE | ES_WANTRETURN | ES_AUTOVSCROLL | WS_VSCROLL);
    SetWindowSubclass(st->composeText, ComposeEditProc, 1, 0);
    st->composeHint = MakeStatic(hwnd, IDC_COMPOSE_HINT, L"Ctrl+Enter");
    st->btnSend = MakeButton(hwnd, IDC_BTN_SEND, T(L"送信", L"Send", L"Enviar"));
    AddControlHelp(hwnd, st->btnSend,
        T(L"入力中のメッセージを選択した宛先へ送信します。\nCtrl+Enter でも送信できます。",
          L"Sends the message to the selected recipients.\nCtrl+Enter also sends it.",
          L"Envía el mensaje a los destinatarios seleccionados.\nCtrl+Intro también lo envía."));

    st->pageChat = {st->peersLabel, st->peers, st->btnRefreshPeers, st->peerCount,
                    st->msgLabel, st->msgFilter, st->messages, st->detailLabel, st->msgText,
                    st->filesLabel, st->files, st->btnDownload, st->btnOpenFolder,
                    st->composeToLabel, st->composeTo,
                    st->btnAttach, st->btnRemoveAttach, st->attachList, st->composeText,
                    st->composeHint, st->btnSend};
}

void CreateLogControls(DialogState* st) {
    HWND hwnd = st->hwnd;
    st->logSinceLabel = MakeStatic(hwnd, IDC_LOG_SINCE_LABEL,
                                   T(L"期間", L"Since", L"Desde"));
    st->logSince = MakeCombo(hwnd, IDC_LOG_SINCE);
    ComboBox_AddString(st->logSince, T(L"今日", L"Today", L"Hoy"));
    ComboBox_AddString(st->logSince, T(L"7日", L"7 days", L"7 días"));
    ComboBox_AddString(st->logSince, T(L"30日", L"30 days", L"30 días"));
    ComboBox_SetCurSel(st->logSince, 1);
    st->logSearchLabel = MakeStatic(hwnd, IDC_LOG_SEARCH_LABEL,
                                    T(L"検索", L"Search", L"Buscar"));
    st->logSearch = MakeEdit(hwnd, IDC_LOG_SEARCH, ES_AUTOHSCROLL);
    st->logEventLabel = MakeStatic(hwnd, IDC_LOG_EVENT_LABEL,
                                   T(L"イベント", L"Event", L"Evento"));
    st->logEvent = MakeCombo(hwnd, IDC_LOG_EVENT);
    ComboBox_AddString(st->logEvent, T(L"すべて", L"All", L"Todos"));
    ComboBox_AddString(st->logEvent, L"recv");
    ComboBox_AddString(st->logEvent, L"send");
    ComboBox_AddString(st->logEvent, L"local");
    ComboBox_AddString(st->logEvent, L"status");
    ComboBox_AddString(st->logEvent, L"file_sent");
    ComboBox_AddString(st->logEvent, L"file_received");
    ComboBox_SetCurSel(st->logEvent, 0);
    st->btnLogRefresh = MakeButton(hwnd, IDC_BTN_LOG_REFRESH,
                                   T(L"更新", L"Refresh", L"Actualizar"));
    AddControlHelp(hwnd, st->btnLogRefresh,
        T(L"チャットログを最新の状態に更新します。\n期間・検索語・イベント種別の条件で絞り込みます。",
          L"Refreshes the chat log.\nFilters by period, search text and event type.",
          L"Actualiza el registro del chat.\nFiltra por periodo, texto y tipo de evento."));
    st->btnLogFolder = MakeButton(hwnd, IDC_BTN_LOG_FOLDER,
                                  T(L"ログを開く", L"Open log folder", L"Abrir carpeta de registro"));
    AddControlHelp(hwnd, st->btnLogFolder,
        T(L"チャットログの保存フォルダーを開きます。\nログをエディタで直接確認できます。",
          L"Opens the folder where chat logs are saved.\nInspect them directly in an editor.",
          L"Abre la carpeta donde se guardan los registros del chat.\nPuedes abrirlos en un editor."));
    st->logList = MakeList(hwnd, IDC_LOG_LIST);
    ListView_SetExtendedListViewStyle(st->logList,
                                      LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER);
    AddColumn(st->logList, 0, T(L"時刻", L"Time", L"Hora"), S(150));
    AddColumn(st->logList, 1, T(L"イベント", L"Event", L"Evento"), S(100));
    AddColumn(st->logList, 2, T(L"ピア", L"Peer", L"Par"), S(150));
    AddColumn(st->logList, 3, T(L"送信元", L"From", L"De"), S(120));
    AddColumn(st->logList, 4, T(L"送信先", L"To", L"Para"), S(120));
    AddColumn(st->logList, 5, T(L"本文 / 状態", L"Text / status", L"Texto / estado"), S(380));
    st->logCount = MakeStatic(hwnd, IDC_LOG_COUNT, L"");
    // In-window notice for new incoming messages (ShowChatToast). Created last so it sits on top.
    st->toast = MakeStatic(hwnd, IDC_CHAT_TOAST, L"", SS_CENTERIMAGE | SS_NOPREFIX | SS_LEFT);
    ShowWindow(st->toast, SW_HIDE);

    st->pageLog = {st->logSinceLabel, st->logSince, st->logSearchLabel, st->logSearch,
                   st->logEventLabel, st->logEvent, st->btnLogRefresh, st->btnLogFolder,
                   st->logList, st->logCount};
}

void CreateSettingsControls(DialogState* st) {
    HWND hwnd = st->hwnd;
    st->setEnabled = MakeCheck(hwnd, IDC_SET_ENABLED,
                               T(L"チャットを有効にする", L"Enable Chat", L"Activar chat"));
    st->setPortLabel = MakeStatic(hwnd, IDC_SET_PORT_LABEL, T(L"ポート", L"Port", L"Puerto"));
    st->setPort = MakeEdit(hwnd, IDC_SET_PORT, ES_AUTOHSCROLL | ES_NUMBER);
    st->setNickLabel = MakeStatic(hwnd, IDC_SET_NICK_LABEL,
                                  T(L"ニックネーム", L"Nickname", L"Apodo"));
    st->setNick = MakeEdit(hwnd, IDC_SET_NICK, ES_AUTOHSCROLL);
    st->setGroupLabel = MakeStatic(hwnd, IDC_SET_GROUP_LABEL,
                                   T(L"グループ", L"Group", L"Grupo"));
    st->setGroup = MakeEdit(hwnd, IDC_SET_GROUP, ES_AUTOHSCROLL);
    st->setHostsLabel = MakeStatic(hwnd, IDC_SET_HOSTS_LABEL,
                                   T(L"ホスト (csv)", L"Hosts (csv)", L"Equipos (csv)"));
    st->setHosts = MakeEdit(hwnd, IDC_SET_HOSTS, ES_AUTOHSCROLL);
    st->setDownloadLabel = MakeStatic(hwnd, IDC_SET_DOWNLOAD_LABEL,
                                      T(L"保存先フォルダ", L"Download folder", L"Carpeta de descargas"));
    st->setDownload = MakeEdit(hwnd, IDC_SET_DOWNLOAD, ES_AUTOHSCROLL);
    SendMessageW(st->setDownload, EM_SETCUEBANNER, TRUE,
                 reinterpret_cast<LPARAM>(T(L"空欄なら <データディレクトリ>\\chat\\files",
                                            L"Empty = <data dir>\\chat\\files",
                                            L"Vacío = <directorio de datos>\\chat\\files")));
    st->btnBrowseDownload = MakeButton(hwnd, IDC_BTN_BROWSE_DOWNLOAD,
                                       T(L"参照...", L"Browse...", L"Examinar..."));
    AddControlHelp(hwnd, st->setDownload,
        T(L"受信ファイルを保存するフォルダー。\n空欄なら <データディレクトリ>\\chat\\files に保存します。",
          L"Folder where received files are saved.\nLeave empty to use <data dir>\\chat\\files.",
          L"Carpeta donde se guardan los archivos recibidos.\nDéjala vacía para usar <dir de datos>\\chat\\files."));
    st->setHandlerEnabled = MakeCheck(hwnd, IDC_SET_HANDLER_ENABLED,
                                      T(L"LLM ハンドラを有効にする",
                                        L"Enable LLM handler", L"Activar manejador LLM"));
    st->setEngineLabel = MakeStatic(hwnd, IDC_SET_ENGINE_LABEL,
                                    T(L"エンジン", L"Engine", L"Motor"));
    // Engine: the two engines that can resume a conversation per peer (claude, opencode).
    st->setEngine = MakeCombo(hwnd, IDC_SET_ENGINE);
    ComboBox_AddString(st->setEngine, L"claude");
    ComboBox_AddString(st->setEngine, L"opencode");
    // Model: editable, offers the models of the LLM list for the chosen engine.
    st->setModelLabel = MakeStatic(hwnd, IDC_SET_MODEL_LABEL,
                                   T(L"モデル", L"Model", L"Modelo"));
    st->setModel = MakeComboEdit(hwnd, IDC_SET_MODEL);
    st->setAgentLabel = MakeStatic(hwnd, IDC_SET_AGENT_LABEL,
                                   T(L"エージェント", L"Agent name", L"Nombre del agente"));
    st->setAgent = MakeEdit(hwnd, IDC_SET_AGENT, ES_AUTOHSCROLL);
    st->setAutoReply = MakeCheck(hwnd, IDC_SET_AUTO_REPLY,
                                 T(L"自動返信", L"Auto reply", L"Respuesta automática"));
    st->setHiddenJobs = MakeCheck(hwnd, IDC_SET_HIDDEN_JOBS,
                                  T(L"ジョブを一覧に出さない", L"Hide jobs in lists",
                                    L"Ocultar trabajos"));
    st->setSkipPermissions = MakeCheck(
        hwnd, IDC_SET_SKIP_PERMISSIONS,
        T(L"ツールの許可をスキップ（危険）", L"Skip tool permissions (dangerous)",
          L"Omitir permisos de herramientas (peligroso)"));
    st->btnApply = MakeButton(hwnd, IDC_BTN_APPLY, T(L"適用", L"Apply", L"Aplicar"));
    AddControlHelp(hwnd, st->setEnabled,
        T(L"チャット機能全体を有効または無効にします。\n無効にするとピアからの受信も止まります。",
          L"Enables or disables chat as a whole.\nTurning it off also stops receiving from peers.",
          L"Activa o desactiva el chat por completo.\nAl desactivarlo también deja de recibir de otros equipos."));
    AddControlHelp(hwnd, st->setHandlerEnabled,
        T(L"受信メッセージを LLM ハンドラで自動処理するかどうかを切り替えます。\n使用するエンジンとモデルは下の欄で指定します。",
          L"Lets the LLM handler process incoming messages automatically.\nChoose the engine and model in the boxes below.",
          L"Permite que el manejador LLM procese los mensajes entrantes.\nElige el motor y el modelo en los cuadros inferiores."));
    AddControlHelp(hwnd, st->setAutoReply,
        T(L"受信メッセージへ自動で返信するかどうかを切り替えます。\nLLM ハンドラが有効なときだけ意味があります。",
          L"Toggles automatic replies to incoming messages.\nOnly meaningful while the LLM handler is enabled.",
          L"Activa las respuestas automáticas a los mensajes entrantes.\nSolo tiene efecto con el manejador LLM activo."));
    AddControlHelp(hwnd, st->setHiddenJobs,
        T(L"受信メッセージから作られたジョブを、タスクやジョブの一覧に出しません。\nオフ（既定）なら、ほかのジョブと同じように表示します。",
          L"Keeps the jobs created from incoming messages out of the task and job lists.\nOff (default) shows them like any other job.",
          L"No muestra en las listas los trabajos creados a partir de mensajes entrantes.\nDesactivado (predeterminado): se muestran como los demás."));
    AddControlHelp(hwnd, st->setSkipPermissions,
        T(L"LLM ハンドラがツールの許可確認をせずに実行できるようにします。\n信頼できるメッセージだけを扱う場合に限って有効にしてください（危険）。",
          L"Lets the LLM handler run tools without asking for permission.\nEnable only when handling trusted messages (dangerous).",
          L"Permite que el manejador LLM use herramientas sin pedir permiso.\nActívalo solo con mensajes de confianza (peligroso)."));
    AddControlHelp(hwnd, st->btnApply,
        T(L"設定を保存して反映します。\nポートやニックネームの変更は接続の再初期化を伴う場合があります。",
          L"Saves and applies the settings.\nChanging the port or nickname may reinitialise the connection.",
          L"Guarda y aplica los ajustes.\nCambiar el puerto o el apodo puede reiniciar la conexión."));
    st->trustLabel = MakeStatic(hwnd, IDC_TRUST_LABEL,
                                T(L"信頼リスト", L"Trusted peers", L"Equipos de confianza"));
    st->trustList = CreateWindowExW(WS_EX_CLIENTEDGE, L"LISTBOX", L"",
                                    WS_CHILD | WS_VISIBLE | WS_VSCROLL | LBS_NOTIFY |
                                        LBS_NOINTEGRALHEIGHT,
                                    0, 0, 10, 10, hwnd,
                                    reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_TRUST_LIST)),
                                    GetModuleHandleW(nullptr), nullptr);
    st->trustNameLabel = MakeStatic(hwnd, IDC_TRUST_NAME_LABEL,
                                    T(L"名前", L"Name", L"Nombre"));
    st->trustName = MakeEdit(hwnd, IDC_TRUST_NAME, ES_AUTOHSCROLL);
    st->trustAddrLabel = MakeStatic(hwnd, IDC_TRUST_ADDR_LABEL,
                                    T(L"アドレス", L"Address", L"Dirección"));
    st->trustAddr = MakeEdit(hwnd, IDC_TRUST_ADDR, ES_AUTOHSCROLL);
    SendMessageW(st->trustAddr, EM_SETCUEBANNER, TRUE,
                 reinterpret_cast<LPARAM>(T(L"メモ用。接続の照合には使いません",
                                            L"Memo only. Not checked on login",
                                            L"Solo nota. No se comprueba al conectar")));
    st->trustPassLabel = MakeStatic(hwnd, IDC_TRUST_PASS_LABEL,
                                    T(L"照合するパスワード", L"Password to verify",
                                      L"Contraseña a comprobar"));
    st->trustPass = MakeEdit(hwnd, IDC_TRUST_PASS, ES_AUTOHSCROLL | ES_PASSWORD);
    SendMessageW(st->trustPass, EM_SETCUEBANNER, TRUE,
                 reinterpret_cast<LPARAM>(T(L"変更するときだけ入力", L"Type only to change it",
                                            L"Escribe solo para cambiarla")));
    st->trustEnabled = MakeCheck(hwnd, IDC_TRUST_ENABLED,
                                 T(L"有効", L"Enabled", L"Activado"));
    SetCheck(st->trustEnabled, true);
    st->trustAll = MakeCheck(hwnd, IDC_TRUST_ALL,
        T(L"全員を信頼する（照合しない・危険）", L"Trust everyone (no check, dangerous)",
          L"Confiar en todos (sin comprobar, peligroso)"));
    st->btnTrustSave = MakeButton(hwnd, IDC_BTN_TRUST_SAVE,
                                  T(L"追加・更新", L"Add / update", L"Añadir / actualizar"));
    st->btnTrustRemove = MakeButton(hwnd, IDC_BTN_TRUST_REMOVE,
                                    T(L"削除", L"Remove", L"Quitar"));
    st->trustHint = MakeStatic(hwnd, IDC_TRUST_HINT,
        T(L"パスワードは PBKDF2 のハッシュだけを保存し、平文は残しません。\n"
          L"リモートからのログイン（trust_name と trust_password）の照合に使われます。",
          L"Only a PBKDF2 hash of each password is saved, never the password itself.\n"
          L"The list is used to check remote logins (trust_name and trust_password).",
          L"Solo se guarda un hash PBKDF2 de cada contraseña.\n"
          L"La lista se usa para comprobar los inicios de sesión remotos (trust_name y trust_password)."));
    AddControlHelp(hwnd, st->trustList,
        T(L"信頼するホストの一覧です。選ぶと下の欄に内容が入ります。",
          L"Trusted hosts. Select one to load it into the fields below.",
          L"Equipos de confianza. Selecciona uno para cargarlo en los campos."));
    AddControlHelp(hwnd, st->btnTrustSave,
        T(L"名前が既にあれば内容を更新し、無ければ追加します。\nパスワードを空にして既存の名前を保存すると、パスワードはそのままでアドレスと有効/無効だけ変わります。",
          L"Adds the name, or updates it when it already exists.\nWith an existing name and an empty password, only the address and enabled flag change.",
          L"Añade el nombre o lo actualiza si ya existe.\nCon un nombre existente y contraseña vacía solo cambian la dirección y el estado."));
    st->setStatus = MakeStatic(hwnd, IDC_SET_STATUS, L"");
    st->setWarning = MakeStatic(hwnd, IDC_SET_WARNING,
                                T(L"LAN 内のみ - 暗号化なし。受信メッセージは LLM で処理される場合があります。",
                                  L"LAN only - not encrypted; received messages may be processed by an LLM",
                                  L"Solo LAN: sin cifrado; los mensajes recibidos pueden procesarse con un LLM"));

    st->pageSettings = {st->setEnabled, st->setPortLabel, st->setPort,
                        st->setNickLabel, st->setNick, st->setGroupLabel, st->setGroup,
                        st->setHostsLabel, st->setHosts,
                        st->setDownloadLabel, st->setDownload, st->btnBrowseDownload,
                        st->setHandlerEnabled,
                        st->setEngineLabel, st->setEngine, st->setModelLabel, st->setModel,
                        st->setAgentLabel, st->setAgent, st->setAutoReply,
                        st->setSkipPermissions, st->setHiddenJobs,
                        st->trustLabel, st->trustList, st->trustNameLabel, st->trustName,
                        st->trustAddrLabel, st->trustAddr, st->trustPassLabel, st->trustPass,
                        st->trustEnabled, st->trustAll, st->btnTrustSave, st->btnTrustRemove,
                        st->trustHint, st->btnApply, st->setStatus, st->setWarning};
}

// ---------------------------------------------------------------------------
// Window procedure / entry point
// ---------------------------------------------------------------------------

UINT SystemDpi() {
    HDC dc = GetDC(nullptr);
    UINT dpi = 96;
    if (dc) {
        int x = GetDeviceCaps(dc, LOGPIXELSX);
        if (x > 0) dpi = static_cast<UINT>(x);
        ReleaseDC(nullptr, dc);
    }
    return dpi;
}

LRESULT CALLBACK IpmsgWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    DialogState* st = reinterpret_cast<DialogState*>(
        GetWindowLongPtrW(hwnd, GWLP_USERDATA));

    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        st = reinterpret_cast<DialogState*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(st));
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }
    if (st && g_showMessage && msg == g_showMessage) {
        ShowMainWindow(st);
        return 0;
    }

    switch (msg) {
        case WM_ERASEBKGND: {
            if (!st) break;
            RECT rc = {};
            GetClientRect(hwnd, &rc);
            FillRect(reinterpret_cast<HDC>(wParam), &rc,
                     st->bgBrush ? st->bgBrush : reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1));
            return 1;
        }
        case WM_CTLCOLORSTATIC:
        case WM_CTLCOLORBTN: {
            if (!st) break;
            HDC dc = reinterpret_cast<HDC>(wParam);
            HWND control = reinterpret_cast<HWND>(lParam);
            SetTextColor(dc, IsWindowEnabled(control) ? st->palette.text : st->palette.muted);
            SetBkColor(dc, st->palette.windowBg);
            return reinterpret_cast<LRESULT>(st->bgBrush ? st->bgBrush
                                                         : reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1));
        }
        case WM_CTLCOLOREDIT:
        case WM_CTLCOLORLISTBOX: {
            if (!st) break;
            HDC dc = reinterpret_cast<HDC>(wParam);
            SetTextColor(dc, st->palette.text);
            SetBkColor(dc, st->palette.panel);
            return reinterpret_cast<LRESULT>(st->panelBrush ? st->panelBrush
                                                            : reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1));
        }
        case WM_CREATE: {
            if (!st) return -1;
            st->hwnd = hwnd;
            st->inst = GetModuleHandleW(nullptr);
            st->dpi = SystemDpi();
            st->font = MakeFont(st->dpi);

            std::wstring dataDir = GetEffectiveDataDirectoryWide();
            st->dataDirAtom = GlobalAddAtomW(dataDir.c_str());
            if (st->dataDirAtom) {
                SetPropW(hwnd, kPropDataDir,
                         reinterpret_cast<HANDLE>(static_cast<ULONG_PTR>(st->dataDirAtom)));
            }

            st->hwndTab = CreateWindowExW(0, WC_TABCONTROLW, L"",
                                          WS_CHILD | WS_VISIBLE | TCS_TABS | TCS_SINGLELINE | TCS_OWNERDRAWFIXED,
                                          0, 0, 10, 10, hwnd,
                                          reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_TAB)),
                                          st->inst, nullptr);
            if (st->hwndTab) {
                SetWindowTheme(st->hwndTab, L"", L"");
                SetWindowSubclass(st->hwndTab, TabSubclassProc, 1, 0);
                const wchar_t* labels[4] = {
                    T(L"チャット", L"Chat", L"Chat"),
                    T(L"ログ", L"Log", L"Registro"),
                    T(L"設定", L"Settings", L"Ajustes"),
                    T(L"接続先", L"Remote hosts", L"Equipos remotos")
                };
                for (int i = 0; i < 4; ++i) {
                    TCITEMW item = {};
                    item.mask = TCIF_TEXT;
                    item.pszText = const_cast<wchar_t*>(labels[i]);
                    TabCtrl_InsertItem(st->hwndTab, i, &item);
                }
            }

            CreateChatControls(st);
            CreateLogControls(st);
            CreateSettingsControls(st);
            CreateHostControls(st);
            ApplyFont(st);
            ApplyDialogTheme(st, true);
            ShowPage(st, 0);
            LoadSettings(st);
            UpdateTitle(st);
            PollStatus(st);
            SetTimer(hwnd, TIMER_POLL, 1000, nullptr);
            return 0;
        }
        case WM_SIZE:
            LayoutCurrentPage(st);
            return 0;
        case WM_GETMINMAXINFO: {
            auto* mmi = reinterpret_cast<MINMAXINFO*>(lParam);
            mmi->ptMinTrackSize.x = S(780);
            mmi->ptMinTrackSize.y = S(560);
            return 0;
        }
        case WM_DPICHANGED: {
            if (st) {
                UINT dpi = HIWORD(wParam);
                if (dpi) st->dpi = dpi;
                RECT* rc = reinterpret_cast<RECT*>(lParam);
                SetWindowPos(hwnd, nullptr, rc->left, rc->top, rc->right - rc->left,
                             rc->bottom - rc->top, SWP_NOZORDER | SWP_NOACTIVATE);
                RecreateFont(st);
                LayoutCurrentPage(st);
            }
            return 0;
        }
        case WM_TIMER:
            if (!st) return 0;
            if (wParam == TIMER_POLL) {
                const int64_t now = static_cast<int64_t>(GetNowTickMs());
                if (!IsIconic(hwnd) || st->lastPollMs == 0 || now - st->lastPollMs >= 5000) {
                    st->lastPollMs = now;
                    PollStatus(st);
                }
                if (st->lastThemeCheckMs == 0 || now - st->lastThemeCheckMs > 5000) {
                    st->lastThemeCheckMs = now;
                    ApplyDialogTheme(st);
                }
            } else if (wParam == TIMER_PEERS) {
                KillTimer(hwnd, TIMER_PEERS);
                LoadPeers(st);
            } else if (wParam == TIMER_RELOAD) {
                KillTimer(hwnd, TIMER_RELOAD);
                PollStatus(st);
            } else if (wParam == TIMER_TOAST) {
                KillTimer(hwnd, TIMER_TOAST);
                if (st->toast) ShowWindow(st->toast, SW_HIDE);
            }
            return 0;
        case WM_DRAWITEM: {
            if (!st) break;
            auto* dis = reinterpret_cast<DRAWITEMSTRUCT*>(lParam);
            if (!dis || !dis->hDC) break;
            HDC dc = dis->hDC;
            RECT rc = dis->rcItem;
            const bool pressed = (dis->itemState & ODS_SELECTED) != 0;
            const bool disabled = (dis->itemState & ODS_DISABLED) != 0;
            if (dis->CtlType == ODT_TAB) {
                const bool selected = (dis->itemState & ODS_SELECTED) != 0;
                const COLORREF bg = selected ? st->palette.panel : st->palette.windowBg;
                HBRUSH brush = CreateSolidBrush(bg);
                FillRect(dc, &rc, brush);
                DeleteObject(brush);
                SetBkMode(dc, TRANSPARENT);
                SetTextColor(dc, selected ? st->palette.text : st->palette.muted);
                HFONT font = reinterpret_cast<HFONT>(SendMessageW(dis->hwndItem, WM_GETFONT, 0, 0));
                HGDIOBJ oldFont = font ? SelectObject(dc, font) : nullptr;
                wchar_t label[128] = {};
                TCITEMW item = {};
                item.mask = TCIF_TEXT;
                item.pszText = label;
                item.cchTextMax = 128;
                TabCtrl_GetItem(dis->hwndItem, dis->itemID, &item);
                DrawTextW(dc, label, -1, &rc, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
                if (oldFont) SelectObject(dc, oldFont);
                return TRUE;
            }
            if (dis->CtlType == ODT_BUTTON && IsCheckboxControl(st, dis->hwndItem)) {
                HBRUSH bgBrush = CreateSolidBrush(st->palette.windowBg);
                FillRect(dc, &rc, bgBrush);
                DeleteObject(bgBrush);
                const int box = S(14);
                RECT mark = {rc.left + S(2), rc.top + (rc.bottom - rc.top - box) / 2,
                             rc.left + S(2) + box, rc.top + (rc.bottom - rc.top - box) / 2 + box};
                const bool checked = GetCheck(dis->hwndItem);
                HBRUSH fill = CreateSolidBrush(checked ? st->palette.accent : st->palette.panel);
                FillRect(dc, &mark, fill);
                DeleteObject(fill);
                HPEN pen = CreatePen(PS_SOLID, 1, st->palette.border);
                HGDIOBJ oldPen = SelectObject(dc, pen);
                HGDIOBJ oldBrush = SelectObject(dc, GetStockObject(NULL_BRUSH));
                Rectangle(dc, mark.left, mark.top, mark.right, mark.bottom);
                if (checked) {
                    HPEN checkPen = CreatePen(PS_SOLID, 2, st->palette.text);
                    HGDIOBJ oldCheck = SelectObject(dc, checkPen);
                    MoveToEx(dc, mark.left + S(3), mark.top + S(7), nullptr);
                    LineTo(dc, mark.left + S(6), mark.bottom - S(3));
                    LineTo(dc, mark.right - S(2), mark.top + S(3));
                    SelectObject(dc, oldCheck);
                    DeleteObject(checkPen);
                }
                SelectObject(dc, oldBrush);
                SelectObject(dc, oldPen);
                DeleteObject(pen);
                wchar_t label[256] = {};
                GetWindowTextW(dis->hwndItem, label, 256);
                RECT textRc = rc;
                textRc.left = mark.right + S(6);
                SetBkMode(dc, TRANSPARENT);
                SetTextColor(dc, disabled ? st->palette.muted : st->palette.text);
                HFONT font = reinterpret_cast<HFONT>(SendMessageW(dis->hwndItem, WM_GETFONT, 0, 0));
                HGDIOBJ oldFont = font ? SelectObject(dc, font) : nullptr;
                DrawTextW(dc, label, -1, &textRc, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
                if (oldFont) SelectObject(dc, oldFont);
                return TRUE;
            }
            if (dis->CtlType == ODT_BUTTON) {
                const COLORREF bg = disabled ? st->palette.windowBg
                                             : (pressed ? st->palette.rowSelected : st->palette.panel);
                HBRUSH brush = CreateSolidBrush(bg);
                FillRect(dc, &rc, brush);
                DeleteObject(brush);
                HPEN pen = CreatePen(PS_SOLID, 1, st->palette.border);
                HGDIOBJ oldPen = SelectObject(dc, pen);
                HGDIOBJ oldBrush = SelectObject(dc, GetStockObject(NULL_BRUSH));
                Rectangle(dc, rc.left, rc.top, rc.right, rc.bottom);
                SelectObject(dc, oldBrush);
                SelectObject(dc, oldPen);
                DeleteObject(pen);
                wchar_t label[256] = {};
                GetWindowTextW(dis->hwndItem, label, 256);
                SetBkMode(dc, TRANSPARENT);
                SetTextColor(dc, disabled ? st->palette.muted : st->palette.text);
                HFONT font = reinterpret_cast<HFONT>(SendMessageW(dis->hwndItem, WM_GETFONT, 0, 0));
                HGDIOBJ oldFont = font ? SelectObject(dc, font) : nullptr;
                if (pressed) OffsetRect(&rc, 1, 1);
                DrawTextW(dc, label, -1, &rc, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
                if (oldFont) SelectObject(dc, oldFont);
                return TRUE;
            }
            break;
        }
        case WM_COMMAND: {
            if (!st) return 0;
            const int id = LOWORD(wParam);
            const int code = HIWORD(wParam);
            if (id == IDC_SET_NICK && code == EN_CHANGE) {
                std::string agent = Trim(GetTextUtf8(st->setAgent));
                if (agent.empty() || agent == st->autoAgentAtLoad) {
                    st->autoAgentAtLoad = AutoAgentName(GetTextUtf8(st->setNick));
                    SetTextUtf8(st->setAgent, st->autoAgentAtLoad);
                }
                return 0;
            }
            if (id == IDC_TRUST_LIST) {
                if (code == LBN_SELCHANGE) TrustListSelectionChanged(st);
                return 0;
            }
            if (id == IDC_SET_ENGINE) {
                if (code == CBN_SELCHANGE) RefillHandlerModels(st);
                return 0;
            }
            if (id == IDC_HOST_LIST) {
                if (code == LBN_SELCHANGE) HostListSelectionChanged(st);
                return 0;
            }
            if (id == IDC_MSG_FILTER) {
                if (code == CBN_SELCHANGE && !st->msgFilterRefreshing) {
                    const int sel = ComboBox_GetCurSel(st->msgFilter);
                    std::string key;
                    if (sel > 0 && static_cast<size_t>(sel) < st->filterKeys.size()) {
                        key = st->filterKeys[static_cast<size_t>(sel)];
                    }
                    if (key != st->messageFilterKey) {
                        st->messageFilterKey = std::move(key);
                        ApplyMessageFilter(st);
                    }
                }
                return 0;
            }
            if (id == IDC_COMPOSE_TO) {
                if (code == CBN_SELCHANGE) {
                    const int sel = ComboBox_GetCurSel(st->composeTo);
                    if (sel == 2) {
                        int idx = SelectedMessageIndex(st);
                        if (idx < 0) {
                            // Nothing selected: reply to the newest received message.
                            for (int i = static_cast<int>(st->messagesJson.size()) - 1; i >= 0; --i) {
                                if (MsgFlow(st->messagesJson[static_cast<size_t>(i)]) != "out") {
                                    idx = i;
                                    break;
                                }
                            }
                            if (idx >= 0) {
                                SelectRowByData(st->messages, static_cast<LPARAM>(idx));
                                SelectMessage(st, idx);
                            }
                        }
                        EnterReplyMode(st, idx);
                        if (!st->replyActive) EnterEmptyReplyMode(st);
                    } else if (st->replyActive) {
                        ResetReply(st);
                        ComboBox_SetCurSel(st->composeTo, sel);
                    }
                    LayoutCurrentPage(st);
                }
                return 0;
            }
            if (code != BN_CLICKED) return 0;
            if (IsCheckboxControl(st, reinterpret_cast<HWND>(lParam))) {
                SetCheck(reinterpret_cast<HWND>(lParam), !GetCheck(reinterpret_cast<HWND>(lParam)));
                // The trust-all switch is stored at once, like the trusted peers list.
                if (id == IDC_TRUST_ALL) SaveTrustAllNow(st);
                // IDC_SET_ENABLED also applies the change immediately below.
                if (id != IDC_SET_ENABLED) return 0;
            }
            switch (id) {
                case IDC_BTN_REFRESH_PEERS: {
                    nlohmann::json status;
                    bool enabled = st->running;
                    if (IpcCall({{"action", "chat_status"}}, status)) {
                        if (status.contains("config") && status["config"].is_object()) {
                            enabled = status["config"].value("enabled", false);
                        } else {
                            enabled = status.value("running", false);
                        }
                    }
                    if (!enabled) {
                        MessageBoxW(hwnd,
                                    T(L"チャットが有効でない（チャット設定で有効にしてください）",
                                      L"Chat is not enabled (enable it in the chat settings)",
                                      L"El chat no está activado (actívalo en los ajustes del chat)"),
                                    T(L"チャット", L"Chat", L"Chat"),
                                    MB_ICONINFORMATION | MB_OK);
                        break;
                    }
                    nlohmann::json resp;
                    IpcCall({{"action", "chat_refresh"}}, resp);
                    SetTimer(hwnd, TIMER_PEERS, 800, nullptr);
                    break;
                }
                case IDC_BTN_DOWNLOAD:
                    DoDownload(st);
                    break;
                case IDC_BTN_OPEN_FOLDER:
                    DoOpenDownloadFolder(st);
                    break;
                case IDC_BTN_ATTACH:
                    DoAttach(st);
                    break;
                case IDC_BTN_REMOVE_ATTACH:
                    RemoveSelectedAttachment(st);
                    break;
                case IDC_BTN_SEND:
                    DoSend(st);
                    break;
                case IDC_BTN_LOG_REFRESH:
                    LoadLog(st);
                    break;
                case IDC_BTN_LOG_FOLDER: {
                    std::wstring dir = st->logDir.empty()
                        ? PathJoinWide(GetEffectiveDataDirectoryWide(), L"chat\\log")
                        : Utf8ToWide(st->logDir);
                    OpenFolder(dir);
                    break;
                }
                case IDC_BTN_BROWSE_DOWNLOAD:
                    DoBrowseDownloadFolder(st);
                    break;
                case IDC_BTN_TRUST_SAVE:
                    DoSaveTrustPeer(st);
                    break;
                case IDC_BTN_TRUST_REMOVE:
                    DoRemoveTrustPeer(st);
                    break;
                case IDC_BTN_HOST_SAVE:
                    DoSaveRemoteHost(st);
                    break;
                case IDC_BTN_HOST_REMOVE:
                    DoRemoveRemoteHost(st);
                    break;
                case IDC_BTN_APPLY:
                    DoApplySettings(st);
                    break;
                case IDC_SET_ENABLED: {
                    const bool on = GetCheck(st->setEnabled);
                    nlohmann::json resp;
                    if (!IpcCall({{"action", "chat_enable"}, {"enabled", on}}, resp) ||
                        !resp.value("ok", false)) {
                        std::string err = JsonError(resp, "IPC request failed");
                        MessageBoxW(hwnd, Utf8ToWide(err).c_str(),
                                    T(L"チャットを切り替えられません", L"Could not switch Chat",
                                      L"No se pudo cambiar el chat"),
                                    MB_ICONERROR | MB_OK);
                        SetCheck(st->setEnabled, !on);
                    } else {
                        if (st->setStatus) {
                            SetWindowTextW(st->setStatus,
                                           on ? T(L"有効", L"Enabled", L"Activado")
                                              : T(L"無効", L"Disabled", L"Desactivado"));
                        }
                        SetTimer(hwnd, TIMER_RELOAD, 300, nullptr);
                    }
                    break;
                }
                default:
                    break;
            }
            return 0;
        }
        case WM_NOTIFY: {
            if (!st) return 0;
            auto* hdr = reinterpret_cast<NMHDR*>(lParam);
            if (!hdr) return 0;
            if (hdr->idFrom == IDC_TAB && hdr->code == TCN_SELCHANGE) {
                int page = TabCtrl_GetCurSel(st->hwndTab);
                ShowPage(st, page);
                if (page == 1) LoadLog(st);
                else if (page == 2) LoadSettings(st);
                else if (page == 3) LoadHostPage(st);
                return 0;
            }
            if (hdr->idFrom == IDC_PEERS && hdr->code == LVN_ITEMCHANGED) {
                auto* nv = reinterpret_cast<NMLISTVIEW*>(lParam);
                if (!st->peerRefreshActive && nv->iItem >= 0 && (nv->uChanged & LVIF_STATE) &&
                    (nv->uNewState & LVIS_SELECTED) && !(nv->uOldState & LVIS_SELECTED)) {
                    // Choosing a host means "send a new message", not reply.
                    ResetReply(st);
                    LayoutCurrentPage(st);
                }
                return 0;
            }
            if (hdr->idFrom == IDC_PEERS && hdr->code == NM_CLICK) {
                auto* nm = reinterpret_cast<NMITEMACTIVATE*>(lParam);
                if (!st->peerRefreshActive && nm && nm->iItem >= 0) {
                    ResetReply(st);
                    LayoutCurrentPage(st);
                }
                return 0;
            }
            if (hdr->idFrom == IDC_MESSAGES && hdr->code == LVN_ITEMCHANGED) {
                auto* nv = reinterpret_cast<NMLISTVIEW*>(lParam);
                if (nv->iItem >= 0 && (nv->uChanged & LVIF_STATE) &&
                    (nv->uNewState & LVIS_SELECTED) && !(nv->uOldState & LVIS_SELECTED)) {
                    LVITEMW info = {};
                    info.mask = LVIF_PARAM;
                    info.iItem = nv->iItem;
                    if (ListView_GetItem(st->messages, &info)) {
                        const int idx = static_cast<int>(info.lParam);
                        SelectMessage(st, idx);
                        // Selecting a received message starts a reply. Selecting an
                        // outgoing message leaves the destination/reply state alone.
                        if (!st->messageRefreshActive) EnterReplyMode(st, idx);
                        LayoutCurrentPage(st);
                    }
                }
                return 0;
            }
            if (hdr->idFrom == IDC_MESSAGES && hdr->code == NM_CLICK) {
                auto* nm = reinterpret_cast<NMITEMACTIVATE*>(lParam);
                if (nm && nm->iItem >= 0) {
                    LVITEMW info = {};
                    info.mask = LVIF_PARAM;
                    info.iItem = nm->iItem;
                    if (ListView_GetItem(st->messages, &info)) {
                        const int idx = static_cast<int>(info.lParam);
                        SelectMessage(st, idx);
                        // A click on an already-selected row produces no item-changed
                        // event, so apply the reply rule here too.
                        EnterReplyMode(st, idx);
                        LayoutCurrentPage(st);
                    }
                }
                return 0;
            }
            if (hdr->idFrom == IDC_LOG_LIST && hdr->code == NM_DBLCLK) {
                auto* nm = reinterpret_cast<NMITEMACTIVATE*>(lParam);
                if (nm) OpenLogAttachment(st, nm->iItem);
                return 0;
            }
            if (hdr->idFrom == IDC_MESSAGES && hdr->code == NM_DBLCLK) {
                auto* nm = reinterpret_cast<NMITEMACTIVATE*>(lParam);
                if (nm && nm->iItem >= 0) {
                    LVITEMW info = {};
                    info.mask = LVIF_PARAM;
                    info.iItem = nm->iItem;
                    if (ListView_GetItem(st->messages, &info)) {
                        const int idx = static_cast<int>(info.lParam);
                        SelectMessage(st, idx);
                        EnterReplyMode(st, idx);
                        LayoutCurrentPage(st);
                    }
                }
                return 0;
            }
            if (hdr->idFrom == IDC_MESSAGES && hdr->code == NM_CUSTOMDRAW) {
                auto* cd = reinterpret_cast<LPNMLVCUSTOMDRAW>(lParam);
                if (cd->nmcd.dwDrawStage == CDDS_PREPAINT) return CDRF_NOTIFYITEMDRAW;
                if (cd->nmcd.dwDrawStage == CDDS_ITEMPREPAINT) {
                    int row = static_cast<int>(cd->nmcd.dwItemSpec);
                    LVITEMW info = {};
                    info.mask = LVIF_PARAM;
                    info.iItem = row;
                    if (ListView_GetItem(st->messages, &info)) {
                        int idx = static_cast<int>(info.lParam);
                        if (idx >= 0 && static_cast<size_t>(idx) < st->messagesJson.size()) {
                            const auto& m = st->messagesJson[static_cast<size_t>(idx)];
                            if (!m.value("read", false) && MsgFlow(m) != "out") {
                                cd->clrText = RGB(0xB0, 0x30, 0x30);
                            }
                        }
                    }
                    return CDRF_DODEFAULT;
                }
                return CDRF_DODEFAULT;
            }
            return 0;
        }
        case WM_COPYDATA: {
            if (!st) return FALSE;
            auto* cds = reinterpret_cast<COPYDATASTRUCT*>(lParam);
            if (cds && cds->dwData == 1 && cds->lpData && cds->cbData > 0) {
                const wchar_t* text = reinterpret_cast<const wchar_t*>(cds->lpData);
                if (st->composeText) {
                    SetWindowTextW(st->composeText, text);
                    int len = GetWindowTextLengthW(st->composeText);
                    SendMessageW(st->composeText, EM_SETSEL, len, len);
                }
                ShowMainWindow(st);
                if (st->composeText) {
                    SetFocus(st->composeText);
                }
                return TRUE;
            }
            if (cds && cds->dwData == 2 && cds->lpData && cds->cbData >= sizeof(uint64_t)) {
                uint64_t id = 0;
                CopyMemory(&id, cds->lpData, sizeof(id));
                st->focusMessageId = id;
                if (!FocusMessageById(st, id)) {
                    LoadMessages(st);
                    if (FocusMessageById(st, id)) st->focusMessageId = 0;
                } else {
                    st->focusMessageId = 0;
                }
                ShowMainWindow(st);
                return TRUE;
            }
            return FALSE;
        }
        case WM_CLOSE:
            // Closing the window ends Chat. There is no tray icon to hide into.
            if (st) SaveWindowPlacement(st);
            return DefWindowProcW(hwnd, msg, wParam, lParam);
        case WM_ENDSESSION:
            if (st && wParam) {
                st->exiting = true;
                DestroyWindow(hwnd);
            }
            return 0;
        case WM_DESTROY:
            KillTimer(hwnd, TIMER_POLL);
            KillTimer(hwnd, TIMER_PEERS);
            KillTimer(hwnd, TIMER_RELOAD);
            KillTimer(hwnd, TIMER_TOAST);
            if (st) {
                SaveWindowPlacement(st);
                RemovePropW(hwnd, kPropDataDir);
                if (st->dataDirAtom) {
                    GlobalDeleteAtom(st->dataDirAtom);
                    st->dataDirAtom = 0;
                }
                if (st->font) {
                    DeleteObject(st->font);
                    st->font = nullptr;
                }
                DestroyDialogTheme(st);
            }
            PostQuitMessage(0);
            return 0;
        default:
            break;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

HWND FindExistingDialog() {
    std::wstring want = GetEffectiveDataDirectoryWide();
    HWND h = nullptr;
    while ((h = FindWindowExW(nullptr, h, kWndClass, nullptr)) != nullptr) {
        HANDLE prop = GetPropW(h, kPropDataDir);
        if (!prop) continue;
        wchar_t buf[1024] = {};
        UINT n = GlobalGetAtomNameW(static_cast<ATOM>(reinterpret_cast<ULONG_PTR>(prop)),
                                    buf, 1024);
        if (n > 0 && _wcsicmp(buf, want.c_str()) == 0) return h;
    }
    return nullptr;
}

} // namespace

bool ActivateIpmsgDialog() {
    HWND h = FindExistingDialog();
    if (!h) return false;
    if (IsIconic(h)) ShowWindow(h, SW_RESTORE);
    else ShowWindow(h, SW_SHOW);
    BringWindowToTop(h);
    SetForegroundWindow(h);
    return true;
}

bool SendDraftToIpmsgDialog(const std::wstring& text) {
    HWND h = FindExistingDialog();
    if (!h) {
        wchar_t exePath[MAX_PATH] = {};
        GetModuleFileNameW(nullptr, exePath, MAX_PATH);
        std::wstring cmd = L"\"";
        cmd += exePath;
        cmd += L"\" ipmsg";
        if (HasCustomDataDirectory()) {
            cmd += L" --data-dir \"";
            cmd += GetEffectiveDataDirectoryWide();
            cmd += L"\"";
        }
        STARTUPINFOW si = {sizeof(si)};
        PROCESS_INFORMATION pi = {};
        if (CreateProcessW(nullptr, &cmd[0], nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi)) {
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
        }
        for (int i = 0; i < 30; ++i) {
            Sleep(100);
            h = FindExistingDialog();
            if (h) break;
        }
    }
    if (!h) return false;

    COPYDATASTRUCT cds = {};
    cds.dwData = 1;
    cds.cbData = static_cast<DWORD>((text.size() + 1) * sizeof(wchar_t));
    cds.lpData = const_cast<wchar_t*>(text.c_str());
    SendMessageW(h, WM_COPYDATA, 0, reinterpret_cast<LPARAM>(&cds));
    return true;
}

bool FocusIpmsgMessage(uint64_t messageId) {
    if (!messageId) return false;
    HWND h = FindExistingDialog();
    for (int i = 0; i < 30 && !h; ++i) {
        Sleep(100);
        h = FindExistingDialog();
    }
    if (!h) return false;
    COPYDATASTRUCT cds = {};
    cds.dwData = 2;
    cds.cbData = sizeof(messageId);
    cds.lpData = &messageId;
    // A hung Chat window must not block the dashboard UI thread.
    DWORD_PTR copyResult = 0;
    SendMessageTimeoutW(h, WM_COPYDATA, 0, reinterpret_cast<LPARAM>(&cds), SMTO_ABORTIFHUNG, 2000, &copyResult);
    return true;
}

int RunIpmsgDialog() {
    SetProcessDPIAware();

    INITCOMMONCONTROLSEX icex = {};
    icex.dwSize = sizeof(icex);
    icex.dwICC = ICC_LISTVIEW_CLASSES | ICC_TAB_CLASSES | ICC_STANDARD_CLASSES |
                 ICC_WIN95_CLASSES;
    InitCommonControlsEx(&icex);

    g_lang = DetectLanguage();
    InitDashboardDarkMode(GetDashboardPalette().dark);
    g_showMessage = RegisterWindowMessageW(L"HanchoIpmsgShow");

    std::wstring mutexName = GetGuiMutexNameWide() + L"_ipmsg";
    HANDLE mutex = CreateMutexW(nullptr, FALSE, mutexName.c_str());
    if (mutex && GetLastError() == ERROR_ALREADY_EXISTS) {
        if (HWND other = FindExistingDialog()) {
            PostMessageW(other, g_showMessage, 0, 0);
        }
        CloseHandle(mutex);
        return 0;
    }
    g_dragOleReady = SUCCEEDED(OleInitialize(nullptr));

    DialogState st;
    st.mutex = mutex;
    st.dpi = SystemDpi();
    st.inst = GetModuleHandleW(nullptr);
    g_state = &st;

    WNDCLASSEXW wc = {};
    wc.cbSize = sizeof(wc);
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = IpmsgWndProc;
    wc.hInstance = st.inst;
    wc.hIcon = LoadIconW(st.inst, MAKEINTRESOURCEW(kChatAppIconResourceId));
    if (!wc.hIcon) wc.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
    wc.hIconSm = wc.hIcon;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1);
    wc.lpszClassName = kWndClass;
    RegisterClassExW(&wc);

    HWND hwnd = CreateWindowExW(0, kWndClass, L"Hancho Chat",
                                WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN,
                                CW_USEDEFAULT, CW_USEDEFAULT, 1180, 820,
                                nullptr, nullptr, st.inst, &st);
    if (!hwnd) {
        g_state = nullptr;
        if (g_dragOleReady) OleUninitialize();
        g_dragOleReady = false;
        if (mutex) CloseHandle(mutex);
        return 1;
    }

    const bool validPlacement = st.hasWindowPlacement &&
        st.windowPlacement.showCmd != SW_SHOWMINIMIZED &&
        st.windowPlacement.showCmd != SW_MINIMIZE &&
        MonitorFromRect(&st.windowPlacement.rcNormalPosition, MONITOR_DEFAULTTONULL) != nullptr;
    if (validPlacement) {
        WINDOWPLACEMENT wp = st.windowPlacement;
        // A placement saved as hidden (older tray builds) must still show the window.
        if (wp.showCmd == SW_HIDE) wp.showCmd = SW_SHOWNORMAL;
        SetWindowPlacement(hwnd, &wp);
    }
    ShowWindow(hwnd, SW_SHOW);
    UpdateWindow(hwnd);

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        try {
            DispatchMessageW(&msg);
        } catch (const std::exception& e) {
            WriteAuditLog("CRASH_GUARD", std::string("Chat GUI exception: ") + e.what());
        } catch (...) {
            WriteAuditLog("CRASH_GUARD", "Chat GUI exception: unknown");
        }
    }

    if (g_dragOleReady) OleUninitialize();
    g_dragOleReady = false;
    g_state = nullptr;
    if (mutex) CloseHandle(mutex);
    return static_cast<int>(msg.wParam);
}

} // namespace pc
