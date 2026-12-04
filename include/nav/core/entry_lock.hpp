#pragma once

#include <chrono>
#include <filesystem>
#include <memory>
#include <string>

namespace nav::core {

// Locking for one shared-cache entry (see cache.hpp) between nav processes that
// share a NAV_HOME. Two parts, both plain directories and files so that they
// work the same on POSIX and on Windows:
//
//   * a writer lock, `<entry>.lock`, taken around the first clone and around a
//     refresh (the swap that replaces the entry), and
//   * read leases, one file per reading process under `<entry>.readers/`, held
//     for the life of a process that resolved the entry's path, so a refresh
//     never swaps the tree out from under a build that is reading it.
//
// Both are kept alive by a heartbeat (their mtime is touched every few
// seconds) and are treated as abandoned, and broken, once the mtime is older
// than the stale age: a killed nav never blocks a refresh for long.
struct LockTiming {
    std::chrono::milliseconds stale{std::chrono::seconds(60)};
    std::chrono::milliseconds heartbeat{std::chrono::seconds(5)};
};
LockTiming lock_timing();
void set_lock_timing(const LockTiming& t);  // tests shorten it

// Exclusive lock on an entry; waits for the holder. If the lock directory
// cannot be created at all (read-only cache, odd filesystem) the object is not
// `held()` and the caller goes on unlocked.
class EntryLock {
public:
    explicit EntryLock(const std::filesystem::path& entry);
    ~EntryLock();  // removes the lock only if it is still this holder's
    EntryLock(const EntryLock&) = delete;
    EntryLock& operator=(const EntryLock&) = delete;

    bool held() const { return held_; }
    // Block (still holding the lock, so no new reader gets in) until no other
    // process holds a live read lease on the entry. Leases of this process are
    // ignored: it is the one refreshing.
    void wait_for_readers();

    static std::filesystem::path lock_path(const std::filesystem::path& entry);

private:
    struct Beat;
    std::filesystem::path entry_, path_;
    std::string token_;
    bool held_ = false;
    std::unique_ptr<Beat> beat_;
};

// Take a read lease on `entry` for the rest of this process (released when the
// process exits). Waits while a writer holds the entry. Returns at once if this
// process already holds one, so a build that asks for the same entry twice
// never waits on a refresh that is itself waiting for it.
void acquire_read_lease(const std::filesystem::path& entry);
// Directory holding the lease files of `entry` (exposed for tests).
std::filesystem::path readers_path(const std::filesystem::path& entry);

}  // namespace nav::core
