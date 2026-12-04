// The shared git cache under concurrent nav processes: refresh and first clone
// of one entry must not race. Real git against a local repository, no network.
#include "nav/core/cache.hpp"
#include "nav/core/entry_lock.hpp"
#include "nav/core/execution_context.hpp"
#include "nav/core/navhal.hpp"

#include "test_env.hpp"

#include <gtest/gtest.h>

#include <atomic>
#include <functional>
#include <future>
#include <chrono>
#include <memory>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>
#include <vector>
#include <unistd.h>

namespace fs = std::filesystem;
using nav::core::HostExecutionContext;

namespace {

class CacheLock : public ::testing::Test {
protected:
    void SetUp() override {
        root_ = fs::temp_directory_path() / ("nav_cachelock_" + std::to_string(::getpid()) + "_" +
                                             std::to_string(counter_++));
        fs::create_directories(root_ / "home");
        set_env("NAV_HOME", (root_ / "home").string());
        repo_ = root_ / "lib";
        fs::create_directories(repo_);
        git({"init", "-q", "-b", "main"});
        std::ofstream(repo_ / "nav.toml") << "[project]\nname = \"lib\"\ntype = \"library\"\n";
        commit("one");
        url_ = "file://" + repo_.generic_string();
    }
    void TearDown() override {
        unset_env("NAV_HOME");
        std::error_code ec;
        nav::core::remove_tree(root_);  // a git clone in it has read-only pack files
    }

    void git(std::vector<std::string> args) {
        std::vector<std::string> cmd = {"git", "-C", repo_.string(), "-c", "user.name=t", "-c", "user.email=t@t"};
        cmd.insert(cmd.end(), args.begin(), args.end());
        HostExecutionContext ctx;
        ASSERT_EQ(ctx.execute(cmd, "", true).exit_code, 0);
    }
    void commit(const std::string& text) {
        std::ofstream(repo_ / "file.txt") << text;
        git({"add", "-A"});
        git({"commit", "-q", "-m", text});
    }

    // Every entry next to the cache directory (tmp, old and lock leftovers; not the lease directory).
    std::vector<std::string> siblings() const {
        std::vector<std::string> out;
        const fs::path parent = nav::core::git_cache_dir(url_, "main").parent_path();
        std::error_code ec;
        for (const auto& e : fs::directory_iterator(parent, ec)) {
            const std::string n = e.path().filename().string();
            // `.readers` holds this process's own read lease for as long as it lives.
            if (n.size() > 8 && n.compare(n.size() - 8, 8, ".readers") == 0) continue;
            out.push_back(n);
        }
        return out;
    }

    fs::path root_, repo_;
    std::string url_;
    static inline std::atomic<int> counter_{0};
};

}  // namespace

TEST_F(CacheLock, ConcurrentRefreshesEndWithOneValidEntry) {
    HostExecutionContext seed;
    ASSERT_FALSE(nav::core::ensure_git_cached(seed, url_, "main").empty());
    std::atomic<int> failures{0};
    auto worker = [&] {
        HostExecutionContext ctx;
        for (int i = 0; i < 4; ++i)
            if (nav::core::refresh_git_cache(ctx, url_, "main").empty()) ++failures;
    };
    std::thread a(worker), b(worker);
    a.join();
    b.join();
    EXPECT_EQ(failures.load(), 0);
    const fs::path dir = nav::core::git_cache_dir(url_, "main");
    EXPECT_TRUE(nav::core::is_installed(dir));
    EXPECT_EQ(siblings(), std::vector<std::string>{dir.filename().string()});
}

