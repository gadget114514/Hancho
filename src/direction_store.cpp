#include "direction_store.h"

#include "common.h"
#include "task_lineage_view.h"

#include <atomic>
#include <cctype>
#include <cwchar>
#include <exception>
#include <filesystem>
#include <system_error>

namespace pc {

namespace {

std::atomic<uint64_t> gDirectoryScanCount{0};

std::wstring RecordPathWide(const std::wstring& dir, const std::string& id) {
    // Implicit direction ids are "job:<jobId>"; ':' is not a legal Windows file name character.
    std::string safe = id;
    for (char& c : safe) {
        if (c == ':') c = '_';
    }
    return PathJoinWide(dir, Utf8ToWide(safe + ".json"));
}

std::wstring SeqPathWide(const std::wstring& dir) {
    return PathJoinWide(dir, L"_next_id.txt");
}

long long ReadSeqFile(const std::wstring& dir) {
    const std::string raw = ReadFileUtf8Wide(SeqPathWide(dir));
    if (raw.empty()) return 0;
    try {
        long long v = std::stoll(raw);
        return v > 0 ? v : 0;
    } catch (...) {
        return 0;
    }
}

void WriteSeqFile(const std::wstring& dir, long long n) {
    if (dir.empty() || n <= 0) return;
    try {
        WriteFileAtomicWide(SeqPathWide(dir), std::to_string(n) + "\n");
    } catch (...) {
    }
}

std::string ActiveDirectionIdPrefix(const std::wstring& storeDir) {
    std::wstring cfgPath;
    if (!storeDir.empty()) {
        const std::filesystem::path parent = std::filesystem::path(storeDir).parent_path();
        if (!parent.empty()) cfgPath = PathJoinWide(parent.wstring(), L"config.json");
    }
    if (cfgPath.empty()) cfgPath = PathJoinWide(GetEffectiveDataDirectoryWide(), L"config.json");
    // config.json is cached by FileStamp: an unchanged file is neither read nor parsed again.
    static CachedJsonFile<nlohmann::json> cache;
    const auto parser = [](const std::string& content, nlohmann::json& out, std::string&) -> bool {
        if (content.empty()) {
            out = nlohmann::json::object();
            return true;
        }
        nlohmann::json parsed = nlohmann::json::parse(content, nullptr, false);
        out = parsed.is_discarded() ? nlohmann::json::object() : std::move(parsed);
        return true;
    };
    nlohmann::json cfg;
    std::string cfgErr;
    if (!cache.GetOrLoad(cfgPath, parser, cfg, cfgErr) || cfg.empty()) return DirectionStore::kIdPrefix;
    return ParseIdPrefixesFromConfigJson(cfg).direction;
}

bool ParseAutoNumberWithPrefix(const std::string& id, const std::string& prefix, long long& outN) {
    if (prefix.empty() || id.size() <= prefix.size() || id.compare(0, prefix.size(), prefix) != 0) return false;
    long long n = 0;
    for (size_t i = prefix.size(); i < id.size(); ++i) {
        const char c = id[i];
        if (c < '0' || c > '9') return false;
        if (n > 1000000000000LL) return false;
        n = n * 10 + (c - '0');
    }
    outN = n;
    return true;
}

bool ParseAutoNumber(const std::string& id, long long& outN, const std::string& extraPrefix = "") {
    if (ParseAutoNumberWithPrefix(id, DirectionStore::kIdPrefix, outN)) return true;
    if (!extraPrefix.empty() && extraPrefix != DirectionStore::kIdPrefix &&
        ParseAutoNumberWithPrefix(id, extraPrefix, outN)) return true;
    return false;
}

// Compare records ignoring rev: rev is assigned by the core and can be ahead of what an
// external editor has on disk. Only an actual content change counts as an external edit.
bool SameRecordContent(const nlohmann::json& a, const nlohmann::json& b) {
    if (!a.is_object() || !b.is_object()) return a == b;
    nlohmann::json ca = a;
    nlohmann::json cb = b;
    ca.erase("rev");
    cb.erase("rev");
    return ca == cb;
}

} // namespace

#ifdef _WIN32
namespace {
constexpr DWORD kWatchBufferBytes = 64 * 1024;
constexpr DWORD kWatchFilter =
    FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_LAST_WRITE | FILE_NOTIFY_CHANGE_SIZE;
// How long a read waits for a notification of a change it was signaled about, when none has
// arrived yet. A change that is still undelivered after this is treated as unidentified.
constexpr DWORD kCollectQuietMs = 50;
// Upper bound for names kept between two Collect() calls. Past it the names are dropped and the
// next Collect() reports overflow, so memory stays bounded when nothing reads for a long time.
constexpr size_t kMaxPendingNames = 4096;

bool IsJsonFileName(const std::wstring& name) {
    return name.size() >= 5 && _wcsicmp(name.c_str() + name.size() - 5, L".json") == 0;
}
} // namespace

bool JsonDirectoryWatch::Start(const std::wstring& dir) {
    Stop();
    dir_ = CreateFileW(dir.c_str(), FILE_LIST_DIRECTORY,
                       FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                       OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OVERLAPPED, nullptr);
    if (dir_ == INVALID_HANDLE_VALUE) return false;
    port_ = CreateIoCompletionPort(dir_, nullptr, 0, 0);
    if (!port_) {
        Stop();
        return false;
    }
    if (!StartGate(dir)) {
        Stop();
        return false;
    }
    for (Slot& slot : slots_) {
        slot.buffer.assign(kWatchBufferBytes, 0);
        if (!Issue(slot)) {
            Stop();
            return false;
        }
    }
    return true;
}

void JsonDirectoryWatch::Stop() {
    if (dir_ != INVALID_HANDLE_VALUE) {
        for (Slot& slot : slots_) {
            if (slot.pending) CancelIoEx(dir_, &slot.ov);
        }
        // Wait for the cancelled reads so the OVERLAPPEDs and buffers outlive the requests.
        while (slots_[0].pending || slots_[1].pending) {
            DWORD ignored = 0;
            ULONG_PTR key = 0;
            OVERLAPPED* done = nullptr;
            GetQueuedCompletionStatus(port_, &ignored, &key, &done, INFINITE);
            if (!done) break;  // the port itself failed
            for (Slot& slot : slots_) {
                if (done == &slot.ov) slot.pending = false;
            }
        }
        CloseHandle(dir_);
        dir_ = INVALID_HANDLE_VALUE;
    }
    if (port_) {
        CloseHandle(port_);
        port_ = nullptr;
    }
    StopGate();
    names_.clear();
    anyEvent_ = false;
    overflow_ = false;
    for (Slot& slot : slots_) {
        slot.ov = OVERLAPPED{};
        slot.buffer.clear();
        slot.pending = false;
    }
}

bool JsonDirectoryWatch::StartGate(const std::wstring& dir) {
    gateRequest_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    gateReply_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!gateRequest_ || !gateReply_) return false;
    gateEnd_ = false;
    try {
        gateThread_ = std::thread([this, dir] {
            gate_ = FindFirstChangeNotificationW(dir.c_str(), FALSE, kWatchFilter);
            SetEvent(gateReply_);
            while (WaitForSingleObject(gateRequest_, INFINITE) == WAIT_OBJECT_0 && !gateEnd_) {
                FindNextChangeNotification(gate_);
                SetEvent(gateReply_);
            }
        });
    } catch (const std::system_error&) {
        return false;
    }
    WaitForSingleObject(gateReply_, INFINITE);
    return gate_ != INVALID_HANDLE_VALUE;
}

