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
#include <sys/inotify.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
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
constexpr int kWorkerCount = 4;
constexpr const char* kSocketDir = "/dev/socket";

#ifndef RENAME_EXCHANGE
#define RENAME_EXCHANGE (1 << 1)
#endif
#ifndef SYS_renameat2
#if defined(__aarch64__)
#define SYS_renameat2 276
#elif defined(__arm__)
#define SYS_renameat2 382
#elif defined(__x86_64__)
#define SYS_renameat2 316
#elif defined(__i386__)
#define SYS_renameat2 353
#endif
#endif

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

    LOG_DEBUG("daemonized pid=%d", static_cast<int>(getpid()));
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
    LOG_DEBUG("acquired lock %s (fd=%d)", paths::kLockFile, fd);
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

bool socket_alive(const char* path) {
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return false;
    struct sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    std::strncpy(addr.sun_path, path, sizeof(addr.sun_path) - 1);
    bool ok = (connect(fd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) == 0);
    close(fd);
    return ok;
}

std::string temp_socket_path() {
    char buf[64];
    snprintf(buf, sizeof(buf), "/dev/socket/dnsproxyd.anetd.%d", static_cast<int>(getpid()));
    return buf;
}

// Binds, labels and listens on a fresh path (always our unique temp path).
bool create_listener(const std::string& path, int& out_fd, ino_t& out_ino) {
    unlink(path.c_str());
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        LOG_ERROR("socket failed: %s", std::strerror(errno));
        return false;
    }

    struct sockaddr_un addr {};
    addr.sun_family = AF_UNIX;
    std::strncpy(addr.sun_path, path.c_str(), sizeof(addr.sun_path) - 1);
    if (bind(fd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) != 0) {
        LOG_ERROR("bind %s failed: %s", path.c_str(), std::strerror(errno));
        close(fd);
        return false;
    }

    if (chown(path.c_str(), 0, kAidInet) != 0) {
        LOG_WARN("chown %s failed: %s", path.c_str(), std::strerror(errno));
    }
    if (chmod(path.c_str(), 0660) != 0) {
        LOG_WARN("chmod %s failed: %s", path.c_str(), std::strerror(errno));
    }
    const char* secontext = "u:object_r:dnsproxyd_socket:s0";
    if (setxattr(path.c_str(), "security.selinux", secontext,
                 std::strlen(secontext), 0) != 0) {
        LOG_WARN("setxattr security.selinux failed: %s", std::strerror(errno));
    } else {
        LOG_DEBUG("[hijack] set selinux context %s on %s", secontext, path.c_str());
    }

    if (listen(fd, 128) != 0) {
        LOG_ERROR("listen %s failed: %s", path.c_str(), std::strerror(errno));
        close(fd);
        unlink(path.c_str());
        return false;
    }

    int flags = fcntl(fd, F_GETFL, 0);
    if (flags >= 0) fcntl(fd, F_SETFL, flags | O_NONBLOCK);

    struct stat st{};
    if (stat(path.c_str(), &st) != 0) {
        LOG_ERROR("stat %s failed: %s", path.c_str(), std::strerror(errno));
        close(fd);
        unlink(path.c_str());
        return false;
    }
    LOG_DEBUG("[hijack] temp listener %s fd=%d inode=%llu", path.c_str(), fd,
              static_cast<unsigned long long>(st.st_ino));
    out_fd = fd;
    out_ino = st.st_ino;
    return true;
}

bool rename_exchange(const std::string& a, const std::string& b) {
#ifdef SYS_renameat2
    return syscall(SYS_renameat2, AT_FDCWD, a.c_str(), AT_FDCWD, b.c_str(),
                   RENAME_EXCHANGE) == 0;
#else
    errno = ENOSYS;
    return false;
#endif
}

