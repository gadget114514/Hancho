#pragma once

#include "nlohmann/json.hpp"
#ifdef _WIN32
#include <windows.h>
#endif
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

namespace pc {

#ifdef _WIN32
// Watches one directory and reports which "*.json" entries changed. Shared by DirectionStore
// and TaskStore.
//
// Two signals are combined because they differ in timing:
//  - a change-notification handle (FindFirstChangeNotificationW) is signaled synchronously by the
//    change itself, so a read right after a write sees it. It is the "something changed" gate;
//  - ReadDirectoryChangesW supplies the names, but its completions can arrive a little after the
//    change. Two reads stay outstanding so no event falls between a completed read and the next.
//
// The stores are used from short-lived threads, and Windows cancels the pending I/O of a thread that
// exits. So the reads complete to an I/O completion port (they then survive the exit), and the gate,
// which cannot use a port and would be signaled by the cancel, is armed on a thread of its own.
class JsonDirectoryWatch {
public:
    struct Changes {
        std::vector<std::wstring> jsonNames;  // file names (not paths) of changed *.json entries
        bool overflow = false;                // the change cannot be identified: the caller must rescan
    };

    JsonDirectoryWatch() = default;
    ~JsonDirectoryWatch() { Stop(); }
    JsonDirectoryWatch(const JsonDirectoryWatch&) = delete;
    JsonDirectoryWatch& operator=(const JsonDirectoryWatch&) = delete;

    // Starts watching dir. Returns false when it cannot; Collect() then reports overflow every time.
    bool Start(const std::wstring& dir);
    void Stop();
    // Reports the changes since the last call. Re-arms the gate, and waits briefly for
    // notifications of a change that was signaled but has not been delivered yet.
    void Collect(Changes& out);
    // Waits (bounded) until the notification of a write to fileName has been received. Called
    // after our own write. Only notifications delivered during this call count, so an older
    // write to the same name does not end the wait early. Afterwards the gate is re-armed: the
    // events of our own write are all delivered, so they must not look like an unexplained change.
    // Names of other files are kept for the next Collect().
    void AwaitWrite(const std::wstring& fileName, DWORD timeoutMs);

private:
    struct Slot {
        OVERLAPPED ov{};
        std::vector<BYTE> buffer;
        bool pending = false;
    };
    bool Issue(Slot& slot);
    // Processes one completed read if one arrives within waitMs. Returns true when one was processed.
    // When match is set, *matched becomes true if that read names it.
    bool Pump(DWORD waitMs, const std::wstring* match, bool* matched);
    // Appends a name to names_. Consecutive repeats are merged; a full list is dropped and
    // reported as overflow, so the caller rescans.
    void AddName(const std::wstring& name);
    // Opens the gate on dir and starts the thread that arms it. Returns false when it cannot.
    bool StartGate(const std::wstring& dir);
    void StopGate();
    // Clears the gate's signal and arms it again, on the gate thread. Returns when that is done.
    void ArmGate();
    // Re-arms the gate while it is signaled, so it reports only changes made after this call.
    void RearmGate();

    HANDLE dir_ = INVALID_HANDLE_VALUE;
    HANDLE port_ = nullptr;  // completion port of the reads on dir_
    HANDLE gate_ = INVALID_HANDLE_VALUE;
    std::thread gateThread_;
    HANDLE gateRequest_ = nullptr;  // auto-reset: ask the gate thread to arm, or to end
    HANDLE gateReply_ = nullptr;    // auto-reset: the gate thread has done it
    bool gateEnd_ = false;          // written before gateRequest_ is set
    Slot slots_[2];
    std::vector<std::wstring> names_;  // every name notified since the last Collect() (bounded)
    bool anyEvent_ = false;            // a notification was received since the gate was last re-armed
    bool overflow_ = false;            // notifications were lost since the last Collect()
};

// Upper bound for AwaitWrite() after our own write (the notification normally arrives in
// milliseconds). A notification still missing after this is treated as lost: the next read rescans.
// Shared by DirectionStore and TaskStore.
inline constexpr DWORD kOwnWriteAwaitMs = 100;
#endif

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
    // Shared snapshot of every record keyed by id. It is built once and reused until the next
    // write, reload or in-memory rev change, so iterating callers avoid a deep copy of every record.
    std::shared_ptr<const std::map<std::string, nlohmann::json>> AllSnapshot() const;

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
    // Test hook: how many times the directory was actually scanned (not counted when the change
    // notification showed nothing changed).
    static uint64_t DirectoryScanCountForTest();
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
    // Every change to records_ goes through this so the snapshot and version stay in step.
    void BumpVersionLocked() const;
    // Accounts for the watcher event of our own write to ownFileName, so that it is not mistaken
    // for an external change later. Any other pending change is kept for the next read.
    void DrainSelfNotificationLocked(const std::wstring& ownFileName) const;
#ifdef _WIN32
    // Collects watcher events and returns true when any of them needs a directory scan.
    bool CollectNeedsScanLocked() const;
    // True when the change to fileName is not already reflected by the stamp we hold for it.
    bool ChangeNeedsScanLocked(const std::wstring& fileName) const;
#endif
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
    mutable std::shared_ptr<const std::map<std::string, nlohmann::json>> snapshot_;
#ifdef _WIN32
    // Directory watch lets ReloadExternalLocked() return with zero filesystem syscalls when
    // nothing in the directory changed for a record we do not already hold.
    mutable JsonDirectoryWatch watch_;
    mutable bool needsScan_ = false;
#else
    mutable uint64_t lastScanTickMs_ = 0;
#endif
};

} // namespace pc