void JsonDirectoryWatch::StopGate() {
    if (gateThread_.joinable()) {
        gateEnd_ = true;
        SetEvent(gateRequest_);
        gateThread_.join();
    }
    if (gate_ != INVALID_HANDLE_VALUE) {
        FindCloseChangeNotification(gate_);
        gate_ = INVALID_HANDLE_VALUE;
    }
    for (HANDLE* h : {&gateRequest_, &gateReply_}) {
        if (*h) CloseHandle(*h);
        *h = nullptr;
    }
}

void JsonDirectoryWatch::ArmGate() {
    SetEvent(gateRequest_);
    WaitForSingleObject(gateReply_, INFINITE);
}

bool JsonDirectoryWatch::Issue(Slot& slot) {
    slot.ov = OVERLAPPED{};
    DWORD ignored = 0;
    const BOOL ok = ReadDirectoryChangesW(dir_, slot.buffer.data(), kWatchBufferBytes, FALSE,
                                          kWatchFilter, &ignored, &slot.ov, nullptr);
    slot.pending = (ok != FALSE) || GetLastError() == ERROR_IO_PENDING;
    return slot.pending;
}

void JsonDirectoryWatch::AddName(const std::wstring& name) {
    if (!names_.empty() && _wcsicmp(names_.back().c_str(), name.c_str()) == 0) return;
    if (names_.size() >= kMaxPendingNames) {
        names_.clear();
        overflow_ = true;
        return;
    }
    names_.push_back(name);
}

