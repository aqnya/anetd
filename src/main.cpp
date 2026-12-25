#include "log.hpp"
#include "paths.hpp"
#include "rules.hpp"
#include "session.hpp"

#include <atomic>
#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <string>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/xattr.h>
#include <condition_variable>
#include <mutex>
#include <poll.h>
#include <queue>
#include <thread>
#include <unistd.h>

std::atomic<ino_t> g_proxy_inode{0};
std::atomic<int> g_wake_write_fd{-1};

namespace {

constexpr int kAidInet = 3003;
constexpr int kWorkerCount = 16;

// Async-signal-safe copies used by the cleanup handler.
const char kProxySocketC[] = "/dev/socket/dnsproxyd";
const char kRealSocketC[] = "/dev/socket/dnsproxyd_real";
const char kPidFileC[] = "/data/adb/anetd/anetd.pid";
volatile sig_atomic_t g_socket_renamed = 0;
std::atomic<int> g_listen_fd{-1};

void on_terminate(int) {
    if (g_socket_renamed) {
        unlink(kProxySocketC);
        rename(kRealSocketC, kProxySocketC);
    }
    unlink(kPidFileC);
    _exit(0);
}

void setup_signals() {
    struct sigaction sa {};
    sa.sa_handler = SIG_IGN;
    sigaction(SIGPIPE, &sa, nullptr);

    sa.sa_handler = on_terminate;
    sigaction(SIGINT, &sa, nullptr);
    sigaction(SIGTERM, &sa, nullptr);
}

bool mkdir_p(const std::string& path, mode_t mode) {
    if (path.empty()) return false;
    std::string cur;
    size_t i = 0;
    if (path[0] == '/') {
        cur = "/";
        i = 1;
    }
    while (i <= path.size()) {
        size_t slash = path.find('/', i);
        std::string part = path.substr(
            i, slash == std::string::npos ? std::string::npos : slash - i);
        if (!part.empty()) {
            if (!cur.empty() && cur.back() != '/') cur.push_back('/');
            cur += part;
            if (mkdir(cur.c_str(), mode) != 0 && errno != EEXIST) return false;
        }
        if (slash == std::string::npos) break;
        i = slash + 1;
    }
    return true;
}

void restore_original_socket() {
    if (g_socket_renamed) {
        unlink(paths::kProxySocket);
        if (rename(paths::kRealSocket, paths::kProxySocket) == 0) {
            g_socket_renamed = 0;
        } else {
            LOG_ERROR("failed to restore %s: %s", paths::kProxySocket, std::strerror(errno));
        }
    }
}

void daemonize() {
    pid_t pid = fork();
    if (pid < 0) {
        LOG_ERROR("fork failed: %s", std::strerror(errno));
        std::exit(1);
    }
    if (pid > 0) _exit(0);

    if (setsid() < 0) _exit(1);

    pid = fork();
    if (pid < 0) _exit(1);
    if (pid > 0) _exit(0);

    umask(0);
    if (chdir("/") != 0) { /* not fatal */ }

    int log_fd = open(paths::kLogFile, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
    if (log_fd < 0) _exit(1);
    dup2(log_fd, STDOUT_FILENO);
    dup2(log_fd, STDERR_FILENO);
    if (log_fd > STDERR_FILENO) close(log_fd);

    int null_fd = open("/dev/null", O_RDONLY | O_CLOEXEC);
    if (null_fd >= 0) {
        dup2(null_fd, STDIN_FILENO);
        if (null_fd > STDERR_FILENO) close(null_fd);
    }
}

void write_pid_file() {
    int fd = open(paths::kPidFile, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) {
        LOG_WARN("cannot write pid file %s: %s", paths::kPidFile, std::strerror(errno));
        return;
    }
    char buf[32];
    int len = snprintf(buf, sizeof(buf), "%d\n", static_cast<int>(getpid()));
    if (len > 0) {
        ssize_t ignored = write(fd, buf, static_cast<size_t>(len));
        (void)ignored;
    }
    close(fd);
}

int acquire_lock() {
    int fd = open(paths::kLockFile, O_RDWR | O_CREAT | O_CLOEXEC, 0644);
    if (fd < 0) {
        LOG_ERROR("cannot open lock file %s: %s", paths::kLockFile, std::strerror(errno));
        return -1;
    }
    if (flock(fd, LOCK_EX | LOCK_NB) != 0) {
        LOG_ERROR("another anetd instance is already running (%s)", std::strerror(errno));
        close(fd);
        return -1;
    }
    return fd;  // held for process lifetime
}

void print_help(const char* argv0) {
    std::printf(
        "Usage: %s [--rules <PATH>] [--standalone]\n"
        "\n"
        "Options:\n"
        "  -r, --rules <PATH>   Rule file or directory, comma-separated (default: %s)\n"
        "  -s, --standalone     Run as a background daemon, logging to %s\n"
        "  -h, --help           Print this help\n"
        "\n"
        "Socket hijack mode: renames %s to %s,\n"
        "binds the original path and filters dnsproxyd traffic.\n",
        argv0, paths::kDefaultRules, paths::kLogFile, paths::kProxySocket, paths::kRealSocket);
}

bool wait_for_proxy_socket() {
    bool logged = false;
    for (;;) {
        if (access(paths::kProxySocket, F_OK) == 0) return true;
        if (access(paths::kRealSocket, F_OK) == 0) return true;
        if (!logged) {
            LOG_INFO("waiting for %s to appear...", paths::kProxySocket);
            logged = true;
        }
        usleep(100 * 1000);
    }
}

// Returns the listening socket fd, or -1 on failure.
int hijack_socket() {
    if (!wait_for_proxy_socket()) return -1;

    if (access(paths::kRealSocket, F_OK) == 0) {
        // Previous instance crashed while holding the renamed real socket.
        // The lock guarantees no live instance exists, so any proxy path is stale.
        unlink(paths::kProxySocket);
        LOG_INFO("using existing %s", paths::kRealSocket);
    } else {
        if (rename(paths::kProxySocket, paths::kRealSocket) != 0) {
            LOG_ERROR("failed to rename %s -> %s: %s", paths::kProxySocket,
                      paths::kRealSocket, std::strerror(errno));
            return -1;
        }
    }
    // The original netd socket now lives at kRealSocket; always restore it on exit.
    g_socket_renamed = 1;

    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        LOG_ERROR("socket failed: %s", std::strerror(errno));
        restore_original_socket();
        return -1;
    }

    struct sockaddr_un addr {};
    addr.sun_family = AF_UNIX;
    std::strncpy(addr.sun_path, paths::kProxySocket, sizeof(addr.sun_path) - 1);
    if (bind(fd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) != 0) {
        LOG_ERROR("bind %s failed: %s", paths::kProxySocket, std::strerror(errno));
        close(fd);
        restore_original_socket();
        return -1;
    }

    if (chown(paths::kProxySocket, 0, kAidInet) != 0) {
        LOG_WARN("chown %s failed: %s", paths::kProxySocket, std::strerror(errno));
    }
    if (chmod(paths::kProxySocket, 0660) != 0) {
        LOG_WARN("chmod %s failed: %s", paths::kProxySocket, std::strerror(errno));
    }
    const char* secontext = "u:object_r:dnsproxyd_socket:s0";
    if (setxattr(paths::kProxySocket, "security.selinux", secontext,
                 std::strlen(secontext), 0) != 0) {
        LOG_WARN("setxattr security.selinux failed: %s", std::strerror(errno));
    }

    if (listen(fd, 128) != 0) {
        LOG_ERROR("listen failed: %s", std::strerror(errno));
        close(fd);
        unlink(paths::kProxySocket);
        restore_original_socket();
        return -1;
    }

    int flags = fcntl(fd, F_GETFL, 0);
    if (flags >= 0) fcntl(fd, F_SETFL, flags | O_NONBLOCK);

    struct stat st{};
    if (fstat(fd, &st) == 0) g_proxy_inode.store(st.st_ino);
    LOG_INFO("listening on %s -> %s", paths::kProxySocket, paths::kRealSocket);
    return fd;
}

void wake_accept_loop() {
    int fd = g_wake_write_fd.load();
    if (fd < 0) return;
    const char b = 1;
    ssize_t ignored = write(fd, &b, 1);
    (void)ignored;
}

}  // namespace