TEST_F(CacheLock, EnsureDuringRefreshNeverReturnsEmpty) {
    HostExecutionContext seed;
    ASSERT_FALSE(nav::core::ensure_git_cached(seed, url_, "main").empty());
    std::atomic<bool> done{false};
    std::thread refresher([&] {
        HostExecutionContext ctx;
        for (int i = 0; i < 6; ++i) nav::core::refresh_git_cache(ctx, url_, "main");
        done = true;
    });
    int empty = 0, calls = 0;
    HostExecutionContext ctx;
    const fs::path dir = nav::core::git_cache_dir(url_, "main");
    while (!done) {
        const fs::path p = nav::core::ensure_git_cached(ctx, url_, "main");
        ++calls;
        if (p != dir) ++empty;  // empty, or a path other than the entry
    }
    refresher.join();
    EXPECT_EQ(empty, 0) << "of " << calls;
    EXPECT_EQ(siblings().size(), 1u);
}

TEST_F(CacheLock, EnsureInTheMiddleOfASwapWaitsInsteadOfCloningItsOwn) {
    // Mid-swap: the lock is held and the entry has been moved aside. A reader
    // must wait for it and use the entry that comes back, not clone another.
    HostExecutionContext ctx;
    const fs::path dir = nav::core::git_cache_dir(url_, "main");
    ASSERT_FALSE(nav::core::ensure_git_cached(ctx, url_, "main").empty());
    std::ofstream(dir / "sentinel") << "x";
    const fs::path lock = dir.string() + ".lock";
    const fs::path aside = dir.string() + ".old-1-1";
    fs::create_directories(lock);
    fs::rename(dir, aside);
    std::thread swapper([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        std::error_code ec;
        fs::rename(aside, dir, ec);
        fs::remove(lock, ec);
    });
    const fs::path got = nav::core::ensure_git_cached(ctx, url_, "main");
    swapper.join();
    EXPECT_EQ(got, dir);
    EXPECT_TRUE(fs::exists(dir / "sentinel"));  // the swapped-in entry, not a fresh clone
}

TEST_F(CacheLock, SingleProcessPathIsUnchanged) {
    HostExecutionContext ctx;
    const fs::path dir = nav::core::git_cache_dir(url_, "main");
    const fs::path first = nav::core::ensure_git_cached(ctx, url_, "main");
    EXPECT_EQ(first, dir);
    EXPECT_TRUE(nav::core::is_installed(dir));
    // Cached: no clone, so a marker dropped into the entry survives.
    std::ofstream(dir / "sentinel") << "x";
    EXPECT_EQ(nav::core::ensure_git_cached(ctx, url_, "main"), dir);
    EXPECT_TRUE(fs::exists(dir / "sentinel"));
    // An unconditional refresh re-clones and returns the commit now cached.
    commit("two");
    const std::string head = nav::core::refresh_git_cache(ctx, url_, "main");
    EXPECT_EQ(head.size(), 40u);
    EXPECT_EQ(head, nav::core::git_head_commit(ctx, dir));
    EXPECT_FALSE(fs::exists(dir / "sentinel"));
    EXPECT_EQ(siblings(), std::vector<std::string>{dir.filename().string()});
}

TEST_F(CacheLock, RefreshReusesAnEntryAlreadyAtTheWantedCommit) {
    HostExecutionContext ctx;
    const fs::path dir = nav::core::git_cache_dir(url_, "main");
    ASSERT_FALSE(nav::core::ensure_git_cached(ctx, url_, "main").empty());
    const std::string head = nav::core::git_head_commit(ctx, dir);
    std::ofstream(dir / "sentinel") << "x";
    commit("two");  // upstream moved on, but the entry already holds what the caller wants
    EXPECT_EQ(nav::core::refresh_git_cache(ctx, url_, "main", head), head);
    EXPECT_TRUE(fs::exists(dir / "sentinel"));  // not re-cloned
    // A commit the entry does not hold is fetched.
    const std::string want(40, 'f');
    const std::string now = nav::core::refresh_git_cache(ctx, url_, "main", want);
    EXPECT_NE(now, head);
    EXPECT_FALSE(fs::exists(dir / "sentinel"));
}