void JsonDirectoryWatch::RearmGate() {
    if (gate_ == INVALID_HANDLE_VALUE) return;
    // Arming clears the signaled state. A few tries cover a change that
    // lands between the wait and the re-arm.
    for (int i = 0; i < 4 && WaitForSingleObject(gate_, 0) == WAIT_OBJECT_0; ++i) {
        ArmGate();
    }
}

bool JsonDirectoryWatch::Pump(DWORD waitMs, const std::wstring* match, bool* matched) {
    if (dir_ == INVALID_HANDLE_VALUE) return false;
    DWORD bytes = 0;
    ULONG_PTR key = 0;
    OVERLAPPED* done = nullptr;
    const BOOL ok = GetQueuedCompletionStatus(port_, &bytes, &key, &done, waitMs);
    if (!done) {
        if (GetLastError() == WAIT_TIMEOUT) return false;
        Stop();  // Stop() clears the pending state, so the overflow is recorded afterwards
        overflow_ = true;
        return false;
    }
    Slot& slot = done == &slots_[0].ov ? slots_[0] : slots_[1];
    slot.pending = false;
    // A failed read may have lost events, so the caller must rescan. The read is issued again
    // below, so the watch keeps working.
    // bytes == 0 means the kernel buffer overflowed and individual events were lost.
    if (!ok || bytes == 0) {
        overflow_ = true;
    } else {
        anyEvent_ = true;
        const BYTE* p = slot.buffer.data();
        for (;;) {
            const auto* info = reinterpret_cast<const FILE_NOTIFY_INFORMATION*>(p);
            const std::wstring name(info->FileName, info->FileNameLength / sizeof(WCHAR));
            if (match && matched && _wcsicmp(name.c_str(), match->c_str()) == 0) *matched = true;
            AddName(name);
            if (info->NextEntryOffset == 0) break;
            p += info->NextEntryOffset;
        }
    }
    if (!Issue(slot)) {
        Stop();
        overflow_ = true;
    }
    return true;
}

void JsonDirectoryWatch::AwaitWrite(const std::wstring& fileName, DWORD timeoutMs) {
    if (dir_ == INVALID_HANDLE_VALUE) return;
    const ULONGLONG deadline = GetTickCount64() + timeoutMs;
    bool matched = false;
    // Stop as soon as overflow is known: a notification lost to an aborted read or a kernel buffer
    // overflow cannot arrive, so waiting only stalls the caller (it runs under the store mutex).
    while (!matched && !overflow_ && dir_ != INVALID_HANDLE_VALUE) {
        const ULONGLONG now = GetTickCount64();
        if (now >= deadline) break;
        Pump(static_cast<DWORD>(deadline - now), &fileName, &matched);
    }
    // No match: the notification of our write may never come (for example the rename failed while
    // another process held the target open). Flag overflow so the next read rescans. The change is
    // then found by that scan instead of being lost. overflow_ is not cleared here.
    if (!matched) overflow_ = true;
    // Our write is reported (its last event is the rename to fileName, so the earlier events
    // of the same write were delivered before it). Its gate signals are accounted for: re-arm, and
    // start counting completions afresh, so only changes after this point can need a quiet wait.
    // The names stay in names_ and are classified by the next Collect(), where our own file
    // matches its remembered stamp and needs no scan.
    RearmGate();
    anyEvent_ = false;
}

void JsonDirectoryWatch::Collect(Changes& out) {
    if (dir_ == INVALID_HANDLE_VALUE) {
        out.overflow = true;
        return;
    }
    // Take the notifications that have already been delivered.
    while (Pump(0, nullptr, nullptr)) {
    }
    if (gate_ != INVALID_HANDLE_VALUE && WaitForSingleObject(gate_, 0) == WAIT_OBJECT_0) {
        // Re-arm the gate: changes from now on signal it again.
        ArmGate();
        // The gate says something changed but no notification names it yet: give it a short
        // moment to be delivered. Still nothing means the change cannot be identified.
        // When overflow is already known (for example a read was aborted), the quiet wait cannot
        // change the result, so it is skipped.
        if (!anyEvent_ && !overflow_ && Pump(kCollectQuietMs, nullptr, nullptr)) {
            while (Pump(0, nullptr, nullptr)) {
            }
        }
        if (!anyEvent_) overflow_ = true;
    }
    for (const std::wstring& name : names_) {
        if (IsJsonFileName(name)) out.jsonNames.push_back(name);
    }
    if (overflow_) out.overflow = true;
    names_.clear();
    anyEvent_ = false;
    overflow_ = false;
}

