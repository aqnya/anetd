#include "rules.hpp"

#include "log.hpp"

#include <algorithm>
#include <cerrno>
#include <cctype>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <poll.h>
#include <set>
#include <string_view>
#include <sys/inotify.h>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>

namespace fs = std::filesystem;

static std::string trim(const std::string& s) {
    size_t begin = 0;
    while (begin < s.size() && std::isspace(static_cast<unsigned char>(s[begin]))) ++begin;
    size_t end = s.size();
    while (end > begin && std::isspace(static_cast<unsigned char>(s[end - 1]))) --end;
    return s.substr(begin, end - begin);
}

static uint64_t hash_domain(std::string_view s) {
    uint64_t h = 1469598103934665603ULL;
    for (unsigned char c : s) {
        h ^= c;
        h *= 1099511628211ULL;
    }
    return h;
}

void DomainHashIndex::build(const std::vector<std::string>& domains) {
    slots.clear();
    mask = 0;
    if (domains.empty()) return;
    size_t cap = 1;
    while (cap < domains.size() * 2) cap <<= 1;
    slots.assign(cap, 0);
    mask = cap - 1;
    for (uint32_t i = 0; i < domains.size(); ++i) {
        size_t pos = static_cast<size_t>(hash_domain(domains[i])) & mask;
        while (slots[pos] != 0) pos = (pos + 1) & mask;
        slots[pos] = i + 1;
    }
}

bool DomainHashIndex::contains(const std::vector<std::string>& domains,
                               std::string_view domain) const {
    if (slots.empty()) return false;
    size_t pos = static_cast<size_t>(hash_domain(domain)) & mask;
    for (;;) {
        uint32_t slot = slots[pos];
        if (slot == 0) return false;
        if (std::string_view(domains[slot - 1]) == domain) return true;
        pos = (pos + 1) & mask;
    }
}

static bool contains_suffix(const std::vector<std::string>& rules,
                            const DomainHashIndex& index,
                            std::string_view host) {
    size_t start = 0;
    while (start < host.size()) {
        std::string_view suffix(host.data() + start, host.size() - start);
        if (index.contains(rules, suffix)) return true;
        size_t dot = host.find('.', start);
        if (dot == std::string_view::npos) break;
        start = dot + 1;
    }
    return false;
}

bool RuleSet::is_blocked(std::string_view hostname) const {
    if (block.empty()) return false;
    size_t begin = 0;
    while (begin < hostname.size() && std::isspace(static_cast<unsigned char>(hostname[begin]))) ++begin;
    size_t end = hostname.size();
    while (end > begin && std::isspace(static_cast<unsigned char>(hostname[end - 1]))) --end;
    while (end > begin && hostname[end - 1] == '.') --end;
    if (begin >= end) return false;

    char buf[256];
    std::string heap;
    size_t len = end - begin;
    char* out = buf;
    if (len > sizeof(buf)) {
        heap.assign(hostname.data() + begin, len);
        out = &heap[0];
    }
    for (size_t i = 0; i < len; ++i) {
        char c = hostname[begin + i];
        out[i] = (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
    }
    std::string_view host(out, len);

    // Check block first: most queries are not blocked, so this avoids the allow scan.
    if (!contains_suffix(block, block_index, host)) return false;
    if (allow.empty()) return true;
    return !contains_suffix(allow, allow_index, host);
}

static std::optional<std::string> parse_custom_domain(std::string_view rule, bool& allow) {
    size_t begin = 0;
    while (begin < rule.size() && std::isspace(static_cast<unsigned char>(rule[begin]))) ++begin;
    size_t end = rule.size();
    while (end > begin && std::isspace(static_cast<unsigned char>(rule[end - 1]))) --end;
    if (begin >= end || rule[begin] == '#') return std::nullopt;

    allow = (rule[begin] == '!');
    if (allow) {
        ++begin;
        while (begin < end && std::isspace(static_cast<unsigned char>(rule[begin]))) ++begin;
    }
    while (end > begin && rule[end - 1] == '.') --end;
    if (begin >= end) return std::nullopt;

    std::string domain;
    domain.reserve(end - begin);
    for (size_t i = begin; i < end; ++i) {
        char c = rule[i];
        if (c >= 'A' && c <= 'Z') {
            domain.push_back(static_cast<char>(c - 'A' + 'a'));
        } else if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
                   c == '-' || c == '_' || c == '.') {
            domain.push_back(c);
        } else {
            return std::nullopt;
        }
    }
    if (domain.empty() || domain.front() == '.') return std::nullopt;
    return domain;
}

