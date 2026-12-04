// The shared git cache under concurrent nav processes: refresh and first clone
// of one entry must not race. Real git against a local repository, no network.
#include "nav/core/cache.hpp"
#include "nav/core/execution_context.hpp"
#include "nav/core/navhal.hpp"

#include "test_env.hpp"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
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
        fs::remove_all(root_, ec);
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

    // Every entry next to the cache directory (tmp, old and lock leftovers).
    std::vector<std::string> siblings() const {
        std::vector<std::string> out;
        const fs::path parent = nav::core::git_cache_dir(url_, "main").parent_path();
        std::error_code ec;
        for (const auto& e : fs::directory_iterator(parent, ec)) out.push_back(e.path().filename().string());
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
    fs::remove_all(dir);
    fs::create_directories(lock);
    fs::last_write_time(lock, fs::file_time_type::clock::now() - std::chrono::minutes(11));
    EXPECT_FALSE(nav::core::ensure_git_cached(ctx, url_, "main").empty());
    EXPECT_TRUE(nav::core::is_installed(dir));
    EXPECT_EQ(siblings(), std::vector<std::string>{dir.filename().string()});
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