TEST_F(CacheLock, WaitsForALiveLockAndBreaksAStaleOne) {
    HostExecutionContext ctx;
    const fs::path dir = nav::core::git_cache_dir(url_, "main");
    const fs::path lock = dir.string() + ".lock";
    fs::create_directories(lock);

    // A fresh lock is respected: ensure waits until its holder lets go.
    std::thread holder([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(400));
        std::error_code ec;
        fs::remove(lock, ec);
    });
    const auto t0 = std::chrono::steady_clock::now();
    EXPECT_FALSE(nav::core::ensure_git_cached(ctx, url_, "main").empty());
    EXPECT_GE(std::chrono::steady_clock::now() - t0, std::chrono::milliseconds(350));
    holder.join();
    EXPECT_FALSE(fs::exists(lock));

    // A lock left by a killed nav is older than the stale limit and is broken.
    nav::core::remove_tree(dir);
    fs::create_directories(lock);
    std::ofstream(lock / "owner") << "x";
    // The owner file carries the time; setting a directory's time fails on Windows.
    fs::last_write_time(lock / "owner", fs::file_time_type::clock::now() - std::chrono::minutes(11));
    EXPECT_FALSE(nav::core::ensure_git_cached(ctx, url_, "main").empty());
    EXPECT_TRUE(nav::core::is_installed(dir));
    EXPECT_EQ(siblings(), std::vector<std::string>{dir.filename().string()});
}

// Staleness is read from <lock>/owner, not from the directory's own mtime.
TEST_F(CacheLock, StalenessComesFromTheOwnerFileNotTheDirectory) {
    HostExecutionContext ctx;
    const fs::path dir = nav::core::git_cache_dir(url_, "main");
    const fs::path lock = dir.string() + ".lock";
    const auto old = fs::file_time_type::clock::now() - std::chrono::minutes(11);

    // Old owner file, fresh directory: stale, broken at once.
    fs::create_directories(lock);
    std::ofstream(lock / "owner") << "x";
    fs::last_write_time(lock / "owner", old);
    const auto t0 = std::chrono::steady_clock::now();
    EXPECT_FALSE(nav::core::ensure_git_cached(ctx, url_, "main").empty());
    EXPECT_LT(std::chrono::steady_clock::now() - t0, std::chrono::seconds(5));
    EXPECT_FALSE(fs::exists(lock));
    nav::core::remove_tree(dir);

    // Fresh owner file, old directory: live, so ensure waits for the holder.
    fs::create_directories(lock);
    std::ofstream(lock / "owner") << "x";
    std::error_code ec;
    fs::last_write_time(lock, old, ec);
    if (ec) GTEST_SKIP() << "cannot set a directory's time here";
    std::thread holder([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(400));
        nav::core::remove_tree(lock);
    });
    const auto t1 = std::chrono::steady_clock::now();
    EXPECT_FALSE(nav::core::ensure_git_cached(ctx, url_, "main").empty());
    EXPECT_GE(std::chrono::steady_clock::now() - t1, std::chrono::milliseconds(350));
    holder.join();
}

TEST_F(CacheLock, LeftoversOfAKilledRunAreSweptOnTheNextRefresh) {
    HostExecutionContext ctx;
    const fs::path dir = nav::core::git_cache_dir(url_, "main");
    ASSERT_FALSE(nav::core::ensure_git_cached(ctx, url_, "main").empty());
    fs::create_directories(dir.string() + ".tmp-1-2");
    fs::create_directories(dir.string() + ".old-1-2");
    EXPECT_FALSE(nav::core::refresh_git_cache(ctx, url_, "main").empty());
    EXPECT_EQ(siblings(), std::vector<std::string>{dir.filename().string()});
}

// --- read leases, heartbeat and owner token -----------------------------------

