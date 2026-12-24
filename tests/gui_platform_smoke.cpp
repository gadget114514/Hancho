// Unit / smoke test for GUI platform abstraction layer (Card 060-4 / 060d).
//
// Verifies that OS-dependent desktop calls (clipboard, shell open, message boxes,
// file dialogs, tray, audio) can be intercepted and mocked cleanly without
// triggering native OS GUI popups or requiring an active desktop session.

#include "gui_platform.h"
#include "gui_shell_config.h"
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

using namespace pc;
using namespace pc::gui_platform;

namespace {

int g_passes = 0;
int g_failures = 0;

void Check(bool ok, const std::string& msg) {
    if (ok) {
        ++g_passes;
    } else {
        ++g_failures;
        std::fprintf(stderr, "FAIL: %s\n", msg.c_str());
    }
}

class TestMockGuiPlatformServices : public IGuiPlatformServices {
public:
    std::wstring lastClipboardText;
    std::wstring lastOpenedFile;
    std::wstring lastOpenedFolder;
    std::wstring lastMsgBoxTitle;
    std::wstring lastMsgBoxMessage;
    MessageBoxType lastMsgBoxType = MessageBoxType::Info;
    MessageBoxResult msgBoxResultToReturn = MessageBoxResult::Yes;
    std::wstring pickFileResultToReturn = L"C:\\test\\custom.wav";
    bool trayAddCalled = false;
    bool trayDeleteCalled = false;
    std::wstring lastBalloonTitle;
    std::wstring lastBalloonMsg;
    bool lastBalloonWarning = false;
    std::wstring lastSoundPath;
    bool lastSoundFailed = false;

    bool CopyToClipboard(HWND, const std::wstring& text) override {
        lastClipboardText = text;
        return true;
    }

    bool OpenFileInEditor(HWND, const std::wstring& filePath) override {
        lastOpenedFile = filePath;
        return true;
    }

    bool OpenFolder(HWND, const std::wstring& folderPath) override {
        lastOpenedFolder = folderPath;
        return true;
    }

    MessageBoxResult ShowMessageBox(HWND, const std::wstring& title,
                                    const std::wstring& message,
                                    MessageBoxType type,
                                    bool /*defaultNo*/) override {
        lastMsgBoxTitle = title;
        lastMsgBoxMessage = message;
        lastMsgBoxType = type;
        return msgBoxResultToReturn;
    }

    bool PickOpenFileName(HWND, const std::wstring& /*filter*/,
                          std::wstring& outPath,
                          const std::wstring& /*defaultPath*/) override {
        outPath = pickFileResultToReturn;
        return true;
    }

    bool TrayAdd(NOTIFYICONDATAW& /*nid*/) override {
        trayAddCalled = true;
        return true;
    }

    bool TrayDelete(NOTIFYICONDATAW& /*nid*/) override {
        trayDeleteCalled = true;
        return true;
    }

    bool TrayShowBalloon(NOTIFYICONDATAW& /*nid*/,
                         const std::wstring& title,
                         const std::wstring& message,
                         bool isWarning) override {
        lastBalloonTitle = title;
        lastBalloonMsg = message;
        lastBalloonWarning = isWarning;
        return true;
    }

    bool PlayNotificationSound(const std::wstring& customPath, bool isFailed) override {
        lastSoundPath = customPath;
        lastSoundFailed = isFailed;
        return true;
    }
};

} // namespace

