#pragma once

#include "rules.hpp"

// Handles one connected dnsproxyd client: reads the NUL-terminated command,
// blocks matching names locally, or transparently relays to the real netd.
void handle_client(int client_fd, const RuleSet& rules);