bool DirectionStore::ChangeNeedsScanLocked(const std::wstring& fileName) const {
    const std::wstring path = PathJoinWide(dir_, fileName);
    FileStamp current;
    const bool exists = ReadFileStamp(path, current);
    const auto known = fileStamps_.find(path);
    if (!exists) {
        // A record we hold whose file vanished was deleted externally. A name we do not hold
        // (for example our own Remove) needs nothing.
        return known != fileStamps_.end();
    }
    if (known == fileStamps_.end() || !known->second.valid) return true;
    return known->second.mtime != current.mtime || known->second.size != current.size;
}

bool DirectionStore::CollectNeedsScanLocked() const {
    JsonDirectoryWatch::Changes changes;
    watch_.Collect(changes);
    if (changes.overflow) return true;
    bool needsScan = false;
    for (const std::wstring& name : changes.jsonNames) {
        if (ChangeNeedsScanLocked(name)) needsScan = true;
    }
    return needsScan;
}
#endif

bool DirectionStore::ReadFileStamp(const std::wstring& path, FileStamp& outStamp) {
    outStamp = FileStamp{};
#ifdef _WIN32
    // One syscall and the exact same 100ns ftLastWriteTime / byte-size representation as
    // FindFirstFileExW's WIN32_FIND_DATAW, so RememberFileLocked() matches the directory scan.
    WIN32_FILE_ATTRIBUTE_DATA attr = {};
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &attr)) return false;
    if (attr.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) return false;
    outStamp.mtime = (static_cast<uint64_t>(attr.ftLastWriteTime.dwHighDateTime) << 32) |
                     static_cast<uint64_t>(attr.ftLastWriteTime.dwLowDateTime);
    outStamp.size = (static_cast<uint64_t>(attr.nFileSizeHigh) << 32) |
                    static_cast<uint64_t>(attr.nFileSizeLow);
    outStamp.valid = true;
    return true;
#else
    uint64_t mtime = 0;
    if (!GetFileMtimeWide(path, mtime)) return false;
    std::error_code ec;
    const std::uintmax_t size = std::filesystem::file_size(std::filesystem::path(path), ec);
    if (ec) return false;
    outStamp.mtime = mtime;
    outStamp.size = static_cast<uint64_t>(size);
    outStamp.valid = true;
    return true;
#endif
}

void DirectionStore::RememberFileLocked(const std::string& id, const std::wstring& path) const {
    auto old = idToFile_.find(id);
    if (old != idToFile_.end() && old->second != path) {
        fileToId_.erase(old->second);
        fileStamps_.erase(old->second);
    }
    idToFile_[id] = path;
    fileToId_[path] = id;
    FileStamp stamp;
    if (ReadFileStamp(path, stamp)) fileStamps_[path] = stamp;
    else fileStamps_.erase(path);
}

void DirectionStore::ForgetFileLocked(const std::string& id) const {
    auto it = idToFile_.find(id);
    if (it == idToFile_.end()) return;
    fileToId_.erase(it->second);
    fileStamps_.erase(it->second);
    idToFile_.erase(it);
}

DirectionStore::~DirectionStore() = default;

