#pragma once

#include "nlohmann/json.hpp"
#ifdef _WIN32
#include <windows.h>
#endif
#include <cstddef>
#include <cstdint>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <vector>

namespace pc {

// Direction records (doc/terminology.md, doc/direction-cards.md card 103-1).
//
// A direction is one registration on the queue: either one behavior tree or one `taskqueue add`
// call (<data-dir>/directions/<id>.json). Its execution state is computed from its jobs / BT and
// is never stored here.
//
// Lock order: TaskQueueManager::mutex_ -> DirectionStore::mutex_ -> TaskStore::mutex_.
// DirectionStore never calls back into TaskQueueManager.
class DirectionStore {
public:
    static constexpr size_t kTitleMaxBytes = 200;
    static constexpr size_t kReasonMaxBytes = 2000;
    static constexpr size_t kIdMaxLength = 64;
    static constexpr const char* kIdPrefix = "dir_";
    static constexpr size_t kCardNumberMaxBytes = 64;
    static constexpr size_t kCardBodyMaxBytes = 65536;
    static constexpr size_t kCardTemplateMaxBytes = 64;

    // Creates dir when needed and loads every record found there.
    void Open(const std::wstring& dir);
    // default ctor
    DirectionStore() = default;
    ~DirectionStore();
    DirectionStore(const DirectionStore&) = delete;
    DirectionStore& operator=(const DirectionStore&) = delete;

    // An explicit id must start with "dir_", be at most 64 characters and contain only ASCII
    // letters, digits, '_' and '-'.
    static bool ValidateId(const std::string& id, std::string& outError);
    // A card number must be non-empty, at most 64 characters, contain only ASCII letters,
    // digits, '-', '_' and '.', and must not start with "dir_".
    static bool ValidateCardNumber(const std::string& number, std::string& outError);
    // Fails when value is longer than maxBytes.
    static bool ValidateSize(const char* field, const std::string& value, size_t maxBytes,
                             std::string& outError);

    // The next automatic id: "dir_<N>" where N is strictly greater than any id ever created
    // in this store (persisted across deletes/purges and restarts so deleted ids are never reused).
    std::string NextId() const;

    // Stores a new record. record["id"] must be set; fails when the id already exists.
    bool Create(const nlohmann::json& record, std::string& outError);
    // Replaces an existing record and writes it to disk. Bumps Version().
    bool Save(const nlohmann::json& record, std::string& outError);
    // Deletes the record from disk and memory. Used by purge.
    bool Remove(const std::string& id, std::string& outError);

    bool Get(const std::string& id, nlohmann::json& outRecord) const;
    bool Exists(const std::string& id) const;
    // Snapshot of every record.
    std::vector<nlohmann::json> All() const;

    // Counter that changes on every write.
    int64_t Version() const;
    // Maximum rev across all loaded records (0 when none).
    uint64_t MaxRev() const;
    // Snapshot of every record with rev > sinceRev (or all records when includeZero is true).
    std::vector<nlohmann::json> SinceRev(uint64_t sinceRev, bool includeZero = false) const;

    // Re-reads the directory and applies records edited, added or deleted by another process
    // (for example when <data-dir>/directions/<id>.json is edited by hand). Files are never
    // written back. Returns true when any record changed.
    bool ReloadExternal() const;
    // Ids replaced or added since the last call, then clears the list. The caller assigns a
    // fresh rev so incremental clients (taskqueue_changes / direction_list) see the change.
    std::vector<std::string> TakeExternalChangedIds() const;
    // True when any external edit/add/delete has happened since the last call, then clears it.
    bool TakeExternalAnyChange() const;
    // Updates the in-memory rev of a record without writing its file.
    void SetInMemoryRev(const std::string& id, uint64_t rev) const;

private:
    struct FileStamp {
        uint64_t mtime = 0;
        uint64_t size = 0;
        bool valid = false;
    };

    bool ReloadExternalLocked() const;
    bool WriteRecordLocked(const nlohmann::json& record, std::string& outError);
    static bool ReadFileStamp(const std::wstring& path, FileStamp& outStamp);
    void RememberFileLocked(const std::string& id, const std::wstring& path) const;
    void ForgetFileLocked(const std::string& id) const;

    std::wstring dir_;
    mutable std::mutex mutex_;
    mutable std::map<std::string, nlohmann::json> records_;
    mutable long long maxAutoNumber_ = 0;
    mutable int64_t version_ = 0;
    mutable std::map<std::wstring, std::string> fileToId_;
    mutable std::map<std::string, std::wstring> idToFile_;
    mutable std::map<std::wstring, FileStamp> fileStamps_;
    mutable std::set<std::string> pendingExternalChangedIds_;
    mutable bool pendingExternalAnyChange_ = false;
#ifdef _WIN32
    // Directory change notification lets ReloadExternalLocked() return with zero filesystem
    // syscalls when nothing in the directory has changed.
    mutable HANDLE changeHandle_ = INVALID_HANDLE_VALUE;
    mutable bool needsInitialScan_ = false;
#else
    mutable uint64_t lastScanTickMs_ = 0;
#endif
};

} // namespace pc
