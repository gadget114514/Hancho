#include "task_store.h"

#include "common.h"
#include "task_lineage_view.h"

#include <atomic>
#include <cctype>
#include <cwchar>
#include <exception>
#include <filesystem>
#include <fstream>

namespace pc {

namespace {

std::atomic<uint64_t> gDirectoryScanCount{0};

std::wstring RecordPathWide(const std::wstring& dir, const std::string& id) {
    return PathJoinWide(dir, Utf8ToWide(id + ".json"));
}

std::wstring LogPathWide(const std::wstring& dir, const std::string& id) {
    return PathJoinWide(dir, Utf8ToWide(id + ".log.jsonl"));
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

std::string ActiveTaskIdPrefix(const std::wstring& storeDir) {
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
    if (!cache.GetOrLoad(cfgPath, parser, cfg, cfgErr) || cfg.empty()) return TaskStore::kIdPrefix;
    return ParseIdPrefixesFromConfigJson(cfg).task;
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
    if (ParseAutoNumberWithPrefix(id, TaskStore::kIdPrefix, outN)) return true;
    if (!extraPrefix.empty() && extraPrefix != TaskStore::kIdPrefix &&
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
bool TaskStore::ChangeNeedsScanLocked(const std::wstring& fileName) const {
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

bool TaskStore::CollectNeedsScanLocked() const {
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

bool TaskStore::ReadFileStamp(const std::wstring& path, FileStamp& outStamp) {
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

void TaskStore::RememberFileLocked(const std::string& id, const std::wstring& path) const {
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

void TaskStore::ForgetFileLocked(const std::string& id) const {
    auto it = idToFile_.find(id);
    if (it == idToFile_.end()) return;
    fileToId_.erase(it->second);
    fileStamps_.erase(it->second);
    idToFile_.erase(it);
}

TaskStore::~TaskStore() = default;

void TaskStore::Open(const std::wstring& dir) {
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
    const std::string activePref = ActiveTaskIdPrefix(dir_);
    std::error_code ec;
    std::filesystem::directory_iterator it(std::filesystem::path(dir_), ec);
    if (ec) return;
    for (const auto& entry : it) {
        std::error_code entryEc;
        if (!entry.is_regular_file(entryEc)) continue;
        const std::filesystem::path p = entry.path();
        // Log files end in ".log.jsonl" and have the extension ".jsonl", so they are skipped here.
        if (p.extension() != ".json") continue;
        const std::string id = p.stem().string();
        nlohmann::json record = nlohmann::json::parse(ReadFileUtf8Wide(p.wstring()), nullptr, false);
        if (record.is_discarded() || !record.is_object()) continue;
        if (!record.contains("id") || !record["id"].is_string()) continue;
        long long n = 0;
        if (ParseAutoNumber(id, n, activePref) && n > maxAutoNumber_) maxAutoNumber_ = n;
        records_[id] = std::move(record);
        RememberFileLocked(id, p.wstring());
    }
}

bool TaskStore::ReloadExternalLocked() const {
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
        std::string stem;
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
            const std::wstring pathW = PathJoinWide(dir_, fd.cFileName);
            FileStamp stamp;
            stamp.mtime = (static_cast<uint64_t>(fd.ftLastWriteTime.dwHighDateTime) << 32) |
                          static_cast<uint64_t>(fd.ftLastWriteTime.dwLowDateTime);
            stamp.size = (static_cast<uint64_t>(fd.nFileSizeHigh) << 32) |
                         static_cast<uint64_t>(fd.nFileSizeLow);
            stamp.valid = true;
            const std::string key = std::filesystem::path(pathW).stem().string();
            files.push_back({pathW, key, stamp});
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
        // Log files end in ".jsonl", not ".json".
        if (p.extension() != ".json") continue;
        FileStamp stamp;
        const bool stampOk = ReadFileStamp(p.wstring(), stamp);
        files.push_back({p.wstring(), p.stem().string(), stampOk ? stamp : FileStamp{}});
    }
#endif

    std::string activePref;
    bool activePrefLoaded = false;
    bool anyChanged = false;
    std::set<std::string> seenIds;
    for (const auto& scanned : files) {
        const std::wstring& pathW = scanned.path;
        const std::string& key = scanned.stem;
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
        if (fileIdIt != fileToId_.end() && fileIdIt->second == key &&
            stampIt != fileStamps_.end() && stampIt->second.valid &&
            stampIt->second.mtime == stamp.mtime && stampIt->second.size == stamp.size &&
            records_.count(key) > 0) {
            seenIds.insert(key);
            continue;
        }

        nlohmann::json record = nlohmann::json::parse(ReadFileUtf8Wide(pathW), nullptr, false);
        if (record.is_discarded() || !record.is_object() ||
            !record.contains("id") || !record["id"].is_string()) {
            // A partially written or invalid file must not drop the last good record.
            // Leave the stamp alone so the next read tries again.
            if (fileIdIt != fileToId_.end() && records_.count(fileIdIt->second) > 0) {
                seenIds.insert(fileIdIt->second);
            }
            continue;
        }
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
            activePref = ActiveTaskIdPrefix(dir_);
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

void TaskStore::BumpVersionLocked() const {
    ++version_;
    snapshot_.reset();
}

void TaskStore::DrainSelfNotificationLocked(const std::wstring& ownFileName) const {
#ifdef _WIN32
    // Waits until the notification of our own write has been delivered, so it is in the pending
    // list when the next read classifies it: its stamp was remembered, so it is a no-op there.
    // Other changes stay pending and are classified by the next read; none is dropped.
    watch_.AwaitWrite(ownFileName, kOwnWriteAwaitMs);
#else
    (void)ownFileName;
#endif
}

std::shared_ptr<const std::map<std::string, nlohmann::json>> TaskStore::AllSnapshot() const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!snapshot_) snapshot_ = std::make_shared<const std::map<std::string, nlohmann::json>>(records_);
    return snapshot_;
}

uint64_t TaskStore::DirectoryScanCountForTest() {
    return gDirectoryScanCount.load();
}

bool TaskStore::ReloadExternal() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return ReloadExternalLocked();
}

std::vector<std::string> TaskStore::TakeExternalChangedIds() const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<std::string> ids(pendingExternalChangedIds_.begin(), pendingExternalChangedIds_.end());
    pendingExternalChangedIds_.clear();
    return ids;
}

bool TaskStore::TakeExternalAnyChange() const {
    std::lock_guard<std::mutex> lock(mutex_);
    const bool any = pendingExternalAnyChange_;
    pendingExternalAnyChange_ = false;
    return any;
}

void TaskStore::SetInMemoryRev(const std::string& id, uint64_t rev) const {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = records_.find(id);
    if (it == records_.end() || !it->second.is_object()) return;
    it->second["rev"] = rev;
    snapshot_.reset();
}

std::string TaskStore::ActiveIdPrefix(const std::wstring& storeDir) {
    return ActiveTaskIdPrefix(storeDir);
}

bool TaskStore::ValidateId(const std::string& id, std::string& outError) {
    outError.clear();
    if (id.empty()) {
        outError = "task id is required";
        return false;
    }
    if (id.size() > kIdMaxLength) {
        outError = "task id must be at most 64 characters";
        return false;
    }
    const std::string activePref = ActiveTaskIdPrefix(L"");
    const bool matchesDefault = (id.compare(0, std::char_traits<char>::length(kIdPrefix), kIdPrefix) == 0);
    const bool matchesActive = (!activePref.empty() && id.rfind(activePref, 0) == 0);
    if (!matchesDefault && !matchesActive) {
        outError = (activePref == kIdPrefix)
            ? "task id must start with 'task_'"
            : ("task id must start with '" + activePref + "' or 'task_'");
        return false;
    }
    for (char c : id) {
        const unsigned char u = static_cast<unsigned char>(c);
        if (!(std::isalnum(u) || c == '_' || c == '-')) {
            outError = "task id may contain only letters, digits, '_' and '-'";
            return false;
        }
    }
    return true;
}

bool TaskStore::ValidateSize(const char* field, const std::string& value, size_t maxBytes,
                             std::string& outError) {
    outError.clear();
    if (value.size() <= maxBytes) return true;
    outError = std::string(field) + " exceeds " + std::to_string(maxBytes) + " bytes";
    return false;
}

std::string TaskStore::NextId() const {
    std::lock_guard<std::mutex> lock(mutex_);
    ReloadExternalLocked();
    // maxAutoNumber_ already covers every loaded record (Open, ReloadExternalLocked, Create, Save),
    // so this is O(1) and does not scan records_.
    return ActiveTaskIdPrefix(dir_) + std::to_string(maxAutoNumber_ + 1);
}

bool TaskStore::WriteRecordLocked(const nlohmann::json& record, std::string& outError) {
    outError.clear();
    const std::string id = record.value("id", std::string());
    const std::wstring path = RecordPathWide(dir_, id);
    bool written = true;
    try {
        WriteFileAtomicWide(path, record.dump(2) + "\n");
    } catch (const std::exception& e) {
        outError = std::string("failed to write task record: ") + e.what();
        written = false;
    }
    if (written) RememberFileLocked(id, path);
    DrainSelfNotificationLocked(std::filesystem::path(path).filename().wstring());
    return written;
}

bool TaskStore::Create(const nlohmann::json& record, std::string& outError) {
    outError.clear();
    if (!record.is_object() || !record.contains("id") || !record["id"].is_string()) {
        outError = "task record needs an id";
        return false;
    }
    const std::string id = record["id"].get<std::string>();
    std::lock_guard<std::mutex> lock(mutex_);
    ReloadExternalLocked();
    if (records_.count(id) > 0) {
        outError = "task '" + id + "' already exists";
        return false;
    }
    if (!WriteRecordLocked(record, outError)) return false;
    const std::string activePref = ActiveTaskIdPrefix(dir_);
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

bool TaskStore::Save(const nlohmann::json& record, std::string& outError) {
    outError.clear();
    if (!record.is_object() || !record.contains("id") || !record["id"].is_string()) {
        outError = "task record needs an id";
        return false;
    }
    const std::string id = record["id"].get<std::string>();
    std::lock_guard<std::mutex> lock(mutex_);
    ReloadExternalLocked();
    if (records_.count(id) == 0) {
        outError = "task '" + id + "' not found";
        return false;
    }
    if (!WriteRecordLocked(record, outError)) return false;
    const std::string activePref = ActiveTaskIdPrefix(dir_);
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

bool TaskStore::Remove(const std::string& id, std::string& outError) {
    outError.clear();
    std::lock_guard<std::mutex> lock(mutex_);
    ReloadExternalLocked();
    if (records_.count(id) == 0) {
        outError = "task '" + id + "' not found";
        return false;
    }
    std::error_code ec;
    std::filesystem::remove(std::filesystem::path(RecordPathWide(dir_, id)), ec);
    std::filesystem::remove(std::filesystem::path(LogPathWide(dir_, id)), ec);
    ForgetFileLocked(id);
    DrainSelfNotificationLocked(std::filesystem::path(RecordPathWide(dir_, id)).filename().wstring());
    records_.erase(id);
    pendingExternalChangedIds_.erase(id);
    BumpVersionLocked();
    return true;
}

bool TaskStore::Get(const std::string& id, nlohmann::json& outRecord) const {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = records_.find(id);
    if (it == records_.end()) return false;
    outRecord = it->second;
    return true;
}

bool TaskStore::Exists(const std::string& id) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return records_.count(id) > 0;
}

std::vector<nlohmann::json> TaskStore::All() const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<nlohmann::json> out;
    out.reserve(records_.size());
    for (const auto& [id, record] : records_) {
        (void)id;
        out.push_back(record);
    }
    return out;
}

bool TaskStore::AppendLog(const std::string& id, const nlohmann::json& entry, std::string& outError) {
    outError.clear();
    std::lock_guard<std::mutex> lock(mutex_);
    // No ReloadExternalLocked() here: a log line never changes a record, and the notification
    // from our own append is drained below instead of triggering a directory scan.
    if (records_.count(id) == 0) {
        outError = "task '" + id + "' not found";
        return false;
    }
    struct DrainOwnWrite {
        const TaskStore* store;
        std::wstring logName;
        ~DrainOwnWrite() { store->DrainSelfNotificationLocked(logName); }
    } drainOwnWrite{this, std::filesystem::path(LogPathWide(dir_, id)).filename().wstring()};
    try {
        std::ofstream out(std::filesystem::path(LogPathWide(dir_, id)), std::ios::app | std::ios::binary);
        if (!out) {
            outError = "failed to open task log for '" + id + "'";
            return false;
        }
        out << entry.dump() << "\n";
        if (!out) {
            outError = "failed to write task log for '" + id + "'";
            return false;
        }
    } catch (const std::exception& e) {
        outError = std::string("failed to write task log: ") + e.what();
        return false;
    }
    ++version_;  // a log line does not change records_, so the snapshot stays valid
    return true;
}

std::vector<nlohmann::json> TaskStore::ReadLog(const std::string& id, size_t limit) const {
    std::vector<nlohmann::json> entries;
    std::wstring path;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        path = LogPathWide(dir_, id);
    }
    // limit > 0: read only the tail of the file, so only the last `limit` lines are parsed.
    const std::string text = (limit > 0) ? ReadFileTailLinesWide(path, limit) : ReadFileUtf8Wide(path);
    std::size_t pos = 0;
    while (pos < text.size()) {
        std::size_t end = text.find('\n', pos);
        if (end == std::string::npos) end = text.size();
        const std::string line = text.substr(pos, end - pos);
        pos = end + 1;
        if (line.empty() || line == "\r") continue;
        nlohmann::json entry = nlohmann::json::parse(line, nullptr, false);
        if (entry.is_discarded() || !entry.is_object()) continue;
        entries.push_back(std::move(entry));
    }
    if (limit > 0 && entries.size() > limit) {
        entries.erase(entries.begin(), entries.end() - static_cast<std::ptrdiff_t>(limit));
    }
    return entries;
}

int64_t TaskStore::Version() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return version_;
}

uint64_t TaskStore::MaxRev() const {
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

std::vector<nlohmann::json> TaskStore::SinceRev(uint64_t sinceRev, bool includeZero) const {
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