void DirectionStore::Open(const std::wstring& dir) {
    std::lock_guard<std::mutex> lock(mutex_);
    dir_ = dir;
    records_.clear();
    fileToId_.clear();
    idToFile_.clear();
    fileStamps_.clear();
    pendingExternalChangedIds_.clear();
    pendingExternalAnyChange_ = false;
    snapshot_.reset();
    EnsureDirectoryWide(dir_);
#ifdef _WIN32
    // Start watching before the initial scan: a change made during the scan is then either
    // already loaded or reported to the next read, never lost. If the watch cannot start,
    // every read rescans, which is correct but slower.
    watch_.Start(dir_);
    needsScan_ = false;
#endif
    maxAutoNumber_ = ReadSeqFile(dir_);
    const std::string activePref = ActiveDirectionIdPrefix(dir_);
    std::error_code ec;
    std::filesystem::directory_iterator it(std::filesystem::path(dir_), ec);
    if (ec) return;
    for (const auto& entry : it) {
        std::error_code entryEc;
        if (!entry.is_regular_file(entryEc)) continue;
        const std::filesystem::path p = entry.path();
        if (p.extension() != ".json") continue;
        const std::string raw = ReadFileUtf8Wide(p.wstring());
        nlohmann::json record = nlohmann::json::parse(raw, nullptr, false);
        if (record.is_discarded() || !record.is_object()) continue;
        if (!record.contains("id") || !record["id"].is_string()) continue;
        // Key by the stored id, not the file stem: an implicit "job:<id>" direction is stored
        // under a sanitized file name.
        const std::string key = record["id"].get<std::string>();
        long long n = 0;
        if (ParseAutoNumber(key, n, activePref) && n > maxAutoNumber_) maxAutoNumber_ = n;
        records_[key] = std::move(record);
        RememberFileLocked(key, p.wstring());
    }
}

bool DirectionStore::ReloadExternalLocked() const {
    if (dir_.empty()) return false;
#ifdef _WIN32
    // No pending change for a record we do not hold: zero filesystem syscalls beyond the watch read.
    const bool mustScan = needsScan_ || CollectNeedsScanLocked();
    needsScan_ = false;
    if (!mustScan) return false;
#endif
    gDirectoryScanCount.fetch_add(1);
    struct ScannedFile {
        std::wstring path;
        FileStamp stamp;
    };
    std::vector<ScannedFile> files;
#ifdef _WIN32
    // One FindFirstFileExW syscall gives both the name and the FileStamp (100ns mtime + size),
    // replacing directory_iterator + GetFileMtimeWide + file_size (3 syscalls per file).
    std::wstring pattern = dir_;
    if (!pattern.empty() && pattern.back() != L'\\' && pattern.back() != L'/') pattern += L'\\';
    pattern += L"*.json";
    WIN32_FIND_DATAW fd = {};
    HANDLE hFind = FindFirstFileExW(
        pattern.c_str(), FindExInfoBasic, &fd, FindExSearchNameMatch, nullptr,
        FIND_FIRST_EX_LARGE_FETCH);
    if (hFind == INVALID_HANDLE_VALUE) {
        if (GetLastError() != ERROR_FILE_NOT_FOUND) return false;  // directory temporarily missing
    } else {
        do {
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
            FileStamp stamp;
            stamp.mtime = (static_cast<uint64_t>(fd.ftLastWriteTime.dwHighDateTime) << 32) |
                          static_cast<uint64_t>(fd.ftLastWriteTime.dwLowDateTime);
            stamp.size = (static_cast<uint64_t>(fd.nFileSizeHigh) << 32) |
                         static_cast<uint64_t>(fd.nFileSizeLow);
            stamp.valid = true;
            files.push_back({PathJoinWide(dir_, fd.cFileName), stamp});
        } while (FindNextFileW(hFind, &fd));
        FindClose(hFind);
    }
#else
    std::error_code ec;
    std::filesystem::directory_iterator it(std::filesystem::path(dir_), ec);
    if (ec) return false;  // directory temporarily missing: keep the loaded records
    for (const auto& entry : it) {
        std::error_code entryEc;
        if (!entry.is_regular_file(entryEc)) continue;
        const std::filesystem::path p = entry.path();
        if (p.extension() != ".json") continue;
        FileStamp stamp;
        const bool stampOk = ReadFileStamp(p.wstring(), stamp);
        files.push_back({p.wstring(), stampOk ? stamp : FileStamp{}});
    }
#endif

    std::string activePref;
    bool activePrefLoaded = false;
    bool anyChanged = false;
    std::set<std::string> seenIds;
    for (const auto& scanned : files) {
        const std::wstring& pathW = scanned.path;
        const FileStamp& stamp = scanned.stamp;
        auto fileIdIt = fileToId_.find(pathW);
        if (!stamp.valid) {
            // Locked by an editor or vanished after enumeration: keep the last good record.
            if (fileIdIt != fileToId_.end() && records_.count(fileIdIt->second) > 0) {
                seenIds.insert(fileIdIt->second);
            }
            continue;
        }

        auto stampIt = fileStamps_.find(pathW);
        if (fileIdIt != fileToId_.end() && stampIt != fileStamps_.end() &&
            stampIt->second.valid && stampIt->second.mtime == stamp.mtime &&
            stampIt->second.size == stamp.size && records_.count(fileIdIt->second) > 0) {
            seenIds.insert(fileIdIt->second);
            continue;
        }

        const std::string raw = ReadFileUtf8Wide(pathW);
        nlohmann::json record = nlohmann::json::parse(raw, nullptr, false);
        if (record.is_discarded() || !record.is_object() ||
            !record.contains("id") || !record["id"].is_string()) {
            // A partially written or invalid file must not drop the last good record.
            // Leave the stamp alone so the next read tries again.
            if (fileIdIt != fileToId_.end() && records_.count(fileIdIt->second) > 0) {
                seenIds.insert(fileIdIt->second);
            }
            continue;
        }
        const std::string key = record["id"].get<std::string>();

        // The file at this path may have been replaced with a different record id.
        if (fileIdIt != fileToId_.end() && fileIdIt->second != key) {
            const std::string previousId = fileIdIt->second;
            auto prevLoc = idToFile_.find(previousId);
            if (prevLoc != idToFile_.end() && prevLoc->second == pathW) {
                idToFile_.erase(prevLoc);
                if (records_.erase(previousId) > 0) {
                    BumpVersionLocked();
                    pendingExternalAnyChange_ = true;
                    anyChanged = true;
                }
            }
        }
        // The same id moved to another file: forget the stale location.
        auto oldLoc = idToFile_.find(key);
        if (oldLoc != idToFile_.end() && oldLoc->second != pathW) {
            fileToId_.erase(oldLoc->second);
            fileStamps_.erase(oldLoc->second);
        }
        fileToId_[pathW] = key;
        idToFile_[key] = pathW;
        fileStamps_[pathW] = stamp;
        seenIds.insert(key);

        if (!activePrefLoaded) {
            activePref = ActiveDirectionIdPrefix(dir_);
            activePrefLoaded = true;
        }
        long long n = 0;
        if (ParseAutoNumber(key, n, activePref) && n > maxAutoNumber_) {
            maxAutoNumber_ = n;
            WriteSeqFile(dir_, maxAutoNumber_);
        }
        auto existing = records_.find(key);
        if (existing == records_.end()) {
            records_[key] = record;
            BumpVersionLocked();
            pendingExternalChangedIds_.insert(key);
            pendingExternalAnyChange_ = true;
            anyChanged = true;
        } else if (!SameRecordContent(existing->second, record)) {
            existing->second = record;
            BumpVersionLocked();
            pendingExternalChangedIds_.insert(key);
            pendingExternalAnyChange_ = true;
            anyChanged = true;
        }
    }

    std::vector<std::string> missingIds;
    for (const auto& [id, path] : idToFile_) {
        (void)path;
        if (seenIds.count(id) == 0) missingIds.push_back(id);
    }
    for (const std::string& id : missingIds) {
        ForgetFileLocked(id);
        if (records_.erase(id) > 0) {
            pendingExternalChangedIds_.erase(id);
            BumpVersionLocked();
            pendingExternalAnyChange_ = true;
            anyChanged = true;
        }
    }
    return anyChanged;
}

