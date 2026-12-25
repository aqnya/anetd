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

std::string to_lower_ascii(std::string s) {
    for (char& c : s) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return s;
}

static std::string trim(const std::string& s) {
    size_t begin = 0;
    while (begin < s.size() && std::isspace(static_cast<unsigned char>(s[begin]))) ++begin;
    size_t end = s.size();
    while (end > begin && std::isspace(static_cast<unsigned char>(s[end - 1]))) --end;
    return s.substr(begin, end - begin);
}

std::string normalize_hostname(std::string_view hostname) {
    size_t begin = 0;
    while (begin < hostname.size() && std::isspace(static_cast<unsigned char>(hostname[begin]))) ++begin;
    size_t end = hostname.size();
    while (end > begin && std::isspace(static_cast<unsigned char>(hostname[end - 1]))) --end;
    while (end > begin && hostname[end - 1] == '.') --end;
    std::string h;
    h.reserve(end - begin);
    for (size_t i = begin; i < end; ++i) {
        char c = hostname[i];
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
        h.push_back(c);
    }
    return h;
}

std::optional<std::string> extract_domain_from_rule(const std::string& rule) {
    if (rule.rfind("||", 0) != 0) return std::nullopt;
    std::string body = rule.substr(2);

    std::string domain_part;
    size_t caret = body.find('^');
    if (caret != std::string::npos) {
        domain_part = body.substr(0, caret);
    } else {
        if (!body.empty() && body[0] == '$') return std::nullopt;
        if (body.find('#') != std::string::npos) return std::nullopt;
        size_t dollar = body.find('$');
        domain_part = body.substr(0, dollar);
    }

    if (domain_part.empty() || domain_part[0] == '$') return std::nullopt;
    if (domain_part.find('/') != std::string::npos ||
        domain_part.find('#') != std::string::npos) {
        return std::nullopt;
    }

    size_t first_non_star = domain_part.find_first_not_of('*');
    if (first_non_star == std::string::npos) return std::nullopt;
    std::string domain = domain_part.substr(first_non_star);
    if (!domain.empty() && domain[0] == '.') domain.erase(0, 1);
    while (!domain.empty() && domain.back() == '.') domain.pop_back();
    domain = to_lower_ascii(domain);
    if (domain.empty() || domain == "*") return std::nullopt;
    return domain;
}

static bool contains_suffix(const std::vector<std::string>& rules, std::string_view host) {
    size_t start = 0;
    while (start < host.size()) {
        std::string_view suffix(host.data() + start, host.size() - start);
        auto it = std::lower_bound(rules.begin(), rules.end(), suffix,
            [](std::string_view a, std::string_view b) { return a < b; });
        if (it != rules.end() && std::string_view(*it) == suffix) return true;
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
    if (!contains_suffix(block, host)) return false;
    if (allow.empty()) return true;
    return !contains_suffix(allow, host);
}

RuleSet RuleSet::from_lines(const std::vector<std::string>& lines) {
    RuleSet rs;
    for (const std::string& original : lines) {
        std::string line = trim(original);
        if (line.empty() || line[0] == '!' || line[0] == '[') continue;

        bool exception = false;
        if (line.rfind("@@", 0) == 0) {
            exception = true;
            line = line.substr(2);
            // Exception rules with $options (e.g. @@||ad.com^$domain=site.com)
            // are scoped to page contexts that a DNS proxy cannot see. Treating
            // them as global allow rules would whitelist the ad domain outright.
            if (line.find('$') != std::string::npos) continue;
        }
        auto domain = extract_domain_from_rule(line);
        if (!domain) continue;
        if (exception) {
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
