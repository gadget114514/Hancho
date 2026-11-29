#pragma once

#include "common.h"

namespace pc {

// Runs the standalone IPMsg compatible dialog (host list, messages, file
// transfer, log and settings) as an IPC client. It does not create the main
// dashboard window; the editor itself starts the headless core first.
// Chat has no tray icon: it is a normal window that ends when closed. It is
// opened from the Hancho dashboard (toolbar button or tray menu).
// One dialog exists per data directory (named mutex); a second launch brings
// the existing window to the front instead of creating another one.
// Blocks until the dialog exits; returns the process exit code.
int RunIpmsgDialog();

// Brings an already running Chat window for the current data directory to the
// front. Returns false when no window exists.
bool ActivateIpmsgDialog();

// Sends draft text to the Chat compose box and activates the window.
// If Chat is not running yet, launches it and waits briefly.
bool SendDraftToIpmsgDialog(const std::wstring& text);

// Selects and highlights the given received message in the Chat window,
// showing its body and attachment list. Waits briefly for a newly opened window.
bool FocusIpmsgMessage(uint64_t messageId);

} // namespace pc