// Atomically replaces kProxySocket with a fresh listener. If a live foreign
// (netd) socket is at kProxySocket, it is moved to kRealSocket in the same
// swap so clients never observe a missing proxy path.
int install_proxy_listener(ino_t& out_ino) {
    std::string tmp = temp_socket_path();
    int new_fd = -1;
    ino_t new_ino = 0;
    if (!create_listener(tmp, new_fd, new_ino)) return -1;

    bool proxy_exists = access(paths::kProxySocket, F_OK) == 0;
    bool proxy_alive = proxy_exists && socket_alive(paths::kProxySocket);
    bool real_alive = socket_alive(paths::kRealSocket);
    LOG_DEBUG("[hijack] install: proxy_exists=%d proxy_alive=%d real_alive=%d",
              proxy_exists ? 1 : 0, proxy_alive ? 1 : 0, real_alive ? 1 : 0);

    // Preserve any existing proxy-path socket as upstream unless we already
    // have a definitely-live upstream. This avoids discarding init/netd's
    // socket when its listener is not accepting yet (e.g. early boot).
    if (proxy_exists && (proxy_alive || !real_alive)) {
        if (!rename_exchange(tmp, paths::kProxySocket)) {
            LOG_ERROR("[hijack] renameat2 exchange %s <-> %s failed: %s",
                      tmp.c_str(), paths::kProxySocket, std::strerror(errno));
            close(new_fd);
            unlink(tmp.c_str());
            return -1;
        }
        // tmp now points to the foreign netd socket; move it upstream.
        if (rename(tmp.c_str(), paths::kRealSocket) == 0) {
            LOG_DEBUG("[hijack] exchanged listener and moved %s -> %s",
                      paths::kProxySocket, paths::kRealSocket);
            out_ino = new_ino;
            return new_fd;
        }
        LOG_ERROR("[hijack] move upstream failed: %s", std::strerror(errno));
        rename_exchange(tmp, paths::kProxySocket);  // rollback
        close(new_fd);
        unlink(tmp.c_str());
        return -1;
    }

    // An existing live upstream is already at kRealSocket; just replace the
    // proxy path atomically with our listener.
    if (rename(tmp.c_str(), paths::kProxySocket) != 0) {
        LOG_ERROR("[hijack] rename %s -> %s failed: %s", tmp.c_str(),
                  paths::kProxySocket, std::strerror(errno));
        close(new_fd);
        unlink(tmp.c_str());
        return -1;
    }
    LOG_DEBUG("[hijack] installed listener at %s", paths::kProxySocket);
    out_ino = new_ino;
    return new_fd;
}

// Returns the listening socket fd, or -1 on failure.
int hijack_socket() {
    if (!wait_for_proxy_socket()) return -1;
    ino_t new_ino = 0;
    int fd = install_proxy_listener(new_ino);
    if (fd < 0) return -1;
    g_proxy_inode.store(new_ino);
    g_socket_renamed = 1;
    LOG_INFO("listening on %s -> %s", paths::kProxySocket, paths::kRealSocket);
    LOG_DEBUG("[hijack] listen fd=%d inode=%llu", fd,
              static_cast<unsigned long long>(new_ino));
    return fd;
}

void wake_accept_loop() {
    int fd = g_wake_write_fd.load();
    if (fd < 0) return;
    const char b = 1;
    ssize_t ignored = write(fd, &b, 1);
    (void)ignored;
}

bool proxy_path_is_ours() {
    struct stat st{};
    ino_t ino = g_proxy_inode.load();
    return ino != 0 && stat(paths::kProxySocket, &st) == 0 && st.st_ino == ino;
}

}  // namespace

static std::mutex g_rehijack_mu;

void trigger_rehijack() {
    std::lock_guard<std::mutex> lk(g_rehijack_mu);
    bool proxy_ours = proxy_path_is_ours();
    bool upstream_ok = socket_alive(paths::kRealSocket);
    LOG_DEBUG("[rehijack] check proxy_ours=%d upstream_ok=%d",
              proxy_ours ? 1 : 0, upstream_ok ? 1 : 0);

    if (proxy_ours && upstream_ok) return;  // healthy
    if (proxy_ours) {
        // Keep our listener bound while netd restarts; the socket-path watcher
        // re-hijacks as soon as netd recreates the proxy path. Do not unlink
        // kRealSocket: connect probes can fail transiently while netd is still
        // starting, and a stale path is replaced atomically on the next swap.
        LOG_WARN("[rehijack] upstream dead, waiting for netd socket");
        return;
    }

    LOG_WARN("[rehijack] proxy socket changed, re-hijacking");
    ino_t new_ino = 0;
    int fd = install_proxy_listener(new_ino);
    if (fd >= 0) {
        int old = g_listen_fd.exchange(fd);
        if (old >= 0) close(old);
        g_proxy_inode.store(new_ino);
        LOG_DEBUG("[rehijack] new listen fd=%d inode=%llu old fd=%d",
                  fd, static_cast<unsigned long long>(new_ino), old);
        wake_accept_loop();
    } else {
        LOG_ERROR("[rehijack] failed");
    }
}

