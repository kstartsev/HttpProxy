#pragma once

#include "cache.hpp"
#include "fd.hpp"

#include <atomic>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_set>
#include <vector>

struct ProxyConfig {
    std::uint16_t port = 8080;
    std::size_t client_threads = 4;
    std::size_t cache_initial = 1u << 20;
    std::size_t cache_max = 10u << 20;
    int cache_ttl = 5;
    int upstream_timeout_sec = 10;
};

struct UpstreamJob {
    std::string host;
    std::string port;
    std::string request;
    std::string url;
    bool cacheable;
    int client_fd;
};

struct Proxy {
    Proxy(const ProxyConfig& cfg, int signal_fd);
    void fetch(std::shared_ptr<CacheEntry> entry, UpstreamJob job);
    bool track(int fd);
    void untrack(int fd);
    void stop();
    void join();

    const ProxyConfig config;
    const int signal_fd;
    Cache cache;
    std::atomic<bool> stopping{false};

private:
    struct Task {
        std::shared_ptr<std::atomic<bool>> done;
        std::thread thread;
    };
    std::mutex mutex_;
    std::unordered_set<int> sockets_;
    std::vector<Task> tasks_;
};

void download(Proxy& proxy, std::shared_ptr<CacheEntry> entry, UpstreamJob job);
