#include "session.hpp"

#include "dns.hpp"
#include "log.hpp"
#include "paths.hpp"

extern std::atomic<ino_t> g_proxy_inode;
extern void trigger_rehijack();

#include <cerrno>
#include <cctype>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <atomic>
#include <poll.h>
#include <string>
#include <sys/stat.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include <vector>

namespace {

constexpr size_t kMaxCmdLine = 8192;
constexpr int kReadCmdTimeoutMs = 5000;
// Long enough for slow multi-server DNS lookups; bounds leaked workers.
constexpr int kRelayIdleTimeoutMs = 120000;
// Once netd has replied, a stuck client should not pin a worker for 2 minutes.
constexpr int kRelayPostResponseTimeoutMs = 2000;

bool send_all(int fd, const uint8_t* data, size_t len) {
    size_t sent = 0;
    while (sent < len) {
        ssize_t n = send(fd, data + sent, len - sent, MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (n == 0) return false;
        sent += static_cast<size_t>(n);
    }
    return true;
}

bool send_all(int fd, const std::vector<uint8_t>& data) {
    return send_all(fd, data.data(), data.size());
}

// Reads until NUL terminator or EOF, enforcing kMaxCmdLine.
bool read_cmd_line(int fd, std::vector<uint8_t>& raw) {
    raw.clear();
    raw.reserve(128);
    char buf[512];
    while (raw.size() < kMaxCmdLine) {
        struct pollfd pfd { fd, POLLIN, 0 };
        int pr;
        do {
            pr = poll(&pfd, 1, kReadCmdTimeoutMs);
        } while (pr < 0 && errno == EINTR);
        if (pr == 0) {
            LOG_DEBUG("[client] fd=%d read timeout after %d ms", fd, kReadCmdTimeoutMs);
            return false;
        }
        if (pr < 0) {
            LOG_DEBUG("[client] fd=%d poll failed: %s", fd, std::strerror(errno));
            return false;
        }
        size_t want = std::min(sizeof(buf), kMaxCmdLine - raw.size());
        ssize_t n = recv(fd, buf, want, 0);
        if (n == 0) {
            LOG_DEBUG("[client] fd=%d EOF after %zu bytes", fd, raw.size());
            return !raw.empty();  // EOF
        }
        if (n < 0) {
            if (errno == EINTR) continue;
            LOG_DEBUG("[client] fd=%d recv failed: %s", fd, std::strerror(errno));
            return false;
        }
        for (ssize_t i = 0; i < n; ++i) {
            if (buf[i] == 0) return true;
            raw.push_back(static_cast<uint8_t>(buf[i]));
            if (raw.size() >= kMaxCmdLine) {
                LOG_WARN("[client] command line too long (max %zu)", kMaxCmdLine);
                return false;
            }
        }
    }
    LOG_WARN("[client] command line too long (max %zu)", kMaxCmdLine);
    return false;
}

static inline bool ieq(char a, char b) {
    if (a >= 'A' && a <= 'Z') a = static_cast<char>(a - 'A' + 'a');
    if (b >= 'A' && b <= 'Z') b = static_cast<char>(b - 'A' + 'a');
    return a == b;
}
static bool ieq_sv(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) if (!ieq(a[i], b[i])) return false;
    return true;
}

std::vector<std::string_view> split_whitespace(std::string_view s) {
    std::vector<std::string_view> tokens;
    size_t i = 0;
    while (i < s.size()) {
        while (i < s.size() && std::isspace(static_cast<unsigned char>(s[i]))) ++i;
        if (i >= s.size()) break;
        size_t start = i;
        while (i < s.size() && !std::isspace(static_cast<unsigned char>(s[i]))) ++i;
        tokens.emplace_back(s.data() + start, i - start);
    }
    return tokens;
}

bool parse_int(std::string_view s, long long& out) {
    if (s.empty()) return false;
    char buf[32];
    if (s.size() >= sizeof(buf)) return false;
    memcpy(buf, s.data(), s.size());
    buf[s.size()] = 0;
    errno = 0;
    char* end = nullptr;
    long long v = std::strtoll(buf, &end, 10);
    if (errno != 0 || end == buf || *end != '\0') return false;
    out = v;
    return true;
}

bool parse_all_ints(const std::vector<std::string_view>& tokens, size_t first, size_t count) {
    for (size_t i = first; i < first + count && i < tokens.size(); ++i) {
        long long v = 0;
        if (!parse_int(tokens[i], v)) return false;
    }
    return true;
}

// Poll-based bidirectional relay between client and netd.
void relay(int client_fd, int netd_fd) {
    bool client_eof = false;
    bool netd_sent_data = false;
    LOG_DEBUG("[relay] start client_fd=%d netd_fd=%d", client_fd, netd_fd);
    for (;;) {
        struct pollfd fds[2];
        nfds_t nfds = 0;
        int client_idx = -1;
        if (!client_eof) {
            client_idx = static_cast<int>(nfds);
            fds[nfds++] = {client_fd, POLLIN, 0};
        }
        int netd_idx = static_cast<int>(nfds);
        fds[nfds++] = {netd_fd, POLLIN, 0};

        int timeout = netd_sent_data ? kRelayPostResponseTimeoutMs : kRelayIdleTimeoutMs;
        int pr = poll(fds, nfds, timeout);
        if (pr < 0) {
            if (errno == EINTR) continue;
            LOG_DEBUG("[relay] poll failed client_fd=%d netd_fd=%d: %s",
                      client_fd, netd_fd, std::strerror(errno));
            return;
        }
        if (pr == 0) {
            if (netd_sent_data) {
                LOG_DEBUG("[relay] post-response timeout after %d ms client_fd=%d netd_fd=%d",
                          kRelayPostResponseTimeoutMs, client_fd, netd_fd);
                shutdown(client_fd, SHUT_WR);
            } else {
                LOG_DEBUG("[relay] idle timeout after %d ms client_fd=%d netd_fd=%d",
                          kRelayIdleTimeoutMs, client_fd, netd_fd);
            }
            return;
        }

        uint8_t buf[8192];

        if (client_idx >= 0 && (fds[client_idx].revents & (POLLIN | POLLHUP | POLLERR))) {
            ssize_t n = recv(client_fd, buf, sizeof(buf), 0);
            if (n > 0) {
                LOG_DEBUG("[relay] client->netd %zd bytes", n);
                if (!send_all(netd_fd, buf, static_cast<size_t>(n))) {
                    LOG_DEBUG("[relay] send to netd failed: %s", std::strerror(errno));
                    return;
                }
            } else if (n == 0) {
                LOG_DEBUG("[relay] client EOF");
                client_eof = true;
                shutdown(netd_fd, SHUT_WR);
            } else if (errno != EINTR) {
                LOG_DEBUG("[relay] client recv failed: %s", std::strerror(errno));
                return;
            }
        }

        if (fds[netd_idx].revents & (POLLIN | POLLHUP | POLLERR)) {
            ssize_t n = recv(netd_fd, buf, sizeof(buf), 0);
            if (n > 0) {
                LOG_DEBUG("[relay] netd->client %zd bytes", n);
                netd_sent_data = true;
                if (!send_all(client_fd, buf, static_cast<size_t>(n))) {
                    LOG_DEBUG("[relay] send to client failed: %s", std::strerror(errno));
                    return;
                }
            } else if (n == 0) {
                LOG_DEBUG("[relay] netd EOF");
                shutdown(client_fd, SHUT_WR);
                return;
            } else if (errno != EINTR) {
                LOG_DEBUG("[relay] netd recv failed: %s", std::strerror(errno));
                return;
            }
        }
    }
}

void forward_to_netd(int client_fd, const std::vector<uint8_t>& raw_cmd) {
    LOG_DEBUG("[netd] forwarding %zu bytes for client_fd=%d", raw_cmd.size(), client_fd);
    int netd_fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (netd_fd < 0) {
        LOG_ERROR("[netd] socket failed: %s", std::strerror(errno));
        return;
    }

    auto try_connect = [&](const char* path) -> bool {
        struct sockaddr_un a{};
        a.sun_family = AF_UNIX;
        std::strncpy(a.sun_path, path, sizeof(a.sun_path) - 1);
        int r;
        do {
            r = connect(netd_fd, reinterpret_cast<struct sockaddr*>(&a), sizeof(a));
        } while (r < 0 && errno == EINTR);
        return r == 0;
    };

    if (!try_connect(paths::kRealSocket)) {
        LOG_WARN("[netd] connect %s failed: %s", paths::kRealSocket, std::strerror(errno));
        trigger_rehijack();
        // Retry after re-hijack.
        if (!try_connect(paths::kRealSocket)) {
            LOG_DEBUG("[netd] retry connect %s failed: %s",
                      paths::kRealSocket, std::strerror(errno));
            struct stat st{};
            bool is_ours = (stat(paths::kProxySocket, &st) == 0 &&
                            st.st_ino == g_proxy_inode.load());
            if (!is_ours && try_connect(paths::kProxySocket)) {
                LOG_INFO("[netd] fell back to %s", paths::kProxySocket);
            } else {
                LOG_ERROR("[netd] no usable upstream socket");
                close(netd_fd);
                return;
            }
        }
    } else {
        LOG_DEBUG("[netd] connected to %s (fd=%d)", paths::kRealSocket, netd_fd);
    }

    if (!send_all(netd_fd, raw_cmd.data(), raw_cmd.size())) {
        LOG_WARN("[netd] send failed: %s", std::strerror(errno));
        close(netd_fd);
        return;
    }
    const uint8_t nul = 0;
    if (!send_all(netd_fd, &nul, 1)) {
        LOG_WARN("[netd] send failed: %s", std::strerror(errno));
        close(netd_fd);
        return;
    }
    LOG_DEBUG("[netd] sent command + NUL to fd=%d", netd_fd);

    relay(client_fd, netd_fd);
    LOG_DEBUG("[relay] done client_fd=%d netd_fd=%d", client_fd, netd_fd);
    close(netd_fd);
}

}  // namespace