static std::mutex g_rehijack_mu;

void trigger_rehijack() {
    std::lock_guard<std::mutex> lk(g_rehijack_mu);
    auto upstream_alive = []() {
        int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        if (fd < 0) return false;
        struct sockaddr_un addr{};
        addr.sun_family = AF_UNIX;
        std::strncpy(addr.sun_path, paths::kRealSocket, sizeof(addr.sun_path) - 1);
        bool ok = (connect(fd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) == 0);
        close(fd);
        return ok;
    };
    if (upstream_alive()) return;  // nothing to do
    LOG_WARN("[rehijack] upstream dead, re-hijacking");
    int old = g_listen_fd.exchange(-1);
    if (old >= 0) close(old);
    unlink(paths::kRealSocket);
    int fd = hijack_socket();
    if (fd >= 0) {
        g_listen_fd.store(fd);
        struct stat st{};
        if (fstat(fd, &st) == 0) g_proxy_inode.store(st.st_ino);
    } else {
        LOG_ERROR("[rehijack] failed");
    }
    wake_accept_loop();
}

int main(int argc, char** argv) {
    std::string rules_path = paths::kDefaultRules;
    bool standalone = false;

    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "-h" || arg == "--help") {
            print_help(argv[0]);
            return 0;
        } else if (arg == "-s" || arg == "--standalone") {
            standalone = true;
        } else if (arg == "-r" || arg == "--rules") {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "error: %s requires a value\n", arg.c_str());
                return 1;
            }
            rules_path = argv[++i];
        } else if (arg.rfind("--rules=", 0) == 0) {
            rules_path = arg.substr(8);
        } else if (arg.rfind("-r=", 0) == 0) {
            rules_path = arg.substr(3);
        } else {
            std::fprintf(stderr, "error: unknown argument: %s\n", arg.c_str());
            print_help(argv[0]);
            return 1;
        }
    }

    if (!mkdir_p(paths::kLogDir, 0755)) {
        LOG_WARN("cannot create %s: %s", paths::kLogDir, std::strerror(errno));
    }

    // Hold the single-instance lock before daemonizing so the lock survives fork.
    int lock_fd = acquire_lock();
    if (lock_fd < 0) return 1;
    (void)lock_fd;

    if (standalone) {
        daemonize();
    }
    write_pid_file();
    setup_signals();

    LOG_INFO("anetd (C++) starting, pid=%d, rules=%s", static_cast<int>(getpid()),
             rules_path.c_str());

    auto store = std::make_shared<RuleStore>(load_rules(rules_path));
    start_rules_watcher(rules_path, store.get());

    int listen_fd = hijack_socket();
    if (listen_fd < 0) {
        LOG_ERROR("failed to hijack dnsproxyd socket");
        unlink(paths::kPidFile);
        return 1;
    }
    g_listen_fd.store(listen_fd);

    // Small fixed thread pool avoids per-query thread creation overhead.
    std::mutex qmu;
    std::condition_variable qcv;
    std::queue<int> q;
    bool stop_pool = false;
    auto worker = [&]() {
        for (;;) {
            int cfd;
            {
                std::unique_lock<std::mutex> lk(qmu);
                qcv.wait(lk, [&] { return stop_pool || !q.empty(); });
                if (stop_pool && q.empty()) return;
                cfd = q.front();
                q.pop();
            }
            auto rules = store->get();
            handle_client(cfd, *rules);
            close(cfd);
        }
    };
    std::vector<std::thread> workers;
    for (int i = 0; i < kWorkerCount; ++i) workers.emplace_back(worker);

    int wake_fds[2] = {-1, -1};
    if (pipe2(wake_fds, O_CLOEXEC | O_NONBLOCK) != 0) {
        LOG_WARN("wake pipe failed: %s", std::strerror(errno));
        wake_fds[0] = wake_fds[1] = -1;
    } else {
        g_wake_write_fd.store(wake_fds[1]);
    }

    auto drain_wake = [&]() {
        char buf[64];
        while (read(wake_fds[0], buf, sizeof(buf)) > 0) {}
    };

    for (;;) {
        int lfd = g_listen_fd.load();
        struct pollfd pfds[2];
        nfds_t nfds = 0;
        int lfd_idx = -1;
        if (lfd >= 0) {
            lfd_idx = static_cast<int>(nfds);
            pfds[nfds++] = {lfd, POLLIN, 0};
        }
        int wake_idx = -1;
        if (wake_fds[0] >= 0) {
            wake_idx = static_cast<int>(nfds);
            pfds[nfds++] = {wake_fds[0], POLLIN, 0};
        }

        // poll() may keep waiting on an fd closed by rehijack, so wake it via
        // the pipe whenever the listener changes.
        int pr = poll(pfds, nfds, lfd >= 0 ? -1 : 1000);
        if (pr < 0) {
            if (errno == EINTR) continue;
            LOG_ERROR("poll failed: %s", std::strerror(errno));
            usleep(10 * 1000);
            continue;
        }
        if (wake_idx >= 0 && (pfds[wake_idx].revents & POLLIN)) {
            drain_wake();
            continue;
        }
        if (lfd_idx < 0 || pr == 0) continue;
        if (!(pfds[lfd_idx].revents & POLLIN)) {
            if (pfds[lfd_idx].revents & (POLLERR | POLLHUP | POLLNVAL)) {
                usleep(10 * 1000);  // stale listener; reload on next loop
            }
            continue;
        }

        int client_fd = accept4(lfd, nullptr, nullptr, SOCK_CLOEXEC);
        if (client_fd < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) continue;
            if (errno == EBADF || errno == EINVAL || errno == ENOTSOCK ||
                errno == ECONNABORTED) {
                continue;  // listener swapped; reload g_listen_fd
            }
            LOG_ERROR("accept failed: %s", std::strerror(errno));
            usleep(10 * 1000);
            continue;
        }
        {
            std::lock_guard<std::mutex> lk(qmu);
            q.push(client_fd);
        }
        qcv.notify_one();
    }
    return 0;
}
