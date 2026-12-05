// Child process for test_cache_lock_xproc.cpp: one nav process that takes part
// in the shared git cache locking, so the test can run real processes against
// one NAV_HOME instead of simulating a second one inside a single binary.
//
//   cache_lock_helper ensure <url> <ref>
//   cache_lock_helper refresh <url> <ref> [want_commit]
//   cache_lock_helper lease <entry> <hold_ms> [release_file]
//   cache_lock_helper hold-and-hang <lock|lease> <entry>
//
// Test-only environment (read here only, the library has no such seam):
//   XPROC_STALE_MS, XPROC_BEAT_MS, XPROC_WAIT_MS  set_lock_timing() values
//   XPROC_CLONE_HOLD=<dir>  a `git clone` first creates <dir>/cloning, then waits
//                           until <dir>/go exists
// Lines for the test start with "XPROC ": READY, CLONES <n>, HEAD <sha>.
#include "nav/core/entry_lock.hpp"
#include "nav/core/execution_context.hpp"
#include "nav/core/navhal.hpp"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <thread>
#include <vector>

namespace fs = std::filesystem;
using namespace std::chrono_literals;

namespace {

void say(const std::string& s) {
    std::printf("XPROC %s\n", s.c_str());
    std::fflush(stdout);
}

long env_ms(const char* name, long fallback) {
    const char* v = std::getenv(name);
    return v && *v ? std::atol(v) : fallback;
}

// Runs git as usual; counts clones and can pause one so the test can act while
// the clone is "in flight".
class HookedContext : public nav::core::HostExecutionContext {
public:
    int clones = 0;
    nav::core::CommandResult execute(const std::vector<std::string>& cmd, const std::string& wd, bool silent,
                                     std::chrono::milliseconds timeout) override {
        if (cmd.size() > 1 && cmd[0] == "git" && cmd[1] == "clone") {
            ++clones;
            if (const char* hold = std::getenv("XPROC_CLONE_HOLD"); hold && *hold) {
                std::ofstream(fs::path(hold) / "cloning") << "1";
                for (int i = 0; i < 1200 && !fs::exists(fs::path(hold) / "go"); ++i) std::this_thread::sleep_for(50ms);
            }
        }
        return HostExecutionContext::execute(cmd, wd, silent, timeout);
    }
};

[[noreturn]] void hang() {
    for (;;) std::this_thread::sleep_for(1h);
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 2) return 2;
    const std::string mode = argv[1];
    nav::core::LockTiming t = nav::core::lock_timing();
    t.stale = std::chrono::milliseconds(env_ms("XPROC_STALE_MS", t.stale.count()));
    t.heartbeat = std::chrono::milliseconds(env_ms("XPROC_BEAT_MS", t.heartbeat.count()));
    t.wait_limit = std::chrono::milliseconds(env_ms("XPROC_WAIT_MS", t.wait_limit.count()));
    nav::core::set_lock_timing(t);

    if (mode == "ensure" && argc == 4) {
        HookedContext ctx;
        const fs::path p = nav::core::ensure_git_cached(ctx, argv[2], argv[3]);
        say("CLONES " + std::to_string(ctx.clones));
        return p.empty() ? 1 : 0;
    }
    if (mode == "refresh" && (argc == 4 || argc == 5)) {
        HookedContext ctx;
        const std::string head = nav::core::refresh_git_cache(ctx, argv[2], argv[3], argc == 5 ? argv[4] : "");
        say("CLONES " + std::to_string(ctx.clones));
        say("HEAD " + head);
        return head.empty() ? 1 : 0;
    }
    if (mode == "lease" && (argc == 4 || argc == 5)) {
        // The call ensure_git_cached makes once the entry is installed.
        nav::core::acquire_read_lease(argv[2]);
        say("READY");
        const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(std::atol(argv[3]));
        while (std::chrono::steady_clock::now() < until && !(argc == 5 && fs::exists(argv[4])))
            std::this_thread::sleep_for(20ms);
        return 0;  // the lease goes with the process
    }
    if (mode == "hold-and-hang" && argc == 4) {
        const std::string what = argv[2];
        std::unique_ptr<nav::core::EntryLock> lock;
        if (what == "lock") {
            lock = std::make_unique<nav::core::EntryLock>(argv[3]);
            if (!lock->held()) return 1;
        } else if (what == "lease") {
            nav::core::acquire_read_lease(argv[3]);
        } else {
            return 2;
        }
        say("READY");
        hang();
    }
    return 2;
}
