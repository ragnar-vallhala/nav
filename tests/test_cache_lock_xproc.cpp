// The shared git cache lock and read leases between real processes: each
// participant is a cache_lock_helper child on one NAV_HOME (see
// cache_lock_helper.cpp), not a thread playing a second process as in
// test_cache_lock.cpp. Real git against a local repository, no network.
//
// POSIX only: children are started with posix_spawn and killed with SIGKILL.
// On Windows every test here skips; the repo has no process helper that can
// start a detached child and kill it hard.
#include "nav/core/cache.hpp"
#include "nav/core/entry_lock.hpp"
#include "nav/core/execution_context.hpp"
#include "nav/core/navhal.hpp"

#include "test_env.hpp"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#ifndef _WIN32
#include <signal.h>
#include <spawn.h>
#include <fcntl.h>
#include <sys/wait.h>
#include <unistd.h>
extern char** environ;
#endif

namespace fs = std::filesystem;
using nav::core::HostExecutionContext;
using namespace std::chrono_literals;

#ifdef _WIN32

TEST(CacheLockXproc, SkippedOnWindows) {
    GTEST_SKIP() << "cross-process cache lock tests need posix_spawn and SIGKILL";
}

#else

namespace {

std::string slurp(const fs::path& p) {
    std::ifstream in(p);
    std::stringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

template <class Pred>
bool wait_until(Pred pred, std::chrono::milliseconds limit = 60s) {
    const auto end = std::chrono::steady_clock::now() + limit;
    while (!pred()) {
        if (std::chrono::steady_clock::now() > end) return false;
        std::this_thread::sleep_for(20ms);
    }
    return true;
}

// One helper process; its stdout and stderr go to a file the test reads.
class Child {
public:
    Child(const std::vector<std::string>& args, const std::vector<std::string>& env, const fs::path& log)
        : log_(log) {
        std::vector<std::string> argv_s = {NAV_CACHE_LOCK_HELPER};
        argv_s.insert(argv_s.end(), args.begin(), args.end());
        std::vector<char*> argv;
        for (auto& a : argv_s) argv.push_back(a.data());
        argv.push_back(nullptr);
        std::vector<std::string> env_s;
        for (char** e = environ; *e; ++e) env_s.push_back(*e);
        env_s.insert(env_s.end(), env.begin(), env.end());  // later entries win in getenv
        std::vector<char*> envp;
        for (auto& e : env_s) envp.push_back(e.data());
        envp.push_back(nullptr);
        posix_spawn_file_actions_t fa;
        posix_spawn_file_actions_init(&fa);
        posix_spawn_file_actions_addopen(&fa, 1, log.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
        posix_spawn_file_actions_adddup2(&fa, 1, 2);
        const int rc = posix_spawn(&pid_, argv[0], &fa, nullptr, argv.data(), envp.data());
        posix_spawn_file_actions_destroy(&fa);
        if (rc != 0) pid_ = -1;
    }
    ~Child() {
        if (pid_ > 0 && !done_) {
            ::kill(pid_, SIGKILL);
            ::waitpid(pid_, nullptr, 0);
        }
    }
    Child(const Child&) = delete;
    Child& operator=(const Child&) = delete;

    bool started() const { return pid_ > 0; }
    std::string output() const { return slurp(log_); }
    bool said(const std::string& line) const { return output().find("XPROC " + line) != std::string::npos; }
    // Value of the "XPROC <key> <value>" line, or empty.
    std::string value(const std::string& key) const {
        std::istringstream in(output());
        std::string line;
        const std::string prefix = "XPROC " + key + " ";
        while (std::getline(in, line))
            if (line.compare(0, prefix.size(), prefix) == 0) return line.substr(prefix.size());
        return {};
    }
    // Poll for exit; the exit code, or nullopt if still running (or killed by a signal).
    bool running() {
        reap(false);
        return !done_;
    }
    std::optional<int> wait(std::chrono::milliseconds limit = 60s) {
        wait_until([&] { return !running(); }, limit);
        return done_ && WIFEXITED(status_) ? std::optional<int>(WEXITSTATUS(status_)) : std::nullopt;
    }
    void kill9() {
        ::kill(pid_, SIGKILL);
        reap(true);
    }

private:
    void reap(bool block) {
        if (done_ || pid_ <= 0) return;
        if (::waitpid(pid_, &status_, block ? 0 : WNOHANG) == pid_) done_ = true;
    }
    pid_t pid_ = -1;
    int status_ = 0;
    bool done_ = false;
    fs::path log_;
};

class CacheLockXproc : public ::testing::Test {
protected:
    void SetUp() override {
        root_ = fs::temp_directory_path() / ("nav_xproc_" + std::to_string(::getpid()) + "_" + std::to_string(counter_++));
        fs::create_directories(root_ / "home");
        set_env("NAV_HOME", (root_ / "home").string());
        repo_ = root_ / "lib";
        fs::create_directories(repo_);
        git({"init", "-q", "-b", "main"});
        std::ofstream(repo_ / "nav.toml") << "[project]\nname = \"lib\"\ntype = \"library\"\n";
        commit("one");
        url_ = "file://" + repo_.generic_string();
        entry_ = nav::core::git_cache_dir(url_, "main");
    }
    void TearDown() override {
        children_.clear();  // kills what is left
        unset_env("NAV_HOME");
        nav::core::remove_tree(root_);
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
    std::string upstream_head() {
        HostExecutionContext ctx;
        return nav::core::git_head_commit(ctx, repo_);
    }
    std::string entry_head() {
        HostExecutionContext ctx;
        return nav::core::git_head_commit(ctx, entry_);
    }

    Child& spawn(const std::vector<std::string>& args, const std::vector<std::string>& env = {}) {
        children_.push_back(std::make_unique<Child>(args, env, root_ / ("child" + std::to_string(children_.size()) + ".log")));
        EXPECT_TRUE(children_.back()->started());
        return *children_.back();
    }
    // Seeds the entry at commit "one" without leaving a lease behind (the helper exits).
    void seed() {
        Child& c = spawn({"ensure", url_, "main"});
        ASSERT_EQ(c.wait(), 0) << c.output();
        ASSERT_TRUE(nav::core::is_installed(entry_));
    }
    // Everything next to the entry except its (possibly empty) lease directory.
    std::vector<std::string> siblings() const {
        std::vector<std::string> out;
        std::error_code ec;
        for (const auto& e : fs::directory_iterator(entry_.parent_path(), ec)) {
            const std::string n = e.path().filename().string();
            if (n.size() > 8 && n.compare(n.size() - 8, 8, ".readers") == 0) continue;
            out.push_back(n);
        }
        return out;
    }
    std::vector<std::string> only_entry() const { return {entry_.filename().string()}; }
    bool lock_gone() const { return !fs::exists(nav::core::EntryLock::lock_path(entry_)); }
    std::vector<std::string> short_timing(int wait_ms = 300000) const {
        return {"XPROC_STALE_MS=3000", "XPROC_BEAT_MS=200", "XPROC_WAIT_MS=" + std::to_string(wait_ms)};
    }

    fs::path root_, repo_, entry_;
    std::string url_;
    std::vector<std::unique_ptr<Child>> children_;
    static inline std::atomic<int> counter_{0};
};

}  // namespace

// 1. A live lease in one process holds a refresh in another back; the swap
// happens only once the reader is gone.
TEST_F(CacheLockXproc, RefreshWaitsForAReaderProcessAndSwapsAfterItExits) {
    seed();
    const std::string old_head = entry_head();
    commit("two");
    const std::string new_head = upstream_head();
    ASSERT_NE(old_head, new_head);

    const fs::path release = root_ / "release";
    Child& reader = spawn({"lease", entry_.string(), "120000", release.string()});
    ASSERT_TRUE(wait_until([&] { return reader.said("READY"); })) << reader.output();
    Child& refresh = spawn({"refresh", url_, "main"});
    // The refresh takes the lock at once and then sits in wait_for_readers.
    ASSERT_TRUE(wait_until([&] { return fs::exists(nav::core::EntryLock::lock_path(entry_)); }));
    // While the lease is live nothing may be cloned or swapped, however long it takes.
    for (int i = 0; i < 30; ++i) {
        ASSERT_TRUE(refresh.running()) << refresh.output();
        ASSERT_EQ(entry_head(), old_head);
        ASSERT_EQ(siblings().size(), 2u) << "entry and lock only, no .tmp-/.old-";
        std::this_thread::sleep_for(50ms);
    }
    EXPECT_FALSE(refresh.said("HEAD " + new_head));
    {
        std::ofstream(release) << "1";
    }
    ASSERT_EQ(reader.wait(), 0) << reader.output();
    ASSERT_EQ(refresh.wait(), 0) << refresh.output();
    EXPECT_EQ(refresh.value("HEAD"), new_head);
    EXPECT_EQ(refresh.value("CLONES"), "1");
    EXPECT_EQ(entry_head(), new_head);
    EXPECT_EQ(siblings(), only_entry());
}

// 2. Two refreshes of one entry, both wanting the same new commit: one clones,
// the other finds the entry already there when it gets the lock.
TEST_F(CacheLockXproc, TwoRefreshProcessesCloneOnce) {
    seed();
    commit("two");
    const std::string want = upstream_head();
    const fs::path hold = root_ / "hold";
    fs::create_directories(hold);

    // A is paused inside its clone, holding the lock; B starts while it is there.
    Child& a = spawn({"refresh", url_, "main", want}, {"XPROC_CLONE_HOLD=" + hold.string()});
    ASSERT_TRUE(wait_until([&] { return fs::exists(hold / "cloning"); })) << a.output();
    Child& b = spawn({"refresh", url_, "main", want});
    // Let B reach the lock (nothing observable tells when it is waiting).
    std::this_thread::sleep_for(1s);
    EXPECT_TRUE(b.running()) << b.output();
    std::ofstream(hold / "go") << "1";

    ASSERT_EQ(a.wait(), 0) << a.output();
    ASSERT_EQ(b.wait(), 0) << b.output();
    EXPECT_EQ(a.value("HEAD"), want);
    EXPECT_EQ(b.value("HEAD"), want);
    EXPECT_EQ(std::stoi(a.value("CLONES")) + std::stoi(b.value("CLONES")), 1);
    EXPECT_TRUE(nav::core::is_installed(entry_));
    EXPECT_EQ(entry_head(), want);
    EXPECT_EQ(siblings(), only_entry());  // no .tmp-*, .old-*, .lock
    EXPECT_TRUE(lock_gone());
}

// 3a. A reader killed with SIGKILL leaves its lease; a refresh waits for it to
// go stale, then breaks it and swaps.
TEST_F(CacheLockXproc, RefreshBreaksTheLeaseOfAKilledReaderOnceItIsStale) {
    seed();
    const std::string old_head = entry_head();
    commit("two");
    const std::string new_head = upstream_head();

    Child& reader = spawn({"hold-and-hang", "lease", entry_.string()}, short_timing());
    ASSERT_TRUE(wait_until([&] { return reader.said("READY"); })) << reader.output();
    reader.kill9();
    const fs::path readers = nav::core::readers_path(entry_);
    ASSERT_FALSE(fs::is_empty(readers)) << "a killed reader leaves its lease";

    Child& refresh = spawn({"refresh", url_, "main"}, short_timing());
    // Stale age is 3 s; half a second in, the lease must still count as live.
    std::this_thread::sleep_for(500ms);
    EXPECT_TRUE(refresh.running()) << refresh.output();
    EXPECT_EQ(entry_head(), old_head);
    ASSERT_EQ(refresh.wait(), 0) << refresh.output();
    EXPECT_EQ(entry_head(), new_head);
    EXPECT_TRUE(fs::is_empty(readers));
    EXPECT_EQ(siblings(), only_entry());
}

// 3b. Same for the writer lock: a holder killed inside its lock blocks a second
// refresh only until the lock goes stale.
TEST_F(CacheLockXproc, RefreshBreaksTheLockOfAKilledHolderOnceItIsStale) {
    seed();
    commit("two");
    const std::string new_head = upstream_head();

    Child& holder = spawn({"hold-and-hang", "lock", entry_.string()}, short_timing());
    ASSERT_TRUE(wait_until([&] { return holder.said("READY"); })) << holder.output();
    holder.kill9();
    ASSERT_FALSE(lock_gone()) << "a killed holder leaves its lock";

    Child& refresh = spawn({"refresh", url_, "main"}, short_timing());
    std::this_thread::sleep_for(500ms);
    EXPECT_TRUE(refresh.running()) << refresh.output();
    ASSERT_EQ(refresh.wait(), 0) << refresh.output();
    EXPECT_EQ(entry_head(), new_head);
    EXPECT_EQ(siblings(), only_entry());
    EXPECT_TRUE(lock_gone());
}

// 3c. A reader started behind a killed writer's lock also gets through after
// the stale age, and its lease then keeps a refresh out.
TEST_F(CacheLockXproc, ReaderGetsPastTheLockOfAKilledHolderOnceItIsStale) {
    seed();
    Child& holder = spawn({"hold-and-hang", "lock", entry_.string()}, short_timing());
    ASSERT_TRUE(wait_until([&] { return holder.said("READY"); })) << holder.output();
    holder.kill9();

    const fs::path release = root_ / "release";
    Child& reader = spawn({"lease", entry_.string(), "120000", release.string()}, short_timing());
    std::this_thread::sleep_for(500ms);
    EXPECT_FALSE(reader.said("READY")) << "must wait while the dead holder's lock is fresh";
    ASSERT_TRUE(wait_until([&] { return reader.said("READY"); })) << reader.output();
    std::ofstream(release) << "1";
    EXPECT_EQ(reader.wait(), 0);
}

// 4. The late-reader re-check. A reader that gave up waiting for the writer
// (its wait limit passed) takes a lease while the refresh is still cloning;
// the refresh sees it just before the swap and leaves the entry alone.
TEST_F(CacheLockXproc, LeaseAppearingDuringTheCloneStopsTheSwap) {
    seed();
    const std::string old_head = entry_head();
    commit("two");
    const fs::path hold = root_ / "hold";
    fs::create_directories(hold);

    Child& refresh = spawn({"refresh", url_, "main"}, {"XPROC_CLONE_HOLD=" + hold.string()});
    ASSERT_TRUE(wait_until([&] { return fs::exists(hold / "cloning"); })) << refresh.output();
    // The reader waits 1 s for the lock, then takes its lease anyway.
    const fs::path release = root_ / "release";
    Child& reader = spawn({"lease", entry_.string(), "120000", release.string()}, {"XPROC_WAIT_MS=1000"});
    ASSERT_TRUE(wait_until([&] { return reader.said("READY"); })) << reader.output();
    ASSERT_TRUE(refresh.running());
    std::ofstream(hold / "go") << "1";

    EXPECT_EQ(refresh.wait(), 1) << "the refresh must fail, not swap\n" << refresh.output();
    EXPECT_EQ(refresh.value("HEAD"), "");
    EXPECT_EQ(refresh.value("CLONES"), "1");
    EXPECT_TRUE(nav::core::is_installed(entry_));
    EXPECT_EQ(entry_head(), old_head);
    EXPECT_EQ(siblings(), only_entry());  // clone discarded, lock released
    EXPECT_TRUE(reader.running());        // and the reader is undisturbed
    std::ofstream(release) << "1";
    EXPECT_EQ(reader.wait(), 0);
}

#endif  // _WIN32
