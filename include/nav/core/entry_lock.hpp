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
    // How long a refresh waits for other processes' read leases, and a reader
    // for a writer's lock, before giving up. Stale-breaking handles a dead
    // holder; this handles live holders that wait on each other (a cycle across
    // several entries), which no heartbeat can resolve.
    std::chrono::milliseconds wait_limit{std::chrono::minutes(5)};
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
    // ignored: it is the one refreshing. Returns false (after naming the entry
    // and its `.readers` directory with ui::error) when a lease is still live
    // after `wait_limit`; the caller must then not swap the entry.
    bool wait_for_readers();
    // One look, no waiting: is a live lease of another process there now? Own
    // and stale leases are ignored, as in wait_for_readers().
    bool has_live_foreign_readers() const;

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
// If the writer is still there after `wait_limit` a warning is printed and the
// lease is taken anyway (the writer's own bounded wait then fails its refresh).
void acquire_read_lease(const std::filesystem::path& entry);
// True when this process holds a lease on `entry`.
bool holds_read_lease(const std::filesystem::path& entry);
// Give up this process's lease on `entry` (no-op if none). A refresh does this
// before it takes the entry's lock, so that two processes that each hold a lease
// and each want to refresh cannot wait on one another; it takes the lease again
// when it is done.
void release_read_lease(const std::filesystem::path& entry);

// Test seam: makes the calling thread a separate lease holder (its own lease
// set, its own heartbeat), as a second nav process would be. Production code
// never creates one, so every thread of a real process shares one set.
class Leases;
class ScopedLeaseIdentity {
public:
    ScopedLeaseIdentity();
    ~ScopedLeaseIdentity();
    ScopedLeaseIdentity(const ScopedLeaseIdentity&) = delete;
    ScopedLeaseIdentity& operator=(const ScopedLeaseIdentity&) = delete;

private:
    std::unique_ptr<Leases> set_;
};
// Directory holding the lease files of `entry` (exposed for tests).
std::filesystem::path readers_path(const std::filesystem::path& entry);

}  // namespace nav::core