namespace {

// Short timings for the duration of a test; restored afterwards.
struct ShortTiming {
    nav::core::LockTiming saved = nav::core::lock_timing();
    ShortTiming(int stale_ms, int beat_ms, int wait_limit_ms = 300000) {
        nav::core::set_lock_timing({std::chrono::milliseconds(stale_ms), std::chrono::milliseconds(beat_ms),
                                    std::chrono::milliseconds(wait_limit_ms)});
    }
    ~ShortTiming() { nav::core::set_lock_timing(saved); }
};

// Timings for the heartbeat tests. On Windows (MinGW) a file time that was set
// and read back is truncated to whole seconds, so a file touched just now can
// read up to a second old: stale ages and slack there are in seconds. Elsewhere
// they stay small so the tests run fast.
#ifdef _WIN32
constexpr int kStaleMs = 3000;  // assumed: >> 1 s truncation + one beat
constexpr int kBeatMs = 300;
constexpr int kHoldMs = 4500;   // a lock held well past the stale age
constexpr int kSlackMs = 500;   // allowed shortfall when measuring a wait
constexpr int kLeaseSleepMs = 4000;
#else
constexpr int kStaleMs = 300;
constexpr int kBeatMs = 50;
constexpr int kHoldMs = 1200;
constexpr int kSlackMs = 100;
constexpr int kLeaseSleepMs = 700;
#endif

void sleep_ms(int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }

// A lease or lock as another nav process would have left it: written by this
// test under a name the library does not know as its own.
fs::path foreign_lease(const fs::path& entry, const std::string& name = "99999-1-1") {
    const fs::path dir = nav::core::readers_path(entry);
    fs::create_directories(dir);
    std::ofstream(dir / name) << "";
    return dir / name;
}

}  // namespace

TEST_F(CacheLock, RefreshWaitsForALiveReaderAndProceedsAfterItEnds) {
    HostExecutionContext ctx;
    const fs::path dir = nav::core::git_cache_dir(url_, "main");
    ASSERT_FALSE(nav::core::ensure_git_cached(ctx, url_, "main").empty());
    std::ofstream(dir / "sentinel") << "x";
    const fs::path lease = foreign_lease(dir);
    std::atomic<bool> untouched_while_reading{false};
    std::thread reader([&] {
        sleep_ms(400);
        untouched_while_reading = fs::exists(dir / "sentinel");  // not swapped yet
        std::error_code ec;
        fs::remove(lease, ec);
    });
    const auto t0 = std::chrono::steady_clock::now();
    EXPECT_FALSE(nav::core::refresh_git_cache(ctx, url_, "main").empty());
    const auto took = std::chrono::steady_clock::now() - t0;
    reader.join();
    EXPECT_GE(took, std::chrono::milliseconds(350));
    EXPECT_TRUE(untouched_while_reading.load());
    EXPECT_FALSE(fs::exists(dir / "sentinel"));  // swapped once the reader was gone
}

TEST_F(CacheLock, ADeadReaderDoesNotBlockARefreshForever) {
    ShortTiming t(kStaleMs, kBeatMs);
    HostExecutionContext ctx;
    const fs::path dir = nav::core::git_cache_dir(url_, "main");
    ASSERT_FALSE(nav::core::ensure_git_cached(ctx, url_, "main").empty());
    const fs::path lease = foreign_lease(dir);  // never touched again: its reader was killed
    EXPECT_FALSE(nav::core::refresh_git_cache(ctx, url_, "main").empty());
    EXPECT_FALSE(fs::exists(lease));
}

TEST_F(CacheLock, ARefreshIgnoresThisProcessesOwnLease) {
    // The resolver asks for an entry and may then refresh it: it must not wait for itself.
    HostExecutionContext ctx;
    ASSERT_FALSE(nav::core::ensure_git_cached(ctx, url_, "main").empty());
    const auto t0 = std::chrono::steady_clock::now();
    EXPECT_FALSE(nav::core::refresh_git_cache(ctx, url_, "main").empty());
    EXPECT_LT(std::chrono::steady_clock::now() - t0, std::chrono::seconds(20));
}

