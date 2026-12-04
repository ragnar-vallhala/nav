#include "nav/core/entry_lock.hpp"

#include "nav/core/cache.hpp"
#include "nav/core/ui.hpp"

#include <atomic>
#include <condition_variable>
#include <fstream>
#include <functional>
#include <mutex>
#include <set>
#include <system_error>
#include <thread>
#include <vector>

#ifdef _WIN32
#include <process.h>
#else
#include <unistd.h>
#endif

namespace fs = std::filesystem;

namespace nav::core {

namespace {

std::atomic<long long> g_stale_ms{60000};
std::atomic<long long> g_beat_ms{5000};
std::atomic<long long> g_wait_ms{300000};

// pid + a unique suffix: names a holder, and tells it apart from an earlier
// holder in the same process.
std::string new_token() {
    static std::atomic<unsigned> counter{0};
    const auto ns = std::chrono::steady_clock::now().time_since_epoch().count();
#ifdef _WIN32
    const auto pid = ::_getpid();
#else
    const auto pid = ::getpid();
#endif
    return std::to_string(pid) + "-" + std::to_string(ns) + "-" + std::to_string(counter++);
}

std::string read_first_line(const fs::path& p) {
    std::ifstream in(p);
    std::string line;
    std::getline(in, line);
    return line;
}

bool older_than_stale(const fs::path& p) {
    std::error_code ec;
    const auto mtime = fs::last_write_time(p, ec);
    if (ec) return false;
    return fs::file_time_type::clock::now() - mtime > std::chrono::milliseconds(g_stale_ms.load());
}

// A lock's liveness is the mtime of its owner file, not of the directory:
// std::filesystem cannot set a directory's time on Windows (MinGW), so the
// heartbeat could never refresh it. A lock without an owner file (an older
// nav's) is judged by the directory.
bool lock_is_stale(const fs::path& lock) {
    std::error_code ec;
    if (!fs::exists(lock / "owner", ec)) return older_than_stale(lock);
    return older_than_stale(lock / "owner");
}

void touch(const fs::path& p) {
    std::error_code ec;
    fs::last_write_time(p, fs::file_time_type::clock::now(), ec);
}

// Runs `tick` every `heartbeat` until destroyed; the destructor stops and joins
// the thread, so nothing outlives its owner.
class Heartbeat {
public:
    explicit Heartbeat(std::function<void()> tick) : tick_(std::move(tick)), th_([this] { run(); }) {}
    ~Heartbeat() {
        {
            std::lock_guard<std::mutex> g(m_);
            stop_ = true;
        }
        cv_.notify_all();
        th_.join();
    }
    Heartbeat(const Heartbeat&) = delete;
    Heartbeat& operator=(const Heartbeat&) = delete;

private:
    void run() {
        // Wake in short slices and compare against the current interval, so a
        // changed interval takes effect at once and stopping never waits long.
        std::unique_lock<std::mutex> g(m_);
        auto last = std::chrono::steady_clock::now();
        while (!stop_) {
            if (cv_.wait_for(g, std::chrono::milliseconds(20), [this] { return stop_; })) break;
            if (std::chrono::steady_clock::now() - last < std::chrono::milliseconds(g_beat_ms.load())) continue;
            last = std::chrono::steady_clock::now();
            g.unlock();
            tick_();
            g.lock();
        }
    }
    std::function<void()> tick_;
    std::mutex m_;
    std::condition_variable cv_;
    bool stop_ = false;
    std::thread th_;  // last: started once everything above exists
};

// Break an abandoned lock directory. Rename first so that of several waiters
// only one breaks it.
void break_dir(const fs::path& p) {
    std::error_code ec;
    fs::path gone = p;
    gone += ".stale-" + new_token();
    fs::rename(p, gone, ec);
    remove_tree(gone);
}

}  // namespace

// Leases one holder (normally the whole process) holds, kept alive together and
// removed when the set is destroyed (at process exit for the process-wide set).
class Leases {
public:
    static Leases& global() {
        static Leases inst;
        return inst;
    }
    // The set of the calling thread: the process-wide one unless a test made
    // this thread a separate holder.
    static Leases*& override_slot() {
        thread_local Leases* slot = nullptr;
        return slot;
    }
    static Leases& get() { return override_slot() ? *override_slot() : global(); }
    void remove(const fs::path& entry) {
        std::lock_guard<std::mutex> g(m_);
        held_.erase(entry.string());
        std::error_code ec;
        for (auto it = files_.begin(); it != files_.end();) {
            if (it->first == entry.string()) {
                fs::remove(it->second, ec);
                fs::remove(it->second.parent_path(), ec);  // only if now empty
                it = files_.erase(it);
            } else {
                ++it;
            }
        }
    }
    bool holds(const fs::path& entry) {
        std::lock_guard<std::mutex> g(m_);
        return held_.count(entry.string()) != 0;
    }
    bool is_mine(const std::string& token) {
        std::lock_guard<std::mutex> g(m_);
        for (const auto& [e, l] : files_)
            if (l.filename().string() == token) return true;
        return false;
    }
    void add(const fs::path& entry, const fs::path& file) {
        std::lock_guard<std::mutex> g(m_);
        held_.insert(entry.string());
        files_.emplace_back(entry.string(), file);
        if (!beat_) beat_ = std::make_unique<Heartbeat>([this] { beat(); });
    }
    ~Leases() {
        beat_.reset();  // join the heartbeat before the files go
        std::error_code ec;
        for (const auto& [e, f] : files_) {
            fs::remove(f, ec);
            fs::remove(f.parent_path(), ec);  // only if now empty
        }
    }

private:
    void beat() {
        std::lock_guard<std::mutex> g(m_);
        for (const auto& [e, f] : files_) touch(f);
    }
    std::mutex m_;
    std::set<std::string> held_;
    std::vector<std::pair<std::string, fs::path>> files_;
    std::unique_ptr<Heartbeat> beat_;
};

ScopedLeaseIdentity::ScopedLeaseIdentity() : set_(new Leases) { Leases::override_slot() = set_.get(); }
ScopedLeaseIdentity::~ScopedLeaseIdentity() { Leases::override_slot() = nullptr; }

bool holds_read_lease(const fs::path& entry) { return Leases::get().holds(entry); }
void release_read_lease(const fs::path& entry) { Leases::get().remove(entry); }

LockTiming lock_timing() {
    return {std::chrono::milliseconds(g_stale_ms.load()), std::chrono::milliseconds(g_beat_ms.load()),
            std::chrono::milliseconds(g_wait_ms.load())};
}

void set_lock_timing(const LockTiming& t) {
    g_stale_ms = t.stale.count();
    g_beat_ms = t.heartbeat.count();
    g_wait_ms = t.wait_limit.count();
}

fs::path EntryLock::lock_path(const fs::path& entry) { return fs::path(entry.string() + ".lock"); }

fs::path readers_path(const fs::path& entry) { return fs::path(entry.string() + ".readers"); }

struct EntryLock::Beat {
    explicit Beat(const fs::path& lock, const std::string& token)
        : hb([lock, token] {
              // Only while the lock is still ours: a holder whose lock was
              // broken must not keep a newer holder's lock alive.
              if (read_first_line(lock / "owner") == token) touch(lock / "owner");
          }) {}
    Heartbeat hb;
};

EntryLock::EntryLock(const fs::path& entry) : entry_(entry), path_(lock_path(entry)), token_(new_token()) {
    std::error_code ec;
    fs::create_directories(path_.parent_path(), ec);
    const auto began = std::chrono::steady_clock::now();
    bool told = false;
    for (;;) {
        if (fs::create_directory(path_, ec)) {
            std::ofstream(path_ / "owner") << token_ << "\n";
            held_ = true;
            beat_ = std::make_unique<Beat>(path_, token_);
            return;
        }
        if (ec) return;  // cannot lock here: proceed unlocked
        if (lock_is_stale(path_)) {
            break_dir(path_);
            continue;
        }
        if (!told && std::chrono::steady_clock::now() - began > std::chrono::seconds(3)) {
            told = true;
            ui::info("Waiting for another nav to finish with " + entry.string() + " (if none is running, delete " +
                     path_.string() + ").");
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
}

EntryLock::~EntryLock() {
    beat_.reset();  // stop touching before the lock goes
    if (!held_) return;
    std::error_code ec;
    if (read_first_line(path_ / "owner") == token_) remove_tree(path_);
}

bool EntryLock::has_live_foreign_readers() const {
    bool live = false;
    std::error_code ec;
    std::vector<fs::path> files;
    for (const auto& e : fs::directory_iterator(readers_path(entry_), ec)) files.push_back(e.path());
    for (const auto& f : files) {
        if (Leases::get().is_mine(f.filename().string())) continue;
        if (older_than_stale(f)) {
            fs::remove(f, ec);  // a reader that died without letting go
            continue;
        }
        live = true;
    }
    return live;
}

bool EntryLock::wait_for_readers() {
    const fs::path dir = readers_path(entry_);
    const auto began = std::chrono::steady_clock::now();
    bool told = false;
    for (;;) {
        const bool live = has_live_foreign_readers();
        if (!live) return true;
        if (std::chrono::steady_clock::now() - began > std::chrono::milliseconds(g_wait_ms.load())) {
            ui::error("Gave up waiting for a running nav build that is reading " + entry_.string() +
                      "; its read lease is still live in " + dir.string() +
                      ". Another nav may be waiting on this one; stop it, or delete that directory if none is running.");
            return false;
        }
        if (!told && std::chrono::steady_clock::now() - began > std::chrono::seconds(3)) {
            told = true;
            ui::info("Waiting for a running nav build that is reading " + entry_.string() + " (if none is running, delete " +
                     dir.string() + ").");
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
}

void acquire_read_lease(const fs::path& entry) {
    Leases& leases = Leases::get();
    if (leases.holds(entry)) return;
    const fs::path dir = readers_path(entry);
    std::error_code ec;
    fs::create_directories(dir, ec);
    if (ec) return;  // cannot lease here: proceed unprotected
    for (;;) {
        // Publish the lease first, then look for a writer. A writer takes its
        // lock first, then looks for leases: whichever side acts second sees the
        // other, so a swap never starts under a reader that missed the lock.
        const fs::path file = dir / new_token();
        { std::ofstream out(file); if (!out) return; }
        const fs::path lock = EntryLock::lock_path(entry);
        if (!fs::exists(lock, ec) || lock_is_stale(lock)) {
            leases.add(entry, file);
            return;
        }
        fs::remove(file, ec);
        // Wait for the writer to finish (or its lock to go stale). Not through
        // an EntryLock: this reader holds leases on other entries, and a writer
        // of one of those may be waiting on it, so the wait is bounded.
        const auto began = std::chrono::steady_clock::now();
        bool told = false;
        while (fs::exists(lock, ec) && !lock_is_stale(lock)) {
            const auto waited = std::chrono::steady_clock::now() - began;
            if (waited > std::chrono::milliseconds(g_wait_ms.load())) {
                ui::warning("Gave up waiting for a refresh of " + entry.string() + " (lock " + lock.string() +
                            "); using it anyway.");
                const fs::path late = dir / new_token();
                { std::ofstream out(late); if (!out) return; }
                leases.add(entry, late);
                return;
            }
            if (!told && waited > std::chrono::seconds(3)) {
                told = true;
                ui::info("Waiting for another nav to finish with " + entry.string() + " (if none is running, delete " +
                         lock.string() + ").");
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
    }
}

}  // namespace nav::core