void DirectionStore::BumpVersionLocked() const {
    ++version_;
    snapshot_.reset();
}

void DirectionStore::DrainSelfNotificationLocked(const std::wstring& ownFileName) const {
#ifdef _WIN32
    // Waits until the notification of our own write has been delivered, so it is in the pending
    // list when the next read classifies it: its stamp was remembered, so it is a no-op there.
    // Other changes stay pending and are classified by the next read; none is dropped.
    watch_.AwaitWrite(ownFileName, kOwnWriteAwaitMs);
#else
    (void)ownFileName;
#endif
}

std::shared_ptr<const std::map<std::string, nlohmann::json>> DirectionStore::AllSnapshot() const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!snapshot_) snapshot_ = std::make_shared<const std::map<std::string, nlohmann::json>>(records_);
    return snapshot_;
}

uint64_t DirectionStore::DirectoryScanCountForTest() {
    return gDirectoryScanCount.load();
}

bool DirectionStore::ReloadExternal() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return ReloadExternalLocked();
}

std::vector<std::string> DirectionStore::TakeExternalChangedIds() const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<std::string> ids(pendingExternalChangedIds_.begin(), pendingExternalChangedIds_.end());
    pendingExternalChangedIds_.clear();
    return ids;
}

bool DirectionStore::TakeExternalAnyChange() const {
    std::lock_guard<std::mutex> lock(mutex_);
    const bool any = pendingExternalAnyChange_;
    pendingExternalAnyChange_ = false;
    return any;
}