TEST_F(CacheLock, AReaderWaitsForALiveWriterOnAnInstalledEntry) {
    HostExecutionContext ctx;
    const fs::path dir = nav::core::git_cache_dir(url_, "main");
    ASSERT_FALSE(nav::core::ensure_git_cached(ctx, url_, "main").empty());
    // Another process's refresh is under way; this one has not leased the entry yet
    // (a fresh process): simulate with a writer lock and a path nobody leased.
    const fs::path other = nav::core::git_cache_dir(url_, "other");
    fs::create_directories(other);
    std::ofstream(nav::core::install_marker(other)) << "ok\n";
    const fs::path lock = nav::core::EntryLock::lock_path(other);
    fs::create_directories(lock);
    std::ofstream(lock / "owner") << "99999-1-1\n";
    std::thread writer([&] {
        sleep_ms(400);
        std::error_code ec;
        nav::core::remove_tree(lock);
    });
    const auto t0 = std::chrono::steady_clock::now();
    nav::core::acquire_read_lease(other);
    EXPECT_GE(std::chrono::steady_clock::now() - t0, std::chrono::milliseconds(350));
    writer.join();
    EXPECT_FALSE(fs::exists(lock));
}

TEST_F(CacheLock, HeartbeatKeepsALockAliveWellPastTheStaleAge) {
    ShortTiming t(kStaleMs, kBeatMs);
    const fs::path entry = root_ / "home" / "entry";
    auto a = std::make_unique<nav::core::EntryLock>(entry);
    ASSERT_TRUE(a->held());
    std::chrono::steady_clock::duration waited{};
    std::thread other([&] {
        const auto t0 = std::chrono::steady_clock::now();
        nav::core::EntryLock b(entry);  // blocks for as long as a is alive
        waited = std::chrono::steady_clock::now() - t0;
    });
    sleep_ms(kHoldMs);  // well past the stale age
    a.reset();
    other.join();
    EXPECT_GE(waited, std::chrono::milliseconds(kHoldMs - kSlackMs));
    EXPECT_FALSE(fs::exists(nav::core::EntryLock::lock_path(entry)));
}

TEST_F(CacheLock, ABrokenLocksOldHolderLeavesTheNewHoldersLockAlone) {
    ShortTiming t(kStaleMs, kBeatMs);
    const fs::path entry = root_ / "home" / "entry";
    const fs::path lock = nav::core::EntryLock::lock_path(entry);
    auto old_holder = std::make_unique<nav::core::EntryLock>(entry);
    ASSERT_TRUE(old_holder->held());
    // Its lock is broken and another process takes the entry.
    nav::core::remove_tree(lock);
    fs::create_directories(lock);
    std::ofstream(lock / "owner") << "99999-1-1\n";
    fs::last_write_time(lock / "owner", fs::file_time_type::clock::now() - std::chrono::hours(1));
    sleep_ms(kBeatMs * 5);  // several heartbeats of the old holder
    // Untouched means still about an hour old; compared as an age, not for equal
    // times, since a read-back time may be truncated.
    EXPECT_GT(fs::file_time_type::clock::now() - fs::last_write_time(lock / "owner"), std::chrono::minutes(30))
        << "the old holder kept someone else's lock alive";
    old_holder.reset();
    ASSERT_TRUE(fs::exists(lock)) << "the old holder removed someone else's lock";
    std::ifstream in(lock / "owner");
    std::string owner;
    in >> owner;
    EXPECT_EQ(owner, "99999-1-1");
}

TEST_F(CacheLock, TheHeartbeatThreadEndsWithItsLock) {
    ShortTiming t(kStaleMs, kBeatMs);
    const fs::path entry = root_ / "home" / "entry";
    const fs::path lock = nav::core::EntryLock::lock_path(entry);
    for (int i = 0; i < 50; ++i) {  // would pile up threads if any outlived its lock
        nav::core::EntryLock l(entry);
        ASSERT_TRUE(l.held());
    }
    EXPECT_FALSE(fs::exists(lock));
}

