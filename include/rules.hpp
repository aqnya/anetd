#pragma once

#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

struct RuleSet {
    std::vector<std::string> block;
    std::vector<std::string> allow;

    // Returns true when the hostname is covered by a block rule and not by an
    // allow (exception) rule.
    bool is_blocked(const std::string& hostname) const;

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

std::string to_lower_ascii(std::string s);
std::string normalize_hostname(const std::string& hostname);

// Parses an Adblock `||domain^` / `@@||domain^` rule; ignores everything else.
std::optional<std::string> extract_domain_from_rule(const std::string& rule);

// path_spec is a comma-separated list of rule files or directories.
std::shared_ptr<const RuleSet> load_rules(const std::string& path_spec);

// Watches rule files/directories with inotify and hot-reloads on changes.
void start_rules_watcher(const std::string& path_spec, RuleStore* store);
