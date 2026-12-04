#include "nav/core/cache.hpp"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <system_error>

namespace fs = std::filesystem;

namespace nav::core {

namespace {

const char* getenv_nonempty(const char* key) {
    const char* v = std::getenv(key);
    return (v && v[0] != '\0') ? v : nullptr;
}

} // namespace

fs::path nav_home_base() {
    if (const char* nav_home = getenv_nonempty("NAV_HOME")) {
        return fs::path(nav_home);
    }
    if (const char* home = getenv_nonempty("HOME")) {
        return fs::path(home) / ".nav";
    }
#ifdef _WIN32
    if (const char* up = getenv_nonempty("USERPROFILE")) {
        return fs::path(up) / ".nav";
    }
#endif
    return fs::path(".nav");
}

fs::path cache_root() {
    return nav_home_base() / "packages";
}

fs::path navhal_cache_dir(const std::string& ref) {
    return nav_home_base() / "navhal" / ref;
}

bool navhal_is_cached(const fs::path& dir) {
    return is_installed(dir);
}

namespace {
std::string sanitize_token(std::string s) {
    for (char& c : s)
        if (!(std::isalnum(static_cast<unsigned char>(c)) || c == '-' || c == '_' || c == '.'))
            c = '_';
    if (s.empty()) s = "repo";
    return s;
}
} // namespace

std::string repo_slug(const std::string& url) {
    // Final path component, minus a trailing ".git".
    std::string tail = url;
    while (!tail.empty() && (tail.back() == '/' || tail.back() == '\\')) tail.pop_back();
    if (auto slash = tail.find_last_of("/\\"); slash != std::string::npos)
        tail = tail.substr(slash + 1);
    if (tail.size() >= 4 && tail.compare(tail.size() - 4, 4, ".git") == 0)
        tail.resize(tail.size() - 4);
    return sanitize_token(tail);
}

fs::path git_cache_dir(const std::string& url, const std::string& ref) {
    const std::string ref_key = ref.empty() ? "default" : sanitize_token(ref);
    return nav_home_base() / "deps" / repo_slug(url) / ref_key;
}

fs::path navhal_commit_dir(const std::string& url, const std::string& commit) {
    return nav_home_base() / "navhal" / "commits" / repo_slug(url) / commit;
}

fs::path package_dir(const fs::path& root, const std::string& name,
                     const std::string& version, const std::string& sha256) {
    const std::string sha12 = sha256.substr(0, std::min<std::size_t>(12, sha256.size()));
    return root / (name + "-" + version + "-" + sha12);
}

fs::path install_marker(const fs::path& package_dir) {
    return package_dir / ".nav-ok";
}

bool is_installed(const fs::path& package_dir) {
    std::error_code ec;
    return fs::exists(package_dir, ec) && fs::exists(install_marker(package_dir), ec);
}

void remove_tree(const fs::path& path) {
    std::error_code ec;
    fs::remove_all(path, ec);
    if (!ec) return;
    // Clear the read-only bit of the directory, then of each entry as it is
    // met, directories before their contents are read or unlinked.
    const auto make_writable = [](const fs::path& p, bool dir) {
        std::error_code pec;
        if (fs::is_symlink(p, pec)) return;
        fs::permissions(p, dir ? fs::perms::owner_all : fs::perms::owner_read | fs::perms::owner_write,
                        fs::perm_options::add, pec);
    };
    if (fs::is_directory(path, ec)) make_writable(path, true);
    std::error_code wec;
    for (fs::recursive_directory_iterator it(path, fs::directory_options::skip_permission_denied, wec), end;
         !wec && it != end; it.increment(wec))
        make_writable(it->path(), it->is_directory(wec));
    ec.clear();
    fs::remove_all(path, ec);
}

} // namespace nav::core
