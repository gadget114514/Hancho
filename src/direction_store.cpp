#include "direction_store.h"

#include "common.h"
#include "task_lineage_view.h"

#include <cctype>
#include <exception>
#include <filesystem>

namespace pc {

namespace {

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
    const std::string raw = ReadFileUtf8Wide(cfgPath);
    if (raw.empty()) return DirectionStore::kIdPrefix;
    const nlohmann::json cfg = nlohmann::json::parse(raw, nullptr, false);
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

DirectionStore::~DirectionStore() {
#ifdef _WIN32
    if (changeHandle_ != INVALID_HANDLE_VALUE) {
        FindCloseChangeNotification(changeHandle_);
        changeHandle_ = INVALID_HANDLE_VALUE;
    }
#endif
}

void DirectionStore::Open(const std::wstring& dir) {
    std::lock_guard<std::mutex> lock(mutex_);
#ifdef _WIN32
    if (changeHandle_ != INVALID_HANDLE_VALUE) {
        FindCloseChangeNotification(changeHandle_);
        changeHandle_ = INVALID_HANDLE_VALUE;
    }
#endif
    dir_ = dir;
    records_.clear();
    fileToId_.clear();
    idToFile_.clear();
    fileStamps_.clear();
    pendingExternalChangedIds_.clear();
    pendingExternalAnyChange_ = false;
    EnsureDirectoryWide(dir_);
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
#ifdef _WIN32
    // Start watching after the initial scan so changes made during the scan are already loaded.
    changeHandle_ = FindFirstChangeNotificationW(
        dir_.c_str(), FALSE,
        FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_LAST_WRITE | FILE_NOTIFY_CHANGE_SIZE);
    needsInitialScan_ = false;
#endif
}

bool DirectionStore::ReloadExternalLocked() const {
    if (dir_.empty()) return false;
#ifdef _WIN32
    if (changeHandle_ != INVALID_HANDLE_VALUE && !needsInitialScan_) {
        DWORD w = WaitForSingleObject(changeHandle_, 0);
        if (w == WAIT_TIMEOUT) {
            // No create/delete/rename/write in this directory: zero filesystem syscalls.
            return false;
        }
        // Drain queued notifications before scanning (changes during the scan re-arm the handle).
        while (w == WAIT_OBJECT_0) {
            if (!FindNextChangeNotification(changeHandle_)) {
                FindCloseChangeNotification(changeHandle_);
                changeHandle_ = INVALID_HANDLE_VALUE;
                break;
            }
            w = WaitForSingleObject(changeHandle_, 0);
        }
    }
    needsInitialScan_ = false;
#endif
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
                    ++version_;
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
            ++version_;
            pendingExternalChangedIds_.insert(key);
            pendingExternalAnyChange_ = true;
            anyChanged = true;
        } else if (!SameRecordContent(existing->second, record)) {
            existing->second = record;
            ++version_;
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
            ++version_;
            pendingExternalAnyChange_ = true;
            anyChanged = true;
        }
    }
    return anyChanged;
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
    const std::string prefix = ActiveDirectionIdPrefix(dir_);
    long long maxN = maxAutoNumber_;
    for (const auto& [id, record] : records_) {
        (void)record;
        long long n = 0;
        if (ParseAutoNumber(id, n, prefix) && n > maxN) maxN = n;
    }
    return prefix + std::to_string(maxN + 1);
}

bool DirectionStore::WriteRecordLocked(const nlohmann::json& record, std::string& outError) {
    outError.clear();
    const std::string id = record.value("id", std::string());
    const std::wstring path = RecordPathWide(dir_, id);
    try {
        WriteFileAtomicWide(path, record.dump(2) + "\n");
    } catch (const std::exception& e) {
        outError = std::string("failed to write direction record: ") + e.what();
        return false;
    }
    RememberFileLocked(id, path);
    return true;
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
    ++version_;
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
    ++version_;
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
    records_.erase(id);
    pendingExternalChangedIds_.erase(id);
    ++version_;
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