void handle_client(int client_fd, const RuleSet& rules) {
    std::vector<uint8_t> raw;
    if (!read_cmd_line(client_fd, raw)) {
        LOG_DEBUG("[client] fd=%d no command, closing", client_fd);
        return;
    }
    LOG_DEBUG("[client] fd=%d command len=%zu", client_fd, raw.size());

    std::string_view cmd(raw.empty() ? "" : reinterpret_cast<const char*>(raw.data()), raw.size());
    std::vector<std::string_view> tokens = split_whitespace(cmd);
    std::string_view cmd_name = tokens.empty() ? std::string_view() : tokens[0];

    bool has_host = false;
    bool is_resnsend = false;
    std::string hostname;
    std::vector<uint8_t> raw_dns_query;

    if (ieq_sv(cmd_name, "getaddrinfo")) {
        // getaddrinfo <hostname> <servname> <flags> <family> <socktype> <protocol> <netid>
        if (tokens.size() == 8 && parse_all_ints(tokens, 3, 5)) {
            hostname = (tokens[1] == "^") ? std::string() : std::string(tokens[1]);
            has_host = true;
        }
    } else if (ieq_sv(cmd_name, "gethostbyname")) {
        // gethostbyname <netid> <hostname> [af]
        if (tokens.size() >= 3) {
            hostname = std::string(tokens[2]);
            has_host = true;
        }
    } else if (ieq_sv(cmd_name, "resnsend")) {
        // resnsend <netid> <flags> <base64-dns-query>
        if (tokens.size() >= 4) {
            auto decoded = dnsproto::base64_decode(std::string(tokens[3]));
            if (decoded) {
                auto qname = dnsproto::parse_query_name(*decoded);
                if (qname) {
                    hostname = *qname;
                    raw_dns_query = std::move(*decoded);
                    has_host = true;
                    is_resnsend = true;
                }
            }
        }
    }

    LOG_DEBUG("[client] fd=%d cmd=%.*s tokens=%zu host=%s parsed=%d resnsend=%d",
              client_fd, static_cast<int>(cmd_name.size()), cmd_name.data(),
              tokens.size(), has_host ? hostname.c_str() : "-", has_host ? 1 : 0,
              is_resnsend ? 1 : 0);

    if (has_host && rules.is_blocked(hostname)) {
        std::vector<uint8_t> reply = is_resnsend
            ? dnsproto::build_raw_block_reply(raw_dns_query)
            : dnsproto::build_addrinfo_failed();
        if (send_all(client_fd, reply)) {
            LOG_DEBUG("[BLOCKED] %s (%.*s)", hostname.c_str(), (int)cmd_name.size(), cmd_name.data());
            LOG_DEBUG("[client] fd=%d sent blocked reply %zu bytes", client_fd, reply.size());
        } else {
            LOG_DEBUG("[client] fd=%d send blocked reply failed: %s",
                      client_fd, std::strerror(errno));
        }
        return;
    }

    forward_to_netd(client_fd, raw);
}
