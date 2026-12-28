# WCSP client sources

These files are copies of the client half of WinConsoleServer (commit `c76d4e7`):

- `protocol.h` / `protocol.cpp`
- `frame_reader.h` / `frame_reader.cpp`
- `iterminal_io.h`
- `remote_session.h` / `remote_session.cpp`

They implement the WCSP v1 wire protocol and the `RemoteSession` terminal backend
used by `TerminalView` in the standalone terminal client window (`src/term_client.cpp`).

Local changes made when importing them into Hancho:

- Fixed includes for the flat `src/wcsp` layout (`../common/frame_reader.h` and
  `../common/protocol.h` became `frame_reader.h` and `protocol.h`).
- Removed the WinConsoleServer `version.h` dependency. `hello.name` is now
  `"Hancho/" PC_VERSION` (or plain `"Hancho"` when `PC_VERSION` is not defined).

The server side lives in `../win_console_server/wcs_server.h` /
`../win_console_server/wcs_server.cpp` and
`../win_console_server/pty_session_manager.h` /
`../win_console_server/pty_session_manager.cpp`; it attaches WCSP sessions to
ConPTY jobs instead of spawning its own shells (except for the
`cmd` / `powershell` / `bash` compatibility modes).

The console client is `wct.exe` (`../wct_main.cpp` / `../wct_client.cpp`); it
relays the remote ConPTY to the current console without emulating it.

Terminal queries in the output (DA, DSR, CPR) are answered by the server's headless
emulator. A client whose own terminal answers them (`wct`) sets
`FeatureAnswersQueries` in HELLO, and the server stays quiet while it is attached.

The protocol reference is [`doc/obsoleted/wcsp.md`](../../doc/obsoleted/wcsp.md).
