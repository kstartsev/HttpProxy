#pragma once

#include "fd.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <deque>
#include <functional>
#include <list>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>

class CacheBudget {
public:
    explicit CacheBudget(std::size_t initial) : capacity_(initial) {}
    bool reserve(std::size_t bytes);
    void release(std::size_t bytes);
    std::size_t used() const;
    std::size_t capacity() const;
    void grow(std::size_t capacity);

private:
    std::atomic<std::size_t> capacity_;
    std::atomic<std::size_t> used_{0};
};

class CacheEntry {
public:
    using Chunk = std::shared_ptr<const std::string>;
    using Wake = std::function<void()>;
    using ReaderId = std::size_t;
    using Clock = std::chrono::steady_clock;

    struct Read {
        Chunk chunk;
        bool finished;
    };

    CacheEntry(std::string key, std::shared_ptr<CacheBudget> budget, bool retained);
    ~CacheEntry();
    const std::string& key() const { return key_; }
    bool append(std::string data, const std::function<void(std::size_t)>& make_room);
    void finish(std::string error = {});
    void passthrough();
    void invalidate();
    void cancel();
    ReaderId subscribe(Wake wake);
    void unsubscribe(ReaderId id);
    Read read(ReaderId id);
    bool reusable(Clock::time_point now, Clock::duration ttl);
    bool evictable();
    Chunk failure();
    static Chunk internal_error_response() noexcept;
    void finish_internal_error();

private:
    struct Reader {
        std::size_t next;
        Wake wake;
    };

    void notify_locked();
    void trim_locked();
    void spool_locked();

    const std::string key_;
    const std::shared_ptr<CacheBudget> budget_;
    std::mutex mutex_;
    std::condition_variable space_;
    std::deque<Chunk> chunks_;
    std::unordered_map<ReaderId, Reader> readers_;
    ReaderId next_id_ = 1;
    std::size_t first_ = 0;
    std::size_t bytes_ = 0;
    bool retained_;
    bool finished_ = false;
    bool canceled_ = false;
    Clock::time_point completed_{};
    Chunk error_;
    Fd spool_;
    std::size_t spool_end_ = 0;
};

class Cache {
public:
    struct Lookup {
        std::shared_ptr<CacheEntry> entry;
        CacheEntry::ReaderId reader;
        bool created;
    };

    Cache(std::size_t initial, std::size_t maximum, int ttl);
    ~Cache();
    Lookup acquire(const std::string& key, CacheEntry::Wake wake, bool cacheable);
    void changed();
    void make_room(std::size_t bytes);
    void cancel();
    void join();

private:
    struct Slot {
        std::shared_ptr<CacheEntry> entry;
        std::list<std::string>::iterator position;
    };
    void collect();

    const std::size_t maximum_;
    std::size_t pending_bytes_ = 0;
    const std::shared_ptr<CacheBudget> budget_;
    const std::chrono::seconds ttl_;
    std::mutex mutex_;
    std::condition_variable cv_;
    std::condition_variable collected_;
    std::size_t generation_ = 0;
    std::list<std::string> lru_;
    std::unordered_map<std::string, Slot> slots_;
    bool dirty_ = false;
    bool stopping_ = false;
    std::thread gc_;
};