int main() {
    // 1. Initial default instance
    IGuiPlatformServices* def = GetGuiPlatform();
    Check(def != nullptr, "Default GUI platform instance is non-null");

    // 2. Install mock implementation
    auto mock = std::make_shared<TestMockGuiPlatformServices>();
    SetGuiPlatform(mock);
    Check(GetGuiPlatform() == mock.get(), "Installed custom GUI platform instance");

    // 3. Test clipboard redirection
    GetGuiPlatform()->CopyToClipboard(nullptr, L"hello platform clipboard");
    Check(mock->lastClipboardText == L"hello platform clipboard", "Clipboard routed to platform layer");

    // 4. Test editor & folder opening
    GetGuiPlatform()->OpenFileInEditor(nullptr, L"C:\\temp\\log.txt");
    Check(mock->lastOpenedFile == L"C:\\temp\\log.txt", "OpenFileInEditor routed to platform layer");

    GetGuiPlatform()->OpenFolder(nullptr, L"C:\\data\\folder");
    Check(mock->lastOpenedFolder == L"C:\\data\\folder", "OpenFolder routed to platform layer");

    // 5. Test message box
    mock->msgBoxResultToReturn = MessageBoxResult::Yes;
    MessageBoxResult res = GetGuiPlatform()->ShowMessageBox(nullptr, L"Confirm Title", L"Confirm Action?",
                                                            MessageBoxType::QuestionYesNo, true);
    Check(res == MessageBoxResult::Yes, "ShowMessageBox returned expected result");
    Check(mock->lastMsgBoxTitle == L"Confirm Title", "ShowMessageBox routed title");
    Check(mock->lastMsgBoxMessage == L"Confirm Action?", "ShowMessageBox routed message");
    Check(mock->lastMsgBoxType == MessageBoxType::QuestionYesNo, "ShowMessageBox routed type");

    // 6. Test file picker
    std::wstring picked;
    bool pickOk = GetGuiPlatform()->PickOpenFileName(nullptr, L"WAV (*.wav)", picked);
    Check(pickOk && picked == L"C:\\test\\custom.wav", "PickOpenFileName routed to platform layer");

    // 7. Test tray notifications
    NOTIFYICONDATAW nid = {};
    GetGuiPlatform()->TrayAdd(nid);
    Check(mock->trayAddCalled, "TrayAdd routed to platform layer");

    GetGuiPlatform()->TrayShowBalloon(nid, L"Warn Title", L"Warn Message", true);
    Check(mock->lastBalloonTitle == L"Warn Title", "TrayShowBalloon routed title");
    Check(mock->lastBalloonMsg == L"Warn Message", "TrayShowBalloon routed message");
    Check(mock->lastBalloonWarning == true, "TrayShowBalloon routed isWarning flag");

    GetGuiPlatform()->TrayDelete(nid);
    Check(mock->trayDeleteCalled, "TrayDelete routed to platform layer");

    // 8. Test audio notification
    GetGuiPlatform()->PlayNotificationSound(L"custom.wav", true);
    Check(mock->lastSoundPath == L"custom.wav", "PlayNotificationSound routed path");
    Check(mock->lastSoundFailed == true, "PlayNotificationSound routed isFailed flag");

    // 9. Reset restores default
    ResetGuiPlatform();
    Check(GetGuiPlatform() != mock.get(), "ResetGuiPlatform restored default instance");

    // 10. GUI-01: window_placement and *_column_widths persistence round-trip
    {
        nlohmann::json cfgJson = {
            {"default_shell", "powershell"},
            {"hide_ended", false}
        };
        WINDOWPLACEMENT wpIn = {};
        wpIn.length = sizeof(wpIn);
        wpIn.flags = WPF_RESTORETOMAXIMIZED;
        wpIn.showCmd = SW_SHOWMAXIMIZED;
        wpIn.ptMinPosition = {10, 20};
        wpIn.ptMaxPosition = {-4, -4};
        wpIn.rcNormalPosition = {120, 80, 1480, 960};

        const int procIn[14] = {60, 140, 90, 85, 110, 95, 70, 75, 80, 100, 130, 150, 170, 210};
        const int taskIn[14] = {155, 325, 108, 102, 152, 107, 118, 195, 112, 84, 154, 245, 185, 165};

        ApplyShellLayoutToConfig(cfgJson, &wpIn, procIn, 14, taskIn, 14);

        // Verify the config_set IPC payload includes all layout keys (GUI-01 regression check).
        nlohmann::json ipcReq = {{"action", "config_set"}, {"config", cfgJson}};
        Check(ipcReq["config"].contains("window_placement") &&
                  ipcReq["config"].contains("process_list_column_widths") &&
                  ipcReq["config"].contains("task_list_column_widths"),
              "GUI-01: config_set payload contains window_placement and *_column_widths");

        // Round-trip through a temporary config.json file.
        std::error_code ec;
        const std::filesystem::path tmpDir =
            std::filesystem::temp_directory_path() /
            (L"hancho_gui_layout_" + std::to_wstring(GetCurrentProcessId()));
        std::filesystem::remove_all(tmpDir, ec);
        std::filesystem::create_directories(tmpDir, ec);
        const std::filesystem::path cfgPath = tmpDir / L"config.json";
        {
            std::ofstream out(cfgPath, std::ios::binary | std::ios::trunc);
            out << cfgJson.dump(2);
        }
        std::string loadedStr;
        {
            std::ifstream in(cfgPath, std::ios::binary);
            loadedStr.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
        }
        nlohmann::json parsed = nlohmann::json::parse(loadedStr, nullptr, false);

        WINDOWPLACEMENT wpOut = {};
        bool hasWp = false;
        int procOut[14] = {};
        int taskOut[14] = {};
        bool taskCustomized = false;
        LoadShellLayoutFromConfig(parsed, wpOut, hasWp, procOut, 14, taskOut, 14, taskCustomized);

        Check(hasWp &&
                  wpOut.flags == wpIn.flags &&
                  wpOut.showCmd == wpIn.showCmd &&
                  wpOut.ptMinPosition.x == 10 && wpOut.ptMinPosition.y == 20 &&
                  wpOut.ptMaxPosition.x == -4 && wpOut.ptMaxPosition.y == -4 &&
                  wpOut.rcNormalPosition.left == 120 && wpOut.rcNormalPosition.top == 80 &&
                  wpOut.rcNormalPosition.right == 1480 && wpOut.rcNormalPosition.bottom == 960,
              "GUI-01: window_placement round-trips through config.json");

        bool procMatch = true;
        bool taskMatch = true;
        for (int i = 0; i < 14; ++i) {
            if (procOut[i] != procIn[i]) procMatch = false;
            if (taskOut[i] != taskIn[i]) taskMatch = false;
        }
        Check(procMatch && taskMatch && taskCustomized,
              "GUI-01: process_list_column_widths and task_list_column_widths round-trip through config.json");

        // Minimized showCmd normalizes to SW_SHOWNORMAL and non-positive widths are ignored.
        nlohmann::json edgeJson = {
            {"window_placement", {{"show_cmd", SW_SHOWMINIMIZED}}},
            {"process_list_column_widths", {0, -5, 222}}
        };
        WINDOWPLACEMENT wpEdge = {};
        bool hasEdgeWp = false;
        int procEdge[14] = {10, 20, 30, 40, 50, 60, 70, 80, 90, 100, 110, 120, 130, 140};
        int taskEdge[14] = {};
        bool taskEdgeCustom = false;
        LoadShellLayoutFromConfig(edgeJson, wpEdge, hasEdgeWp, procEdge, 14, taskEdge, 14, taskEdgeCustom);
        Check(hasEdgeWp && wpEdge.showCmd == SW_SHOWNORMAL &&
                  procEdge[0] == 10 && procEdge[1] == 20 && procEdge[2] == 222 && !taskEdgeCustom,
              "GUI-01: minimized show_cmd normalizes to SW_SHOWNORMAL and invalid widths are ignored");

        std::filesystem::remove_all(tmpDir, ec);
    }

    std::printf("%s (%d passed, %d failures)\n", g_failures ? "FAILED" : "ALL PASSED",
                g_passes, g_failures);
    return g_failures ? 1 : 0;
}