TEST_F(CacheLock, ALiveReadersLeaseIsKeptFreshByTheHeartbeat) {
    ShortTiming t(kStaleMs, kBeatMs);
    HostExecutionContext ctx;
    const fs::path dir = nav::core::git_cache_dir(url_, "main");
    ASSERT_FALSE(nav::core::ensure_git_cached(ctx, url_, "main").empty());
    sleep_ms(kLeaseSleepMs);  // well past the stale age
    std::vector<fs::path> leases;
    for (const auto& e : fs::directory_iterator(nav::core::readers_path(dir))) leases.push_back(e.path());
    ASSERT_EQ(leases.size(), 1u);
    // Without the heartbeat it would be older than the sleep, past the stale age.
    EXPECT_LT(fs::file_time_type::clock::now() - fs::last_write_time(leases[0]), std::chrono::milliseconds(kStaleMs));
}

// --- remove_tree ---------------------------------------------------------------

namespace {

// A tree like a git clone's pack directory: a read-only file in a directory
// that is not writable. Plain remove_all cannot unlink the file there.
void make_readonly_tree(const fs::path& root) {
    fs::create_directories(root / "objects" / "pack");
    std::ofstream(root / "objects" / "pack" / "x.pack") << "data";
    std::ofstream(root / "top.txt") << "data";
    fs::permissions(root / "objects" / "pack" / "x.pack", fs::perms::owner_read, fs::perm_options::replace);
    fs::permissions(root / "top.txt", fs::perms::owner_read, fs::perm_options::replace);
    fs::permissions(root / "objects" / "pack", fs::perms::owner_read | fs::perms::owner_exec,
                    fs::perm_options::replace);
    fs::permissions(root / "objects", fs::perms::owner_read | fs::perms::owner_exec, fs::perm_options::replace);
}

}  // namespace

TEST(RemoveTree, DeletesATreeThatPlainRemoveAllCannot) {
    if (is_root()) GTEST_SKIP() << "root ignores permission bits";
    const fs::path base = fs::temp_directory_path() / ("nav_rmtree_" + std::to_string(::getpid()));
    nav::core::remove_tree(base);
    fs::create_directories(base);
    make_readonly_tree(base / "plain");
    make_readonly_tree(base / "helper");

    std::error_code ec;
    fs::remove_all(base / "plain", ec);
    EXPECT_TRUE(ec) << "setup does not reproduce the failure remove_all has on read-only pack files";
    EXPECT_TRUE(fs::exists(base / "plain"));

    nav::core::remove_tree(base / "helper");
    EXPECT_FALSE(fs::exists(base / "helper"));
    nav::core::remove_tree(base);  // and it cleans up what plain remove_all left
    EXPECT_FALSE(fs::exists(base));
}

TEST(RemoveTree, MissingPathIsFineAndSymlinksAreNotFollowed) {
    const fs::path base = fs::temp_directory_path() / ("nav_rmtree2_" + std::to_string(::getpid()));
    nav::core::remove_tree(base);
    nav::core::remove_tree(base / "absent");  // no throw
    fs::create_directories(base / "outside");
    fs::create_directories(base / "tree");
    std::ofstream(base / "outside" / "keep.txt") << "keep";
    std::error_code ec;
    fs::create_directory_symlink(base / "outside", base / "tree" / "link", ec);
    if (ec) GTEST_SKIP() << "no symlinks here";
    fs::permissions(base / "outside", fs::perms::owner_read | fs::perms::owner_exec, fs::perm_options::replace);
    nav::core::remove_tree(base / "tree");
    EXPECT_FALSE(fs::exists(base / "tree"));
    EXPECT_TRUE(fs::exists(base / "outside" / "keep.txt"));  // the link's target survives
    fs::permissions(base / "outside", fs::perms::owner_all, fs::perm_options::add);
    nav::core::remove_tree(base);
}

// --- refreshes that wait on each other -----------------------------------------