void DirectionStore::SetInMemoryRev(const std::string& id, uint64_t rev) const {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = records_.find(id);
    if (it == records_.end() || !it->second.is_object()) return;
    it->second["rev"] = rev;
    snapshot_.reset();
}

bool DirectionStore::ValidateId(const std::string& id, std::string& outError) {
    outError.clear();
    if (id.empty()) {
        outError = "direction id is required";
        return false;
    }
    if (id.size() > kIdMaxLength) {
        outError = "direction id must be at most 64 characters";
        return false;
    }
    // 102-7: a legacy job without direction_id gets an implicit direction named "job:<jobId>".
    if (id.rfind("job:", 0) == 0) {
        if (id.size() == 4) {
            outError = "direction id is required";
            return false;
        }
        for (size_t i = 4; i < id.size(); ++i) {
            const unsigned char u = static_cast<unsigned char>(id[i]);
            if (!(std::isalnum(u) || id[i] == '_' || id[i] == '-')) {
                outError = "direction id may contain only letters, digits, '_' and '-'";
                return false;
            }
        }
        return true;
    }
    const std::string activePref = ActiveDirectionIdPrefix(L"");
    const bool matchesDefault = (id.compare(0, std::char_traits<char>::length(kIdPrefix), kIdPrefix) == 0);
    const bool matchesActive = (!activePref.empty() && id.rfind(activePref, 0) == 0);
    if (!matchesDefault && !matchesActive) {
        outError = (activePref == kIdPrefix)
            ? "direction id must start with 'dir_'"
            : ("direction id must start with '" + activePref + "' or 'dir_'");
        return false;
    }
    for (char c : id) {
        const unsigned char u = static_cast<unsigned char>(c);
        if (!(std::isalnum(u) || c == '_' || c == '-')) {
            outError = "direction id may contain only letters, digits, '_' and '-'";
            return false;
        }
    }
    return true;
}

bool DirectionStore::ValidateCardNumber(const std::string& number, std::string& outError) {
    outError.clear();
    if (number.empty()) {
        outError = "card number is required";
        return false;
    }
    if (number.size() > kCardNumberMaxBytes) {
        outError = "card number must be at most 64 characters";
        return false;
    }
    if (number.compare(0, std::char_traits<char>::length(kIdPrefix), kIdPrefix) == 0) {
        outError = "card number must not start with 'dir_'";
        return false;
    }
    const std::string activePref = ActiveDirectionIdPrefix(L"");
    if (!activePref.empty() && activePref != kIdPrefix && number.rfind(activePref, 0) == 0) {
        outError = "card number must not start with '" + activePref + "'";
        return false;
    }
    for (char c : number) {
        const unsigned char u = static_cast<unsigned char>(c);
        if (!(std::isalnum(u) || c == '-' || c == '_' || c == '.')) {
            outError = "card number may contain only letters, digits, '-', '_' and '.'";
            return false;
        }
    }
    return true;
}

bool DirectionStore::ValidateSize(const char* field, const std::string& value, size_t maxBytes,
                                  std::string& outError) {
    outError.clear();
    if (value.size() <= maxBytes) return true;
    outError = std::string(field) + " exceeds " + std::to_string(maxBytes) + " bytes";
    return false;
}

std::string DirectionStore::NextId() const {
    std::lock_guard<std::mutex> lock(mutex_);
    ReloadExternalLocked();
    // maxAutoNumber_ already covers every loaded record (Open, ReloadExternalLocked, Create, Save),
    // so this is O(1) and does not scan records_.
    return ActiveDirectionIdPrefix(dir_) + std::to_string(maxAutoNumber_ + 1);
}

bool DirectionStore::WriteRecordLocked(const nlohmann::json& record, std::string& outError) {
    outError.clear();
    const std::string id = record.value("id", std::string());
    const std::wstring path = RecordPathWide(dir_, id);
    bool written = true;
    try {
        WriteFileAtomicWide(path, record.dump(2) + "\n");
    } catch (const std::exception& e) {
        outError = std::string("failed to write direction record: ") + e.what();
        written = false;
    }
    if (written) RememberFileLocked(id, path);
    DrainSelfNotificationLocked(std::filesystem::path(path).filename().wstring());
    return written;
}

