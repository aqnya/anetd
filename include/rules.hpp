#pragma once

#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

struct DomainHashIndex {
    std::vector<uint32_t> slots;  // index + 1; 0 means empty
    size_t mask = 0;

    void build(const std::vector<std::string>& domains);
    bool contains(const std::vector<std::string>& domains, std::string_view domain) const;
};

struct RuleSet {
    std::vector<std::string> block;
    std::vector<std::string> allow;
    DomainHashIndex block_index;
    DomainHashIndex allow_index;

    // Returns true when the hostname is covered by a block rule and not by an
    // allow (exception) rule.
    bool is_blocked(std::string_view hostname) const;

    size_t block_count() const { return block.size(); }
    size_t allow_count() const { return allow.size(); }

    static RuleSet from_lines(const std::vector<std::string>& lines);
};

// Thread-safe, atomically swappable rule set for hot reload.
class RuleStore {
public:
    explicit RuleStore(std::shared_ptr<const RuleSet> initial);
    std::shared_ptr<const RuleSet> get() const;
    void set(std::shared_ptr<const RuleSet> next);

private:
    mutable std::mutex mu_;
    std::shared_ptr<const RuleSet> rules_;
};

// Custom rule format: `domain` blocks it and its subdomains, `!domain` allows
// them, `#` starts a comment. Domains are case-insensitive, trailing dots are
// ignored, and wildcard/option syntax is intentionally not supported.

// path_spec is a comma-separated list of rule files or directories.
std::shared_ptr<const RuleSet> load_rules(const std::string& path_spec);

// Watches rule files/directories with inotify and hot-reloads on changes.
void start_rules_watcher(const std::string& path_spec, RuleStore* store);