RuleSet RuleSet::from_lines(const std::vector<std::string>& lines) {
    RuleSet rs;
    for (const std::string& line : lines) {
        bool allow = false;
        auto domain = parse_custom_domain(line, allow);
        if (!domain) continue;
        if (allow) {
            rs.allow.push_back(std::move(*domain));
        } else {
            rs.block.push_back(std::move(*domain));
        }
    }

    auto dedupe = [](std::vector<std::string>& v) {
        std::sort(v.begin(), v.end());
        v.erase(std::unique(v.begin(), v.end()), v.end());
    };
    dedupe(rs.allow);
    dedupe(rs.block);

    if (!rs.allow.empty() && !rs.block.empty()) {
        std::vector<std::string> filtered;
        filtered.reserve(rs.block.size());
        for (auto& d : rs.block) {
            if (!std::binary_search(rs.allow.begin(), rs.allow.end(), d)) {
                filtered.push_back(std::move(d));
            }
        }
        rs.block = std::move(filtered);
    }
    rs.block_index.build(rs.block);
    rs.allow_index.build(rs.allow);
    return rs;
}

RuleStore::RuleStore(std::shared_ptr<const RuleSet> initial) : rules_(std::move(initial)) {}

std::shared_ptr<const RuleSet> RuleStore::get() const {
    std::lock_guard<std::mutex> lock(mu_);
    return rules_;
}

void RuleStore::set(std::shared_ptr<const RuleSet> next) {
    std::lock_guard<std::mutex> lock(mu_);
    rules_ = std::move(next);
}

static std::vector<std::string> split_paths(const std::string& path_spec) {
    std::vector<std::string> out;
    size_t start = 0;
    while (start <= path_spec.size()) {
        size_t comma = path_spec.find(',', start);
        std::string part = trim(path_spec.substr(
            start, comma == std::string::npos ? std::string::npos : comma - start));
        if (!part.empty()) out.push_back(part);
        if (comma == std::string::npos) break;
        start = comma + 1;
    }
    return out;
}

static void collect_rule_files(const std::string& path_str, std::set<std::string>& files) {
    for (const std::string& part : split_paths(path_str)) {
        std::error_code ec;
        fs::path p(part);
        if (!fs::exists(p, ec)) {
            LOG_WARN("[rules] path does not exist: %s", part.c_str());
            continue;
        }
        if (fs::is_regular_file(p, ec)) {
            files.insert(p.lexically_normal().string());
        } else if (fs::is_directory(p, ec)) {
            for (auto it = fs::recursive_directory_iterator(
                     p, fs::directory_options::skip_permission_denied, ec);
                 !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
                if (it->is_regular_file(ec)) {
                    files.insert(it->path().lexically_normal().string());
                }
            }
        }
    }
}

