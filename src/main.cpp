#include "client.hpp"
#include "http.hpp"
#include "log.hpp"
#include "net.hpp"

#include <getopt.h>
#include <poll.h>
#include <signal.h>
#include <sys/socket.h>

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <limits>
#include <system_error>

namespace {
volatile sig_atomic_t signal_output = -1;

void handle_signal(int) {
    const int saved_errno = errno;
    const char byte = 0;
    const auto fd = static_cast<int>(signal_output);
    if (fd >= 0) {
        while (::write(fd, &byte, 1) < 0 && errno == EINTR) {}
    }
    errno = saved_errno;
}

class Signals {
public:
    Signals() {
        int fds[2];
        if (::pipe(fds) != 0) fail("signal pipe");
        input_.reset(fds[0]);
        output_.reset(fds[1]);
        if (!net::set_nonblocking(output_.get())) fail("signal pipe nonblocking");
        struct sigaction action{};
        action.sa_handler = handle_signal;
        sigemptyset(&action.sa_mask);
        signal_output = output_.get();
        if (::sigaction(SIGINT, &action, &old_int_) != 0) {
            signal_output = -1;
            fail("sigaction SIGINT");
        }
        if (::sigaction(SIGTERM, &action, &old_term_) != 0) {
            const int error = errno;
            ::sigaction(SIGINT, &old_int_, nullptr);
            signal_output = -1;
            throw std::system_error(error, std::generic_category(), "sigaction SIGTERM");
        }
    }

    ~Signals() {
        signal_output = -1;
        ::sigaction(SIGINT, &old_int_, nullptr);
        ::sigaction(SIGTERM, &old_term_, nullptr);
    }

    int fd() const { return input_.get(); }

private:
    static void fail(const char* operation) {
        throw std::system_error(errno, std::generic_category(), operation);
    }

    Fd input_;
    Fd output_;
    struct sigaction old_int_{};
    struct sigaction old_term_{};
};

void usage(const char* program, FILE* out) {
    std::fprintf(out, "Usage: %s [options]\n"
        "  -p, --port PORT                listening port (8080)\n"
        "  -t, --max-client-threads N     client worker count (4)\n"
        "      --cache-initial-size SIZE  initial cache size (1M)\n"
        "      --cache-max-size SIZE      maximum cache size (10M)\n"
        "      --cache-ttl SECONDS        cache lifetime (5)\n"
        "                                 SIZE accepts bytes or K/M/G\n"
        "  -v                             debug logging\n"
        "  -h, --help                     show this help\n", program);
}

std::size_t positive(std::string_view text, bool suffix = false) {
    unsigned shift = 0;
    if (suffix && !text.empty()) {
        switch (text.back()) {
            case 'k': case 'K': shift = 10; break;
            case 'm': case 'M': shift = 20; break;
            case 'g': case 'G': shift = 30; break;
        }
        if (shift) text.remove_suffix(1);
    }
    const auto value = http::parse_uint(text);
    if (!value || *value == 0 || *value > (std::numeric_limits<std::size_t>::max() >> shift)) {
        throw std::invalid_argument("invalid numeric option");
    }
    return static_cast<std::size_t>(*value) << shift;
}

bool parse_options(int argc, char** argv, ProxyConfig& cfg) {
    const option options[] = {
        {"port", required_argument, nullptr, 'p'},
        {"max-client-threads", required_argument, nullptr, 't'},
        {"help", no_argument, nullptr, 'h'},
        {"cache-initial-size", required_argument, nullptr, 'i'},
        {"cache-max-size", required_argument, nullptr, 'm'},
        {"cache-ttl", required_argument, nullptr, 'l'},
        {nullptr, 0, nullptr, 0}
    };
    int flag;
    while ((flag = ::getopt_long(argc, argv, "p:t:hv", options, nullptr)) != -1) {
        switch (flag) {
            case 'p':
                if (!net::parse_port(optarg, cfg.port)) throw std::invalid_argument("invalid port");
                break;
            case 't': cfg.client_threads = positive(optarg); break;
            case 'i': cfg.cache_initial = positive(optarg, true); break;
            case 'm': cfg.cache_max = positive(optarg, true); break;
            case 'l': {
                const auto ttl = positive(optarg);
                if (ttl > std::numeric_limits<int>::max()) throw std::invalid_argument("invalid TTL");
                cfg.cache_ttl = static_cast<int>(ttl);
                break;
            }
            case 'v': logger::set_level(logger::Level::Debug); break;
            case 'h': usage(argv[0], stdout); return false;
            default: throw std::invalid_argument("invalid option");
        }
    }
    if (optind < argc && !net::parse_port(argv[optind++], cfg.port)) {
        throw std::invalid_argument("invalid port");
    }
    if (optind < argc) throw std::invalid_argument("unexpected argument");
    if (cfg.cache_initial > cfg.cache_max) throw std::invalid_argument("initial cache exceeds maximum");
    return true;
}

void reject(int fd, int code, const char* reason, const char* details) {
    LOG_WARN("fd=" << fd << " url=- " << code << " " << details);
    const auto data = http::error_response(code, reason, details);
    net::send_all(fd, data.data(), data.size());
}

int run(const ProxyConfig& cfg) {
    net::ignore_sigpipe();
    Signals signals;
    Fd listener = net::listen_tcp(cfg.port);
    if (!net::set_nonblocking(listener.get())) {
        throw std::system_error(errno, std::generic_category(), "listener nonblocking");
    }
    Proxy proxy(cfg, signals.fd());
    std::vector<std::unique_ptr<ClientWorker>> workers;
    for (std::size_t i = 0; i < cfg.client_threads; ++i) {
        workers.push_back(std::make_unique<ClientWorker>(proxy));
    }
    LOG_NOTICE("listening on port " << cfg.port << ", workers=" << workers.size());
    std::size_t next = 0;
    int status = 0;

    try {
        for (;;) {
            pollfd fds[] = {{signals.fd(), POLLIN, 0}, {listener.get(), POLLIN, 0}};
            if (::poll(fds, 2, -1) < 0) {
                if (errno == EINTR) continue;
                throw std::system_error(errno, std::generic_category(), "accept poll");
            }
            if (fds[0].revents) {
                LOG_NOTICE("Received shutdown signal");
                break;
            }
            if (fds[1].revents & (POLLERR | POLLHUP | POLLNVAL)) {
                throw std::runtime_error("listener failed");
            }
            if (!(fds[1].revents & POLLIN)) continue;
            Fd client(::accept(listener.get(), nullptr, nullptr));
            if (!client.valid()) {
                if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK || errno == ECONNABORTED) continue;
                throw std::system_error(errno, std::generic_category(), "accept");
            }
            if (!net::set_nonblocking(client.get())) {
                reject(client.get(), 500, "Internal Server Error", "cannot configure client socket");
                continue;
            }
            try {
                for (std::size_t i = 0; i < workers.size() && client.valid(); ++i) {
                    workers[next]->enqueue(client);
                    next = (next + 1) % workers.size();
                }
            } catch (const std::bad_alloc&) {
                if (client.valid()) reject(client.get(), 500, "Internal Server Error", "cannot queue client");
                continue;
            }
            if (client.valid()) reject(client.get(), 503, "Service Unavailable", "client queue is full");
        }
    } catch (const std::exception& e) {
        LOG_ERROR(e.what());
        status = 1;
    }

