// Regression test for the Win32 handle-inheritance behaviour behind delayed process
// cleanup: concurrent Pipe-mode jobs must not inherit each other's pipe handles.
//
// Hancho's Pipe-mode StartProcess creates an inheritable pipe write end and calls
// CreateProcessW(..., bInheritHandles = TRUE, ...) without a handle list. Any other
// process created in that window inherits the write end, so the owner's read thread
// does not see EOF until that unrelated process exits. The fix is a
// PROC_THREAD_ATTRIBUTE_HANDLE_LIST restricted to the child's own std handles.
//
// This test locks in both halves of that strategy:
//   1. Unrestricted inheritance: a long-lived child keeps the writer alive, so the
//      reader does not finish after the parent closes its own copy.
//   2. Restricted inheritance: the same child cannot keep the writer alive, so the
//      reader sees EOF while the child is still running.

#include <windows.h>

#include <atomic>
#include <cstdio>
#include <thread>
#include <vector>

namespace {

int g_failures = 0;

void Check(bool cond, const char* label) {
    std::printf("%s %s\n", cond ? "[PASS]" : "[FAIL]", label);
    std::fflush(stdout);
    if (!cond) ++g_failures;
}

bool MakeInheritablePipe(HANDLE& readEnd, HANDLE& writeEnd) {
    SECURITY_ATTRIBUTES sa = {};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;
    return CreatePipe(&readEnd, &writeEnd, &sa, 0) != FALSE;
}

HANDLE OpenInheritableNul() {
    SECURITY_ATTRIBUTES sa = {};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;
    return CreateFileW(L"NUL", GENERIC_READ | GENERIC_WRITE,
                       FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, nullptr);
}

struct SpawnResult {
    PROCESS_INFORMATION process = {};
    bool ok = false;
    DWORD error = 0;
};

// Start a long-lived child. When restricted is true the child inherits only its std
// handles; otherwise it inherits every inheritable handle in this process (the bug).
SpawnResult SpawnLongLivedChild(bool restricted, HANDLE inheritableNul) {
    SpawnResult result;

    STARTUPINFOEXW six = {};
    six.StartupInfo.cb = sizeof(six);
    six.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    six.StartupInfo.hStdInput = inheritableNul;
    six.StartupInfo.hStdOutput = inheritableNul;
    six.StartupInfo.hStdError = inheritableNul;

    DWORD flags = CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT;
    LPPROC_THREAD_ATTRIBUTE_LIST attributes = nullptr;
    std::vector<HANDLE> handles;

    if (restricted) {
        SIZE_T size = 0;
        InitializeProcThreadAttributeList(nullptr, 1, 0, &size);
        attributes = static_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(HeapAlloc(GetProcessHeap(), 0, size));
        if (!attributes || !InitializeProcThreadAttributeList(attributes, 1, 0, &size)) {
            result.error = GetLastError();
            if (attributes) HeapFree(GetProcessHeap(), 0, attributes);
            return result;
        }
        handles.push_back(inheritableNul);
        if (!UpdateProcThreadAttribute(attributes, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                                       handles.data(), handles.size() * sizeof(HANDLE),
                                       nullptr, nullptr)) {
            result.error = GetLastError();
            DeleteProcThreadAttributeList(attributes);
            HeapFree(GetProcessHeap(), 0, attributes);
            return result;
        }
        six.lpAttributeList = attributes;
        flags |= EXTENDED_STARTUPINFO_PRESENT;
    }

    wchar_t command[] = L"ping -n 60 127.0.0.1";
    result.ok = CreateProcessW(nullptr, command, nullptr, nullptr, TRUE, flags, nullptr, nullptr,
                               &six.StartupInfo, &result.process) != FALSE;
    result.error = result.ok ? 0 : GetLastError();

    if (attributes) {
        DeleteProcThreadAttributeList(attributes);
        HeapFree(GetProcessHeap(), 0, attributes);
    }
    return result;
}

// Spawn a child, close our write end, then report whether the reader reached EOF while
// the child was still alive.
void RunCase(bool restricted, const char* label) {
    HANDLE readEnd = nullptr;
    HANDLE writeEnd = nullptr;
    if (!MakeInheritablePipe(readEnd, writeEnd)) {
        Check(false, label);
        return;
    }

    HANDLE nul = OpenInheritableNul();
    if (nul == INVALID_HANDLE_VALUE) {
        CloseHandle(readEnd);
        CloseHandle(writeEnd);
        Check(false, label);
        return;
    }

    SpawnResult child = SpawnLongLivedChild(restricted, nul);
    CloseHandle(nul);
    if (!child.ok) {
        CloseHandle(readEnd);
        CloseHandle(writeEnd);
        std::printf("[FAIL] %s: CreateProcessW failed (%lu)\n", label,
                    static_cast<unsigned long>(child.error));
        std::fflush(stdout);
        ++g_failures;
        return;
    }

    // The child has inherited (or not) the write end by now; our copy is not needed.
    CloseHandle(writeEnd);

    std::atomic<bool> readerDone{false};
    DWORD bytesRead = 0;
    std::thread reader([&] {
        char buffer[64];
        DWORD got = 0;
        ReadFile(readEnd, buffer, sizeof(buffer), &got, nullptr);
        bytesRead = got;
        readerDone.store(true);
    });

    // Give the reader a moment; a leaked writer keeps it blocked here.
    Sleep(300);
    const bool eofWhileChildAlive = readerDone.load();

    // Always terminate the child so the test cannot leak a process.
    TerminateProcess(child.process.hProcess, 1);
    WaitForSingleObject(child.process.hProcess, 5000);
    reader.join();

    if (restricted) {
        Check(eofWhileChildAlive && bytesRead == 0,
              "restricted handle list does not leak the pipe write end");
    } else {
        Check(!eofWhileChildAlive,
              "unrestricted inheritance leaks the pipe write end (regression guard)");
        Check(bytesRead == 0, "reader sees EOF after the leaked writer is terminated");
    }

    CloseHandle(readEnd);
    CloseHandle(child.process.hProcess);
    CloseHandle(child.process.hThread);
}

} // namespace

int main() {
    SetConsoleOutputCP(CP_UTF8);
    RunCase(false, "unrestricted inheritance");
    RunCase(true, "restricted handle list");
    std::printf("%d failure(s)\n", g_failures);
    return g_failures == 0 ? 0 : 1;
}