std::shared_ptr<const RuleSet> load_rules(const std::string& path_spec) {
    LOG_DEBUG("[rules] loading from %s", path_spec.c_str());
    std::set<std::string> files;
    collect_rule_files(path_spec, files);
    LOG_DEBUG("[rules] found %zu rule file(s)", files.size());

    if (files.empty()) {
        LOG_WARN("[rules] no rule files found for %s, using empty rule set",
                 path_spec.c_str());
        return std::make_shared<RuleSet>();
    }

    std::vector<std::string> lines;
    for (const std::string& file : files) {
        std::ifstream in(file);
        if (!in) {
            LOG_ERROR("[rules] failed to read %s: %s", file.c_str(), std::strerror(errno));
            continue;
        }
        std::string line;
        size_t count = 0;
        while (std::getline(in, line)) {
            lines.push_back(std::move(line));
            ++count;
        }
        LOG_INFO("[rules] loaded %zu lines from %s", count, file.c_str());
    }

    auto rules = std::make_shared<RuleSet>(RuleSet::from_lines(lines));
    LOG_INFO("[rules] compiled: %zu block rules, %zu allow rules",
             rules->block_count(), rules->allow_count());
    return rules;
}

static void add_watch_dirs(const std::string& path_spec, std::set<std::string>& dirs) {
    for (const std::string& part : split_paths(path_spec)) {
        fs::path p(part);
        std::error_code ec;
        if (fs::is_directory(p, ec)) {
            dirs.insert(p.lexically_normal().string());
            for (auto it = fs::recursive_directory_iterator(
                     p, fs::directory_options::skip_permission_denied, ec);
                 !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
                if (it->is_directory(ec)) dirs.insert(it->path().lexically_normal().string());
            }
        } else if (fs::exists(p, ec)) {
            std::string parent = p.parent_path().string();
            dirs.insert(parent.empty() ? "." : parent);
        } else {
            // Path may be created later: watch the nearest existing parent.
            fs::path cur = p.parent_path();
            while (!cur.empty() && !fs::exists(cur, ec)) {
                fs::path up = cur.parent_path();
                if (up == cur) break;
                cur = up;
            }
            dirs.insert(cur.empty() ? "." : cur.string());
        }
    }
}

void start_rules_watcher(const std::string& path_spec, RuleStore* store) {
    int ifd = inotify_init1(IN_CLOEXEC);
    if (ifd < 0) {
        LOG_WARN("[rules] inotify_init failed: %s; hot reload disabled", std::strerror(errno));
        return;
    }

    std::set<std::string> dirs;
    add_watch_dirs(path_spec, dirs);

    const uint32_t mask = IN_CLOSE_WRITE | IN_MOVED_TO | IN_MOVED_FROM | IN_CREATE |
                          IN_DELETE | IN_ATTRIB | IN_DELETE_SELF | IN_MOVE_SELF;
    int watched = 0;
    for (const std::string& dir : dirs) {
        if (inotify_add_watch(ifd, dir.c_str(), mask) < 0) {
            LOG_WARN("[rules] failed to watch %s: %s", dir.c_str(), std::strerror(errno));
        } else {
            LOG_DEBUG("[rules] watching %s", dir.c_str());
            ++watched;
        }
    }
    if (watched == 0) {
        LOG_WARN("[rules] no directories watched; hot reload disabled");
        close(ifd);
        return;
    }

    std::thread([ifd, store, path_spec]() {
        alignas(struct inotify_event) char buf[4096];
        for (;;) {
            ssize_t n = read(ifd, buf, sizeof(buf));
            if (n <= 0) {
                if (n < 0 && errno == EINTR) continue;
                if (n < 0) LOG_ERROR("[rules] inotify read failed: %s", std::strerror(errno));
                break;
            }
            LOG_DEBUG("[rules] inotify event (%zd bytes), reloading after debounce", n);
            // Debounce: editors and downloads often write in several chunks.
            usleep(200 * 1000);
            struct pollfd pfd { ifd, POLLIN, 0 };
            while (poll(&pfd, 1, 0) > 0 && (pfd.revents & POLLIN)) {
                n = read(ifd, buf, sizeof(buf));
                if (n <= 0) break;
            }

            auto next = load_rules(path_spec);
            store->set(next);
            LOG_INFO("[rules] hot reload complete: %zu block rules, %zu allow rules",
                     next->block_count(), next->allow_count());
        }
        close(ifd);
    }).detach();

    LOG_INFO("[rules] inotify watcher active on %d dir(s)", watched);
}