    listener.reset();
    LOG_NOTICE("Listener closed");
    proxy.stop();
    for (auto& worker : workers) worker->stop();
    for (auto& worker : workers) worker->join();
    proxy.join();
    LOG_NOTICE("All connections closed");
    LOG_NOTICE("All threads have finished");
    return status;
}
}

Proxy::Proxy(const ProxyConfig& cfg, int signal_fd)
    : config(cfg), signal_fd(signal_fd), cache(cfg.cache_initial, cfg.cache_max, cfg.cache_ttl) {}

void Proxy::fetch(std::shared_ptr<CacheEntry> entry, UpstreamJob job) {
    std::lock_guard lock(mutex_);
    if (stopping) throw std::runtime_error("proxy is shutting down");
    for (auto it = tasks_.begin(); it != tasks_.end();) {
        if (it->done->load()) {
            it->thread.join();
            it = tasks_.erase(it);
        } else {
            ++it;
        }
    }
    auto done = std::make_shared<std::atomic<bool>>(false);
    tasks_.push_back({done, {}});
    try {
        tasks_.back().thread = std::thread([this, done, entry = std::move(entry), job = std::move(job)]() mutable {
            download(*this, std::move(entry), std::move(job));
            done->store(true);
        });
    } catch (...) {
        tasks_.pop_back();
        throw;
    }
}

bool Proxy::track(int fd) {
    std::lock_guard lock(mutex_);
    if (stopping) return false;
    sockets_.insert(fd);
    return true;
}

void Proxy::untrack(int fd) {
    std::lock_guard lock(mutex_);
    sockets_.erase(fd);
}

void Proxy::stop() {
    {
        std::lock_guard lock(mutex_);
        stopping = true;
        for (int fd : sockets_) ::shutdown(fd, SHUT_RDWR);
    }
    cache.cancel();
}

void Proxy::join() {
    for (auto& task : tasks_) task.thread.join();
    cache.join();
}

int main(int argc, char** argv) {
    ProxyConfig cfg;
    try {
        if (!parse_options(argc, argv, cfg)) return 0;
    } catch (const std::invalid_argument& e) {
        LOG_ERROR(e.what());
        usage(argv[0], stderr);
        return 2;
    }
    try {
        const int status = run(cfg);
        LOG_NOTICE("Proxy finished");
        return status;
    } catch (const std::exception& e) {
        LOG_ERROR(e.what());
        return 1;
    }
}