// Two nav builds on one NAV_HOME: each took a lease on the entry (ensure), then
// each finds the entry behind the pin and refreshes it. A thread with its own
// ScopedLeaseIdentity stands in for the second process. Both heartbeats stay
// alive, so neither lease ever goes stale: only dropping the lease before taking
// the lock lets them through.
TEST_F(CacheLock, TwoBuildsThatBothHoldALeaseAndRefreshDoNotDeadlock) {
    HostExecutionContext ctx;
    const fs::path dir = nav::core::git_cache_dir(url_, "main");
    ASSERT_FALSE(nav::core::ensure_git_cached(ctx, url_, "main").empty());  // A's lease
    std::atomic<bool> b_ready{false};
    std::promise<void> b_done;
    std::thread b([&] {
        nav::core::ScopedLeaseIdentity other;
        EXPECT_FALSE(nav::core::ensure_git_cached(ctx, url_, "main").empty());  // B's lease
        b_ready = true;
        EXPECT_FALSE(nav::core::refresh_git_cache(ctx, url_, "main").empty());
        EXPECT_TRUE(nav::core::holds_read_lease(dir));  // reads on afterwards
        b_done.set_value();
    });
    auto b_finished = b_done.get_future();
    while (!b_ready) sleep_ms(5);
    auto a_finished = std::async(std::launch::async, [&] { return !nav::core::refresh_git_cache(ctx, url_, "main").empty(); });
    if (b_finished.wait_for(std::chrono::seconds(45)) != std::future_status::ready ||
        a_finished.wait_for(std::chrono::seconds(45)) != std::future_status::ready) {
        ADD_FAILURE() << "deadlock: two refreshes each wait on the other's read lease";
        std::fflush(nullptr);
        std::_Exit(3);  // the threads are stuck for good; do not hang the run
    }
    b.join();
    EXPECT_TRUE(a_finished.get());
    EXPECT_TRUE(nav::core::holds_read_lease(dir));
    EXPECT_FALSE(fs::exists(nav::core::EntryLock::lock_path(dir)));
    // One lease file per holder; A's was dropped and taken again, not duplicated.
    std::size_t n = 0;
    for ([[maybe_unused]] const auto& e : fs::directory_iterator(nav::core::readers_path(dir))) ++n;
    EXPECT_LE(n, 1u);  // B's identity is gone with its thread; A's is the one left
}

// A live lease that never ends (here: kept fresh by the test) must not hold a
// refresh forever: it fails after the wait limit, leaves no lock, swaps nothing.
TEST_F(CacheLock, ARefreshGivesUpOnALeaseThatStaysLive) {
    ShortTiming t(60000, 50, 600);
    HostExecutionContext ctx;
    const fs::path dir = nav::core::git_cache_dir(url_, "main");
    ASSERT_FALSE(nav::core::ensure_git_cached(ctx, url_, "main").empty());
    std::ofstream(dir / "sentinel") << "x";
    const fs::path lease = foreign_lease(dir);
    std::atomic<bool> stop{false};
    std::thread keeper([&] {
        while (!stop) {
            std::error_code ec;
            fs::last_write_time(lease, fs::file_time_type::clock::now(), ec);
            sleep_ms(50);
        }
    });
    const auto t0 = std::chrono::steady_clock::now();
    const std::string got = nav::core::refresh_git_cache(ctx, url_, "main");
    const auto took = std::chrono::steady_clock::now() - t0;
    stop = true;
    keeper.join();
    EXPECT_TRUE(got.empty());
    EXPECT_GE(took, std::chrono::milliseconds(550));
    EXPECT_LT(took, std::chrono::seconds(10));
    EXPECT_FALSE(fs::exists(nav::core::EntryLock::lock_path(dir)));  // lock released
    EXPECT_TRUE(fs::exists(dir / "sentinel"));                       // entry untouched
    EXPECT_TRUE(fs::exists(lease));
    EXPECT_TRUE(nav::core::holds_read_lease(dir));  // our own lease is back
    EXPECT_EQ(siblings(), std::vector<std::string>{dir.filename().string()});
}

