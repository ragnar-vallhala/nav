#include "nav/core/navhal.hpp"

#include "nav/core/cache.hpp"
#include "nav/core/semver.hpp"
#include "nav/core/ui.hpp"

#include <cctype>
#include <chrono>
#include <fstream>
#include <map>
#include <optional>
#include <regex>
#include <sstream>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

#ifdef _WIN32
#include <process.h>
#include <windows.h>
#else
#include <unistd.h>
#endif

namespace fs = std::filesystem;

namespace nav::core {

namespace {

// Reports (and returns false for) a git URL or ref that starts with '-'.
bool check_git_args(const std::string& url, const std::string& ref) {
    if (is_unsafe_git_arg(url)) {
        ui::error("Refusing git URL '" + url + "': it starts with '-' and would be read as a git option.");
        return false;
    }
    if (is_unsafe_git_arg(ref)) {
        ui::error("Refusing git ref '" + ref + "': it starts with '-' and would be read as a git option.");
        return false;
    }
    return true;
}

// Written into extern/NavHAL only by link_navhal's copy fallback, holding the
// cache directory the copy was made from. It is what marks a copy as nav's own:
// the cache's .nav-ok is also in any copy a user makes of NavHAL, so it cannot.
constexpr const char* kManagedMarker = ".nav-managed";

// nav's own link: a symlink, or on Windows a junction (any reparse point), which
// std::filesystem on MinGW reports as a plain directory.
bool is_link(const fs::path& p) {
    std::error_code ec;
    if (fs::is_symlink(p, ec)) return true;
#ifdef _WIN32
    const DWORD attrs = ::GetFileAttributesW(p.c_str());
    return attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
#else
    return false;
#endif
}

// The cache directory a nav-made copy at `p` was copied from, or empty when `p`
// is not such a copy.
std::string managed_copy_source(const fs::path& p) {
    std::ifstream in(p / kManagedMarker);
    std::string line;
    if (!in || !std::getline(in, line)) return {};
    return line;
}

// Per-run unique suffix so a partial clone never collides with another run.
std::string unique_suffix() {
    using namespace std::chrono;
    auto ns = duration_cast<nanoseconds>(steady_clock::now().time_since_epoch()).count();
#ifdef _WIN32
    auto pid = ::_getpid();
#else
    auto pid = ::getpid();
#endif
    return std::to_string(pid) + "-" + std::to_string(ns);
}

// A per-entry lock: the directory `<entry>.lock`, taken around the first clone
// and around a refresh of one cache entry, so two nav processes sharing a
// NAV_HOME (several CI runners on one machine) serialize on it. create_directory
// is atomic and exclusive on POSIX and on Windows, which a lock file opened
// with ofstream is not. A holder killed mid-clone leaves the directory behind,
// so a lock older than kStaleLock is broken. That is longer than a slow clone
// of a large dependency over a poor link takes; a live holder past it loses
// the lock and the race is back for that one entry, which is no worse than
// having no lock. If the lock cannot be created at all (read-only cache, odd
// filesystem) the caller goes on unlocked, as it did before locks existed.
constexpr std::chrono::minutes kStaleLock{10};

// The liveness stamp lives in a regular file inside the lock directory, not in
// the directory's own mtime: on Windows (MinGW) std::filesystem cannot set a
// directory's time, so a directory mtime could never be refreshed or tested.
// A lock without the file (made by an older nav) is judged by the directory.
fs::path lock_stamp(const fs::path& lock) { return lock / "stamp"; }

std::chrono::seconds lock_age(const fs::path& lock, std::error_code& ec) {
    std::error_code sec;
    auto t = fs::last_write_time(lock_stamp(lock), sec);
    if (sec) t = fs::last_write_time(lock, ec);
    else ec.clear();
    return std::chrono::duration_cast<std::chrono::seconds>(fs::file_time_type::clock::now() - t);
}

class EntryLock {
public:
    explicit EntryLock(const fs::path& entry) : path_(entry.string() + ".lock") {
        std::error_code ec;
        fs::create_directories(path_.parent_path(), ec);
        const auto began = std::chrono::steady_clock::now();
        bool told = false;
        for (;;) {
            if (fs::create_directory(path_, ec)) {
                held_ = true;
                std::ofstream(lock_stamp(path_)) << "nav\n";
                return;
            }
            if (ec) return;  // cannot lock here: proceed unlocked
            const auto age = lock_age(path_, ec);
            if (!ec && age > kStaleLock) {
                // Rename first so that of several waiters only one breaks it.
                fs::path gone = path_;
                gone += ".stale-" + unique_suffix();
                fs::rename(path_, gone, ec);
                remove_tree(gone);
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
    ~EntryLock() {
        if (!held_) return;
        remove_tree(path_);  // the directory holds the stamp file
    }
    EntryLock(const EntryLock&) = delete;
    EntryLock& operator=(const EntryLock&) = delete;

private:
    fs::path path_;
    bool held_ = false;
};

// Under the entry lock nobody else is cloning or swapping `dir`, so any
// `<dir>.tmp-*` / `<dir>.old-*` sibling is a leftover (a killed nav, or an old
// copy Windows could not delete while a process had files open in it).
void sweep_leftovers(const fs::path& dir) {
    std::error_code ec;
    const std::string stem = dir.filename().string();
    std::vector<fs::path> doomed;
    for (const auto& e : fs::directory_iterator(dir.parent_path(), ec)) {
        const std::string n = e.path().filename().string();
        if (n.rfind(stem + ".tmp-", 0) == 0 || n.rfind(stem + ".old-", 0) == 0) doomed.push_back(e.path());
    }
    for (const auto& p : doomed) remove_tree(p);
}

// Clone `url` at `ref` into the cache slot `dir`, via a temp sibling + atomic
// rename so an interrupted clone never leaves a half-populated entry. `ref` may
// be empty (clone the default branch). On success the completion marker is
// written and `dir` is returned; on failure an empty path is returned (unless a
// concurrent run already populated `dir`). `trim_datasheets` drops NavHAL's
// heavyweight datasheets dir. `recurse_submodules` also fetches the repo's
// submodules (shallow), so a library that vendors e.g. NavHAL arrives complete.
// Returns the cache dir or {} on failure.
fs::path clone_into_cache(IExecutionContext& ctx, const std::string& url,
                          const std::string& ref, const fs::path& dir,
                          const std::string& label, bool trim_datasheets,
                          bool recurse_submodules) {
    if (!check_git_args(url, ref)) return {};
    if (is_installed(dir)) {
        return dir; // already present — no clone, no network.
    }

    std::error_code ec;
    fs::create_directories(dir.parent_path(), ec);
    // Absent or mid-refresh: wait for whoever is populating or swapping the
    // entry, then use what they left rather than cloning a second copy.
    EntryLock lock(dir);
    if (is_installed(dir)) return dir;
    sweep_leftovers(dir);

    fs::path tmp = dir;
    tmp += ".tmp-" + unique_suffix();
    remove_tree(tmp);

    ui::step("Caching", "Fetching " + label + " into the shared cache (one-time)");
    std::vector<std::string> cmd = {"git", "clone", "--depth", "1"};
    if (!ref.empty()) { cmd.push_back("--branch"); cmd.push_back(ref); }
    if (recurse_submodules) {
        cmd.push_back("--recurse-submodules");
        cmd.push_back("--shallow-submodules");
    }
    cmd.push_back("--progress");
    cmd.push_back("--");
    cmd.push_back(url);
    cmd.push_back(tmp.string());
    auto res = ctx.execute(cmd);
    if (res.exit_code != 0) {
        ui::error("Failed to clone " + label + ".");
        remove_tree(tmp);
        // A concurrent run may have populated the cache in the meantime.
        return is_installed(dir) ? dir : fs::path{};
    }

    if (trim_datasheets) remove_tree(tmp / "datasheets");

    // Completion marker — its presence is what is_installed() checks.
    std::ofstream(install_marker(tmp)) << "ok\n";

    fs::rename(tmp, dir, ec);
    if (ec) {
        // Lost a race (another run created `dir`) or cross-device move — clean up
        // and accept the cache only if it is now valid.
        remove_tree(tmp);
        return is_installed(dir) ? dir : fs::path{};
    }
    return dir;
}

} // namespace

fs::path ensure_navhal_cached(IExecutionContext& ctx, const std::string& ref) {
    return clone_into_cache(ctx, kNavhalRepoUrl, ref, navhal_cache_dir(ref),
                            "NavHAL " + ref, /*trim_datasheets=*/true,
                            /*recurse_submodules=*/false);
}

fs::path ensure_git_cached(IExecutionContext& ctx, const std::string& url,
                           const std::string& ref) {
    const std::string label = url + (ref.empty() ? "" : ("@" + ref));
    return clone_into_cache(ctx, url, ref, git_cache_dir(url, ref), label,
                            /*trim_datasheets=*/false, /*recurse_submodules=*/true);
}

std::string git_head_commit(IExecutionContext& ctx, const fs::path& repo) {
    auto res = ctx.execute({"git", "-C", repo.string(), "rev-parse", "HEAD"}, "",
                           /*silent=*/true);
    if (res.exit_code != 0) return {};
    std::string out = res.output;
    while (!out.empty() && std::isspace(static_cast<unsigned char>(out.back()))) out.pop_back();
    // A full SHA-1 (40) or SHA-256 (64) object name, hex only.
    if (out.size() != 40 && out.size() != 64) return {};
    for (char c : out)
        if (!std::isxdigit(static_cast<unsigned char>(c))) return {};
    return out;
}

std::optional<int> read_hal_api_version(const fs::path& navhal_dir) {
    std::ifstream f(navhal_dir / "include" / "navhal.h");
    if (!f) return std::nullopt;
    static const std::regex re(R"(^\s*#\s*define\s+HAL_API_VERSION\s+(\d+)\b)");
    std::string line;
    std::smatch m;
    while (std::getline(f, line))
        if (std::regex_search(line, m, re)) return std::stoi(m[1].str());
    return std::nullopt;
}

namespace {

bool looks_like_commit(const std::string& r) {
    if (r.size() < 7 || r.size() > 64) return false;
    for (char c : r)
        if (!std::isxdigit(static_cast<unsigned char>(c))) return false;
    return true;
}

// Populate `tmp` with `ref` of `url`: a tag or branch is shallow-cloned; a
// commit cannot be a --branch, so fetch exactly it (works for a full SHA on
// GitHub-like servers) and fall back to a full clone + checkout.
bool fetch_ref_into(IExecutionContext& ctx, const std::string& url, const std::string& ref,
                    const fs::path& tmp, const std::string& label) {
    std::error_code ec;
    remove_tree(tmp);
    ui::step("Caching", "Fetching " + label + " into the shared cache");
    if (!looks_like_commit(ref)) {
        return ctx.execute({"git", "clone", "--depth", "1", "--branch", ref, "--progress", "--",
                            url, tmp.string()}).exit_code == 0;
    }
    if ((ref.size() == 40 || ref.size() == 64) &&
        ctx.execute({"git", "init", "-q", tmp.string()}, "", true).exit_code == 0 &&
        ctx.execute({"git", "-C", tmp.string(), "fetch", "-q", "--depth", "1", "--", url, ref}).exit_code == 0 &&
        ctx.execute({"git", "-C", tmp.string(), "checkout", "-q", "--detach", "FETCH_HEAD"}, "", true)
                .exit_code == 0)
        return true;
    remove_tree(tmp);
    return ctx.execute({"git", "clone", "--progress", "--", url, tmp.string()}).exit_code == 0 &&
           ctx.execute({"git", "-C", tmp.string(), "checkout", "-q", "--detach", ref}, "", true)
                   .exit_code == 0;
}

// Fetch `spec` into a temp sibling and move it to its per-commit cache dir
// (kept as is if that commit is already cached).
std::optional<ResolvedNavhal> fetch_navhal(IExecutionContext& ctx, const NavhalSpec& spec) {
    if (!check_git_args(spec.git, spec.ref)) return std::nullopt;
    const fs::path tmp = navhal_commit_dir(spec.git, ".tmp-" + unique_suffix());
    std::error_code ec;
    fs::create_directories(tmp.parent_path(), ec);
    auto fail = [&](const std::string& why) -> std::optional<ResolvedNavhal> {
        remove_tree(tmp);
        ui::error(why);
        return std::nullopt;
    };
    if (!fetch_ref_into(ctx, spec.git, spec.ref, tmp, "NavHAL " + spec.ref + " (" + spec.git + ")"))
        return fail("Failed to fetch NavHAL " + spec.ref + " from " + spec.git + ".");
    const std::string commit = git_head_commit(ctx, tmp);
    if (commit.empty()) return fail("Could not read the commit NavHAL " + spec.ref + " resolved to.");

    const fs::path dir = navhal_commit_dir(spec.git, commit);
    if (is_installed(dir)) {
        remove_tree(tmp);
        return ResolvedNavhal{dir, commit};
    }
    remove_tree(tmp / "datasheets");
    std::ofstream(install_marker(tmp)) << "ok\n";
    fs::rename(tmp, dir, ec);
    if (ec) { // lost a race with another run, or a cross-device move
        remove_tree(tmp);
        if (is_installed(dir)) return ResolvedNavhal{dir, commit};
        return fail("Could not place NavHAL in the cache: " + ec.message());
    }
    return ResolvedNavhal{dir, commit};
}

} // namespace

bool is_unsafe_git_arg(const std::string& s) {
    return !s.empty() && s[0] == '-';
}

NavhalSpec navhal_spec(const ProjectConfig& cfg) {
    NavhalSpec s;
    if (!cfg.navhal_git.empty()) s.git = cfg.navhal_git;
    if (!cfg.navhal_ref.empty()) s.ref = cfg.navhal_ref;
    return s;
}

// A project from before NavHAL was pinned was built against the per-ref clone
// (navhal/<ref>) its extern/NavHAL links to. Adopt that clone's commit as the
// first pin, so locking does not silently change what the project builds with.
static std::optional<ResolvedNavhal> adopt_legacy_clone(IExecutionContext& ctx, const NavhalSpec& spec) {
    if (spec.git != kNavhalRepoUrl || looks_like_commit(spec.ref)) return std::nullopt;
    const fs::path legacy = navhal_cache_dir(spec.ref);
    if (!is_installed(legacy)) return std::nullopt;
    const std::string commit = git_head_commit(ctx, legacy);
    if (commit.empty()) return std::nullopt;
    const fs::path dir = navhal_commit_dir(spec.git, commit);
    if (!is_installed(dir)) {
        const fs::path tmp = navhal_commit_dir(spec.git, ".tmp-" + unique_suffix());
        std::error_code ec;
        fs::create_directories(tmp.parent_path(), ec);
        fs::copy(legacy, tmp, fs::copy_options::recursive | fs::copy_options::copy_symlinks, ec);
        if (!ec) fs::rename(tmp, dir, ec);
        if (ec) {
                remove_tree(tmp);
            if (!is_installed(dir)) return std::nullopt;
        }
    }
    ui::info("Adopting the cached NavHAL " + spec.ref + " (" + commit.substr(0, 12) +
             ") as this project's pin; 'nav update' re-resolves it from upstream.");
    return ResolvedNavhal{dir, commit};
}

std::optional<ResolvedNavhal> resolve_navhal(IExecutionContext& ctx, const NavhalSpec& spec,
                                             const std::string& locked_commit, bool adopt_legacy) {
    if (!locked_commit.empty()) {
        const fs::path dir = navhal_commit_dir(spec.git, locked_commit);
        if (is_installed(dir)) return ResolvedNavhal{dir, locked_commit};
    } else if (adopt_legacy) {
        if (auto r = adopt_legacy_clone(ctx, spec)) return r;
    }
    auto r = fetch_navhal(ctx, spec);
    if (!r) return std::nullopt;
    if (!locked_commit.empty() && r->commit != locked_commit) {
        ui::error("A pinned git dependency no longer matches nav.lock:");
        ui::error("  navhal: " + spec.git + " @ " + spec.ref + " resolved to " + r->commit +
                  ", but nav.lock pins " + locked_commit);
        ui::error("The ref moved upstream. If the new commit is intended, run 'nav update' to");
        ui::error("re-pin it; otherwise pin a ref that still points at the locked commit.");
        return std::nullopt;
    }
    return r;
}

std::optional<ResolvedNavhal> refresh_navhal(IExecutionContext& ctx, const NavhalSpec& spec) {
    return fetch_navhal(ctx, spec);
}

bool pin_navhal(Lockfile& lock, const NavhalSpec& spec, const std::string& commit) {
    LockedNavhal want{spec.git, spec.ref, commit};
    if (lock.navhal && *lock.navhal == want) return false;
    lock.navhal = std::move(want);
    return true;
}

fs::path sync_project_navhal(IExecutionContext& ctx, const fs::path& root, const ProjectConfig& cfg,
                             bool refresh) {
    const fs::path dest = root / "extern" / "NavHAL";
    std::error_code ec;
    // A real directory is the user's own (vendored or a submodule): not ours to
    // pin or replace. nav's own is a symlink, a Windows junction, or the copy that
    // link_navhal falls back to and marks with .nav-managed. Not the cache's
    // .nav-ok: any user copy of NavHAL carries that too.
    if (fs::exists(dest, ec) && !is_link(dest) && managed_copy_source(dest).empty()) return dest;

    const fs::path lock_path = root / "nav.lock";
    Lockfile lock;
    if (fs::exists(lock_path, ec)) {
        auto loaded = load_lockfile(lock_path);
        if (!loaded) {
            ui::error("nav.lock exists but could not be parsed; fix or remove it and retry.");
            return {};
        }
        lock = std::move(*loaded);
    }

    const NavhalSpec spec = navhal_spec(cfg);
    const bool same_spec = lock.navhal && lock.navhal->url == spec.git && lock.navhal->ref == spec.ref;
    const std::string locked = same_spec ? lock.navhal->commit : std::string{};
    auto r = refresh ? refresh_navhal(ctx, spec) : resolve_navhal(ctx, spec, locked, /*adopt_legacy=*/true);
    if (!r) return {};

    const std::optional<LockedNavhal> before = lock.navhal;
    if (pin_navhal(lock, spec, r->commit)) {
        if (!before)
            ui::info("nav.lock: pinned NavHAL " + spec.ref + " at " + r->commit.substr(0, 12));
        else if (!same_spec)
            ui::info("nav.lock: re-pinned NavHAL (" + before->url + " @ " + before->ref + " -> " +
                     spec.git + " @ " + spec.ref + ") at " + r->commit.substr(0, 12));
        else
            ui::info("nav.lock: NavHAL " + spec.ref + " " + before->commit.substr(0, 12) + " -> " +
                     r->commit.substr(0, 12));
        if (!save_lockfile(lock, lock_path)) {
            ui::error("Failed to write nav.lock.");
            return {};
        }
    }

    // extern/NavHAL must resolve to the pinned commit's checkout.
    bool linked = fs::exists(dest, ec);
    if (linked) {
        std::error_code e1, e2;
        linked = fs::equivalent(dest, r->dir, e1) && !e1 && !e2;
        // A nav-made copy is current when it was copied from this commit's checkout.
        if (!linked && !is_link(dest))
            linked = managed_copy_source(dest) == fs::absolute(r->dir).generic_string();
    }
    if (!linked) {
        if (fs::is_symlink(dest, ec) || fs::exists(dest, ec))
            ui::info("Linking extern/NavHAL to NavHAL " + r->commit.substr(0, 12));
        if (!link_navhal(ctx, r->dir, dest)) {
            ui::error("Failed to link NavHAL into the project.");
            return {};
        }
    }
    return dest;
}

std::string tag_at_commit(const std::string& ls_remote_tags, const std::string& commit) {
    // "<sha>\trefs/tags/<name>" and, for annotated tags, a peeled
    // "<sha>\trefs/tags/<name>^{}" line carrying the commit the tag points at.
    std::map<std::string, std::string> commit_of;
    std::istringstream in(ls_remote_tags);
    std::string line;
    while (std::getline(in, line)) {
        const auto tab = line.find('\t');
        if (tab == std::string::npos) continue;
        std::string sha = line.substr(0, tab), name = line.substr(tab + 1);
        while (!name.empty() && std::isspace(static_cast<unsigned char>(name.back()))) name.pop_back();
        if (name.rfind("refs/tags/", 0) != 0) continue;
        name = name.substr(10);
        const bool peeled = name.size() > 3 && name.compare(name.size() - 3, 3, "^{}") == 0;
        if (peeled) name.resize(name.size() - 3);
        if (peeled || !commit_of.count(name)) commit_of[name] = sha;
    }
    std::string best;
    std::optional<Version> best_v;
    for (const auto& [name, sha] : commit_of) {
        if (sha != commit || name.size() < 2 || name[0] != 'v') continue;
        auto v = parse_version(name.substr(1));
        if (!v) continue;
        if (!best_v || *v > *best_v) { best = name; best_v = v; }
    }
    return best;
}

std::string refresh_git_cache(IExecutionContext& ctx, const std::string& url, const std::string& ref,
                              const std::string& want_commit) {
    if (!check_git_args(url, ref)) return {};
    const fs::path dir = git_cache_dir(url, ref);
    std::error_code ec;
    fs::create_directories(dir.parent_path(), ec);
    EntryLock lock(dir);
    // Another process may have refreshed the entry while this one waited.
    if (!want_commit.empty() && is_installed(dir)) {
        const std::string head = git_head_commit(ctx, dir);
        if (head == want_commit) return head;
    }
    sweep_leftovers(dir);
    fs::path tmp = dir;
    tmp += ".tmp-" + unique_suffix();
    remove_tree(tmp);

    ui::step("Caching", "Refreshing " + url + (ref.empty() ? "" : "@" + ref));
    std::vector<std::string> cmd = {"git", "clone", "--depth", "1"};
    if (!ref.empty()) { cmd.push_back("--branch"); cmd.push_back(ref); }
    cmd.insert(cmd.end(), {"--recurse-submodules", "--shallow-submodules", "--progress", "--", url, tmp.string()});
    if (ctx.execute(cmd).exit_code != 0) {
        remove_tree(tmp);
        ui::error("Failed to refresh " + url + (ref.empty() ? "" : "@" + ref) + ".");
        return {};
    }
    std::ofstream(install_marker(tmp)) << "ok\n";

    fs::path old = dir;
    old += ".old-" + unique_suffix();
    const bool had = fs::exists(dir, ec);
    if (had) fs::rename(dir, old, ec);
    fs::rename(tmp, dir, ec);
    if (ec) {
        if (had) fs::rename(old, dir, ec);
        remove_tree(tmp);
        ui::error("Could not replace the cache entry for " + url + ".");
        return {};
    }
    if (had) remove_tree(old);
    return git_head_commit(ctx, dir);
}

bool link_navhal(IExecutionContext& ctx, const fs::path& src, const fs::path& dest) {
    std::error_code ec;
    // Replace whatever is there. remove() first: on a symlink or junction it
    // removes only the link, where remove_all() may follow a junction into the
    // shared cache entry. It fails on a real non-empty directory (an earlier
    // copy), which remove_all() then deletes.
    fs::remove(dest, ec);
    if (fs::exists(dest, ec) || fs::is_symlink(dest, ec)) fs::remove_all(dest, ec);
    if (dest.has_parent_path()) {
        fs::create_directories(dest.parent_path(), ec);
    }

    const fs::path target = fs::absolute(src);

    // 1. Symlink — works on POSIX and on Windows with Developer Mode / privilege.
    std::error_code lec;
    fs::create_directory_symlink(target, dest, lec);
    if (!lec) return true;

#ifdef _WIN32
    // 2. Directory junction — no special privilege required. mklink is a cmd
    //    builtin, so it must run through cmd /c.
    // mklink rejects forward slashes, and fs::path keeps the mixed separators it
    // was built from, so pass the native form.
    fs::path native_dest = dest, native_target = target;
    auto res = ctx.execute({"cmd", "/c", "mklink", "/J", native_dest.make_preferred().string(),
                            native_target.make_preferred().string()});
    if (res.exit_code == 0) return true;
#else
    (void)ctx;
#endif

    // 3. Copy the tree as a last resort (costs disk, but always works).
    return copy_navhal_tree(target, dest);
}

bool copy_navhal_tree(const fs::path& target, const fs::path& dest) {
    std::error_code cec;
    fs::copy(target, dest,
             fs::copy_options::recursive | fs::copy_options::copy_symlinks, cec);
    if (cec) {
        // A half-made copy has no marker, so later builds would take it for the
        // user's own NavHAL and leave it broken. Leave nothing behind.
        std::error_code rec;
        fs::remove_all(dest, rec);
        return false;
    }
    // Mark the copy as nav's own, so a later build may replace it.
    std::ofstream(dest / kManagedMarker) << target.generic_string() << "\n";
    return true;
}

} // namespace nav::core