bool DirectionStore::Create(const nlohmann::json& record, std::string& outError) {
    outError.clear();
    if (!record.is_object() || !record.contains("id") || !record["id"].is_string()) {
        outError = "direction record needs an id";
        return false;
    }
    const std::string id = record["id"].get<std::string>();
    std::lock_guard<std::mutex> lock(mutex_);
    ReloadExternalLocked();
    if (records_.count(id) > 0) {
        outError = "direction '" + id + "' already exists";
        return false;
    }
    if (!WriteRecordLocked(record, outError)) return false;
    const std::string activePref = ActiveDirectionIdPrefix(dir_);
    long long n = 0;
    if (ParseAutoNumber(id, n, activePref) && n > maxAutoNumber_) {
        maxAutoNumber_ = n;
        WriteSeqFile(dir_, maxAutoNumber_);
    }
    records_[id] = record;
    pendingExternalChangedIds_.erase(id);
    BumpVersionLocked();
    return true;
}

bool DirectionStore::Save(const nlohmann::json& record, std::string& outError) {
    outError.clear();
    if (!record.is_object() || !record.contains("id") || !record["id"].is_string()) {
        outError = "direction record needs an id";
        return false;
    }
    const std::string id = record["id"].get<std::string>();
    std::lock_guard<std::mutex> lock(mutex_);
    ReloadExternalLocked();
    if (records_.count(id) == 0) {
        outError = "direction '" + id + "' not found";
        return false;
    }
    if (!WriteRecordLocked(record, outError)) return false;
    const std::string activePref = ActiveDirectionIdPrefix(dir_);
    long long n = 0;
    if (ParseAutoNumber(id, n, activePref) && n > maxAutoNumber_) {
        maxAutoNumber_ = n;
        WriteSeqFile(dir_, maxAutoNumber_);
    }
    records_[id] = record;
    pendingExternalChangedIds_.erase(id);
    BumpVersionLocked();
    return true;
}

bool DirectionStore::Remove(const std::string& id, std::string& outError) {
    outError.clear();
    std::lock_guard<std::mutex> lock(mutex_);
    ReloadExternalLocked();
    if (records_.count(id) == 0) {
        outError = "direction '" + id + "' not found";
        return false;
    }
    std::error_code ec;
    std::filesystem::remove(std::filesystem::path(RecordPathWide(dir_, id)), ec);
    ForgetFileLocked(id);
    DrainSelfNotificationLocked(std::filesystem::path(RecordPathWide(dir_, id)).filename().wstring());
    records_.erase(id);
    pendingExternalChangedIds_.erase(id);
    BumpVersionLocked();
    return true;
}

bool DirectionStore::Get(const std::string& id, nlohmann::json& outRecord) const {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = records_.find(id);
    if (it == records_.end()) return false;
    outRecord = it->second;
    return true;
}

bool DirectionStore::Exists(const std::string& id) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return records_.count(id) > 0;
}

std::vector<nlohmann::json> DirectionStore::All() const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<nlohmann::json> out;
    out.reserve(records_.size());
    for (const auto& [id, record] : records_) {
        (void)id;
        out.push_back(record);
    }
    return out;
}

int64_t DirectionStore::Version() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return version_;
}

uint64_t DirectionStore::MaxRev() const {
    std::lock_guard<std::mutex> lock(mutex_);
    uint64_t maxRev = 0;
    for (const auto& [id, record] : records_) {
        (void)id;
        if (record.is_object() && record.contains("rev") && record["rev"].is_number_unsigned()) {
            const uint64_t r = record["rev"].get<uint64_t>();
            if (r > maxRev) maxRev = r;
        }
    }
    return maxRev;
}

std::vector<nlohmann::json> DirectionStore::SinceRev(uint64_t sinceRev, bool includeZero) const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<nlohmann::json> out;
    for (const auto& [id, record] : records_) {
        (void)id;
        uint64_t r = 0;
        if (record.is_object() && record.contains("rev") && record["rev"].is_number_unsigned()) {
            r = record["rev"].get<uint64_t>();
        }
        if ((includeZero && r == 0) || r > sinceRev) {
            out.push_back(record);
        }
    }
    return out;
}

} // namespace pc