// An entry that already has the wanted commit needs no swap, so no waiting.
TEST_F(CacheLock, AnUpToDateEntryIsNotWaitedFor) {
    ShortTiming t(60000, 50, 300000);
    HostExecutionContext ctx;
    const fs::path dir = nav::core::git_cache_dir(url_, "main");
    const std::string head = nav::core::refresh_git_cache(ctx, url_, "main");
    ASSERT_FALSE(head.empty());
    foreign_lease(dir);  // live for the whole test: waiting for it would hang
    const auto t0 = std::chrono::steady_clock::now();
    EXPECT_EQ(nav::core::refresh_git_cache(ctx, url_, "main", head), head);
    EXPECT_LT(std::chrono::steady_clock::now() - t0, std::chrono::seconds(5));
}

// A reader waiting on a writer that never finishes (writers of several entries
// may be waiting on readers of one another) gives up after the limit.
TEST_F(CacheLock, AReaderGivesUpOnAWriterThatNeverFinishes) {
    ShortTiming t(60000, 50, 500);
    nav::core::ScopedLeaseIdentity other;  // keep the test's lease out of the process-wide set
    const fs::path entry = root_ / "home" / "entry";
    fs::create_directories(entry);
    nav::core::EntryLock writer(entry);
    ASSERT_TRUE(writer.held());
    const auto t0 = std::chrono::steady_clock::now();
    nav::core::acquire_read_lease(entry);
    const auto took = std::chrono::steady_clock::now() - t0;
    EXPECT_GE(took, std::chrono::milliseconds(450));
    EXPECT_LT(took, std::chrono::seconds(10));
    EXPECT_TRUE(nav::core::holds_read_lease(entry));
}

// --- a reader that appears during the clone ---------------------------------------

namespace {

// Runs git for real, and once the clone has finished makes `on_cloned` run, as
// a reader that gave up waiting and took its lease would.
class CloneHookContext : public nav::core::IExecutionContext {
public:
    std::function<void()> on_cloned;
    nav::core::CommandResult execute(const std::vector<std::string>& cmd, const std::string& wd, bool silent,
                                     std::chrono::milliseconds timeout) override {
        auto res = inner_.execute(cmd, wd, silent, timeout);
        if (cmd.size() > 1 && cmd[0] == "git" && cmd[1] == "clone" && on_cloned) on_cloned();
        return res;
    }

private:
    nav::core::HostExecutionContext inner_;
};

}  // namespace

TEST_F(CacheLock, ALeaseTakenDuringTheCloneStopsTheSwap) {
    ShortTiming t(kStaleMs, kBeatMs);
    CloneHookContext ctx;
    const fs::path dir = nav::core::git_cache_dir(url_, "main");
    ASSERT_FALSE(nav::core::ensure_git_cached(ctx, url_, "main").empty());
    std::ofstream(dir / "sentinel") << "x";
    fs::path lease;
    ctx.on_cloned = [&] { lease = foreign_lease(dir); };  // appears after the wait for readers returned
    EXPECT_TRUE(nav::core::refresh_git_cache(ctx, url_, "main").empty());
    EXPECT_TRUE(fs::exists(dir / "sentinel"));  // entry unchanged
    EXPECT_TRUE(nav::core::is_installed(dir));
    EXPECT_EQ(siblings(), std::vector<std::string>{dir.filename().string()});  // no .tmp-* / .old-*
    EXPECT_FALSE(fs::exists(nav::core::EntryLock::lock_path(dir)));            // lock released
    EXPECT_TRUE(fs::exists(lease));
}

TEST_F(CacheLock, WithoutALateLeaseTheSwapGoesAhead) {
    ShortTiming t(kStaleMs, kBeatMs);
    CloneHookContext ctx;
    const fs::path dir = nav::core::git_cache_dir(url_, "main");
    ASSERT_FALSE(nav::core::ensure_git_cached(ctx, url_, "main").empty());
    std::ofstream(dir / "sentinel") << "x";
    bool cloned = false;
    ctx.on_cloned = [&] { cloned = true; };
    EXPECT_FALSE(nav::core::refresh_git_cache(ctx, url_, "main").empty());
    EXPECT_TRUE(cloned);
    EXPECT_FALSE(fs::exists(dir / "sentinel"));  // swapped
    EXPECT_EQ(siblings(), std::vector<std::string>{dir.filename().string()});
}