static void start_socket_watcher() {
    int ifd = inotify_init1(IN_CLOEXEC);
    if (ifd < 0) {
        LOG_WARN("[watch] inotify_init failed: %s; socket self-heal disabled",
                 std::strerror(errno));
        return;
    }
    const uint32_t mask = IN_CREATE | IN_DELETE | IN_MOVED_TO | IN_MOVED_FROM |
                          IN_ATTRIB | IN_DELETE_SELF | IN_MOVE_SELF;
    if (inotify_add_watch(ifd, kSocketDir, mask) < 0) {
        LOG_WARN("[watch] failed to watch %s: %s; socket self-heal disabled",
                 kSocketDir, std::strerror(errno));
        close(ifd);
        return;
    }

    std::thread([ifd]() {
        alignas(struct inotify_event) char buf[4096];
        for (;;) {
            ssize_t n = read(ifd, buf, sizeof(buf));
            if (n <= 0) {
                if (n < 0 && errno == EINTR) continue;
                break;
            }
            bool relevant = false;
            for (ssize_t off = 0; off + static_cast<ssize_t>(sizeof(struct inotify_event)) <= n;) {
                auto* ev = reinterpret_cast<struct inotify_event*>(buf + off);
                if (ev->len > 0 &&
                    (std::strcmp(ev->name, "dnsproxyd") == 0 ||
                     std::strcmp(ev->name, "dnsproxyd_real") == 0)) {
                    relevant = true;
                    LOG_DEBUG("[watch] event mask=0x%x name=%s", ev->mask, ev->name);
                }
                off += static_cast<ssize_t>(sizeof(struct inotify_event)) + ev->len;
            }
            if (!relevant) continue;

            // Coalesce bursts and ignore events caused by our own bind/rename.
            usleep(20 * 1000);
            struct pollfd pfd { ifd, POLLIN, 0 };
            while (poll(&pfd, 1, 0) > 0 && (pfd.revents & POLLIN)) {
                n = read(ifd, buf, sizeof(buf));
                if (n <= 0) break;
            }
            bool ours = proxy_path_is_ours();
            LOG_DEBUG("[watch] after coalesce proxy_is_ours=%d", ours ? 1 : 0);
            if (!ours) trigger_rehijack();
        }
        close(ifd);
    }).detach();
    LOG_INFO("[watch] socket path watcher active on %s", kSocketDir);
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
#ifndef NDEBUG
    LOG_DEBUG("debug build: NDEBUG is not set");
#else
    LOG_DEBUG("release build: NDEBUG is set");
#endif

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
            LOG_DEBUG("[worker] handling client_fd=%d", cfd);
            handle_client(cfd, *rules);
            close(cfd);
        }
    };
    std::vector<std::thread> workers;
    for (int i = 0; i < kWorkerCount; ++i) workers.emplace_back(worker);
    LOG_DEBUG("[pool] started %d worker threads", kWorkerCount);

    int wake_fds[2] = {-1, -1};
    if (pipe2(wake_fds, O_CLOEXEC | O_NONBLOCK) != 0) {
        LOG_WARN("wake pipe failed: %s", std::strerror(errno));
        wake_fds[0] = wake_fds[1] = -1;
    } else {
        g_wake_write_fd.store(wake_fds[1]);
        LOG_DEBUG("[accept] wake pipe rd=%d wr=%d", wake_fds[0], wake_fds[1]);
    }

    auto drain_wake = [&]() {
        char buf[64];
        while (read(wake_fds[0], buf, sizeof(buf)) > 0) {}
    };

    start_socket_watcher();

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
            LOG_DEBUG("[accept] woken by listener change");
            drain_wake();
            continue;
        }
        if (lfd_idx < 0 || pr == 0) continue;
        if (!(pfds[lfd_idx].revents & POLLIN)) {
            if (pfds[lfd_idx].revents & (POLLERR | POLLHUP | POLLNVAL)) {
                LOG_DEBUG("[accept] stale listen fd=%d revents=0x%x",
                          lfd, pfds[lfd_idx].revents);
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
                LOG_DEBUG("[accept] listen fd=%d swapped/invalid: %s",
                          lfd, std::strerror(errno));
                continue;  // listener swapped; reload g_listen_fd
            }
            LOG_ERROR("accept failed: %s", std::strerror(errno));
            usleep(10 * 1000);
            continue;
        }
        size_t qdepth = 0;
        {
            std::lock_guard<std::mutex> lk(qmu);
            q.push(client_fd);
            qdepth = q.size();
        }
        LOG_DEBUG("[accept] client_fd=%d queued depth=%zu", client_fd, qdepth);
        (void)qdepth;
        qcv.notify_one();
    }
    return 0;
}
