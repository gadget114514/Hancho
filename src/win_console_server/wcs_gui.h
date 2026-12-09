#pragma once

#include <atomic>
#include <windows.h>

#include "win_console_server/wcs_server.h"

namespace wcs_server {

// Runs the WinConsoleServer system tray icon and management window message loop.
// Exits when stopRequested becomes true, stopEvent is signaled, or the user
// chooses Exit from the tray menu.
int RunWcsGui(WcsServer& server,
              WcsServerConfig& config,
              std::atomic<bool>& stopRequested,
              HANDLE stopEvent,
              bool showWindowOnStart);

} // namespace wcs_server
