#include "cache.hpp"

#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <system_error>
#include <utility>
#include <vector>

namespace {
constexpr std::size_t stream_buffer = 256u << 10;
constexpr std::size_t spool_block = 16u << 10;
const std::string internal_error = "HTTP/1.0 500 Internal Server Error\r\n"
    "Content-Type: text/plain\r\nContent-Length: 22\r\nConnection: close\r\n\r\n"
    "Internal server error\n";

void write_at(int fd, const std::string& data, std::size_t offset) {
    std::size_t done = 0;
    while (done != data.size()) {
        const auto n = ::pwrite(fd, data.data() + done, data.size() - done, offset + done);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) throw std::system_error(n < 0 ? errno : EIO, std::generic_category(), "stream buffer write");
        done += static_cast<std::size_t>(n);
    }
}

CacheEntry::Chunk read_at(int fd, std::size_t offset, std::size_t size) {
    std::string data(size, '\0');
    std::size_t done = 0;
    while (done != size) {
        const auto n = ::pread(fd, data.data() + done, size - done, offset + done);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) throw std::system_error(n < 0 ? errno : EIO, std::generic_category(), "stream buffer read");
        done += static_cast<std::size_t>(n);
    }
    return std::make_shared<const std::string>(std::move(data));
}
}

bool CacheBudget::reserve(std::size_t bytes) {
    auto used = used_.load();
    while (bytes <= capacity_.load() - used) {
        if (used_.compare_exchange_weak(used, used + bytes)) return true;
    }
    return false;
}

void CacheBudget::release(std::size_t bytes) { used_.fetch_sub(bytes); }

std::size_t CacheBudget::used() const { return used_.load(); }

std::size_t CacheBudget::capacity() const { return capacity_.load(); }

void CacheBudget::grow(std::size_t capacity) { capacity_.store(capacity); }

CacheEntry::CacheEntry(std::string key, std::shared_ptr<CacheBudget> budget, bool retained)
    : key_(std::move(key)), budget_(std::move(budget)), retained_(retained) {}

CacheEntry::~CacheEntry() {
    if (retained_) budget_->release(bytes_);
}

bool CacheEntry::append(std::string data, const std::function<void(std::size_t)>& make_room) {
    auto chunk = std::make_shared<const std::string>(std::move(data));
    std::unique_lock lock(mutex_);
    if (canceled_ || (!retained_ && readers_.empty())) return false;
    if (retained_ && !budget_->reserve(chunk->size())) {
        lock.unlock();
        make_room(chunk->size());
        lock.lock();
        if (canceled_) return false;
        if (!budget_->reserve(chunk->size())) {
            spool_locked();
        }
    }
    if (spool_.valid()) {
        const auto offset = spool_end_;
        lock.unlock();
        write_at(spool_.get(), *chunk, offset);
        lock.lock();
        spool_end_ += chunk->size();
        notify_locked();
        return true;
    }
    space_.wait(lock, [&] {
        return canceled_ || retained_ || readers_.empty() || bytes_ < stream_buffer;
    });
    if (canceled_ || (!retained_ && readers_.empty())) return false;
    const auto size = chunk->size();
    try {
        chunks_.push_back(std::move(chunk));
    } catch (...) {
        if (retained_) budget_->release(size);
        throw;
    }
    bytes_ += chunks_.back()->size();
    notify_locked();
    return true;
}

void CacheEntry::finish(std::string error) {
    std::lock_guard lock(mutex_);
    if (!error.empty()) error_ = std::make_shared<const std::string>(std::move(error));
    completed_ = Clock::now();
    finished_ = true;
    notify_locked();
}

void CacheEntry::passthrough() {
    std::lock_guard lock(mutex_);
    if (retained_) spool_locked();
}

void CacheEntry::invalidate() {
    std::lock_guard lock(mutex_);
    if (retained_) budget_->release(bytes_);
    retained_ = false;
}

void CacheEntry::spool_locked() {
    char path[] = "/tmp/httpproxy-stream-XXXXXX";
    Fd spool(::mkstemp(path));
    if (!spool.valid()) throw std::system_error(errno, std::generic_category(), "create stream buffer");
    if (::unlink(path) != 0) throw std::system_error(errno, std::generic_category(), "unlink stream buffer");
    std::vector<std::size_t> offsets;
    offsets.reserve(chunks_.size() + 1);
    offsets.push_back(0);
    for (const auto& chunk : chunks_) {
        write_at(spool.get(), *chunk, offsets.back());
        offsets.push_back(offsets.back() + chunk->size());
    }
    for (auto& pair : readers_) pair.second.next = offsets[pair.second.next];
    const auto offset = offsets.back();
    spool_ = std::move(spool);
    spool_end_ = offset;
    budget_->release(bytes_);
    retained_ = false;
    bytes_ = 0;
    chunks_.clear();
}

void CacheEntry::cancel() {
    std::lock_guard lock(mutex_);
    canceled_ = true;
    space_.notify_all();
    notify_locked();
}

CacheEntry::ReaderId CacheEntry::subscribe(Wake wake) {
    std::lock_guard lock(mutex_);
    const auto id = next_id_++;
    readers_.emplace(id, Reader{spool_.valid() ? 0 : first_, std::move(wake)});
    return id;
}

void CacheEntry::unsubscribe(ReaderId id) {
    std::lock_guard lock(mutex_);
    readers_.erase(id);
    trim_locked();
    space_.notify_all();
}

CacheEntry::Read CacheEntry::read(ReaderId id) {
    std::unique_lock lock(mutex_);
    auto& reader = readers_.at(id);
    if (canceled_) return {{}, true};
    if (spool_.valid() && reader.next < spool_end_) {
        const auto offset = reader.next;
        const auto size = std::min(spool_block, spool_end_ - offset);
        reader.next += size;
        lock.unlock();
        return {read_at(spool_.get(), offset, size), false};
    }
    if (!spool_.valid() && reader.next - first_ < chunks_.size()) {
        auto chunk = chunks_[reader.next++ - first_];
        trim_locked();
        space_.notify_all();
        return {std::move(chunk), false};
    }
    return {{}, finished_};
}

bool CacheEntry::reusable(Clock::time_point now, Clock::duration ttl) {
    std::lock_guard lock(mutex_);
    return !finished_ || (retained_ && now - completed_ < ttl);
}

bool CacheEntry::evictable() {
    std::lock_guard lock(mutex_);
    return finished_ && readers_.empty();
}

CacheEntry::Chunk CacheEntry::failure() {
    std::lock_guard lock(mutex_);
    return error_;
}

CacheEntry::Chunk CacheEntry::internal_error_response() noexcept {
    return Chunk(Chunk{}, &internal_error);
}

void CacheEntry::finish_internal_error() {
    std::lock_guard lock(mutex_);
    if (retained_) budget_->release(bytes_);
    retained_ = false;
    error_ = internal_error_response();
    finished_ = true;
    notify_locked();
}

void CacheEntry::notify_locked() {
    for (const auto& pair : readers_) pair.second.wake();
}

void CacheEntry::trim_locked() {
    if (retained_ || spool_.valid()) return;
    auto next = first_ + chunks_.size();
    for (const auto& pair : readers_) {
        next = std::min(next, pair.second.next);
    }
    while (first_ < next) {
        bytes_ -= chunks_.front()->size();
        chunks_.pop_front();
        ++first_;
    }
}

Cache::Cache(std::size_t initial, std::size_t maximum, int ttl)
    : maximum_(maximum), budget_(std::make_shared<CacheBudget>(initial)),
      ttl_(ttl), gc_(&Cache::collect, this) {}

Cache::~Cache() {
    cancel();
    join();
}

Cache::Lookup Cache::acquire(const std::string& key, CacheEntry::Wake wake, bool cacheable) {
    if (!cacheable) {
        auto entry = std::make_shared<CacheEntry>(key, budget_, false);
        return {entry, entry->subscribe(std::move(wake)), true};
    }
    std::lock_guard lock(mutex_);
    auto it = slots_.find(key);
    if (it != slots_.end() && it->second.entry->reusable(CacheEntry::Clock::now(), ttl_)) {
        lru_.splice(lru_.begin(), lru_, it->second.position);
        return {it->second.entry, it->second.entry->subscribe(std::move(wake)), false};
    }
    auto entry = std::make_shared<CacheEntry>(key, budget_, true);
    auto reader = entry->subscribe(std::move(wake));
    if (it != slots_.end()) {
        it->second.entry = entry;
        lru_.splice(lru_.begin(), lru_, it->second.position);
    } else {
        lru_.push_front(key);
        try {
            slots_.emplace(key, Slot{entry, lru_.begin()});
        } catch (...) {
            lru_.pop_front();
            throw;
        }
    }
    return {entry, reader, true};
}

void Cache::changed() {
    std::lock_guard lock(mutex_);
    dirty_ = true;
    cv_.notify_one();
}

void Cache::make_room(std::size_t bytes) {
    std::unique_lock lock(mutex_);
    pending_bytes_ = std::max(pending_bytes_, bytes);
    const auto generation = generation_;
    dirty_ = true;
    cv_.notify_one();
    collected_.wait(lock, [&] { return stopping_ || generation_ != generation; });
}

void Cache::cancel() {
    std::lock_guard lock(mutex_);
    stopping_ = true;
    collected_.notify_all();
    for (auto& pair : slots_) pair.second.entry->cancel();
    cv_.notify_one();
}

void Cache::join() {
    if (gc_.joinable()) gc_.join();
}

void Cache::collect() {
    std::unique_lock lock(mutex_);
    while (!stopping_) {
        cv_.wait(lock, [&] { return stopping_ || dirty_; });
        if (stopping_) break;
        dirty_ = false;
        const auto requested = std::exchange(pending_bytes_, 0);
        auto bytes = budget_->used();
        auto capacity = budget_->capacity();
        if (requested <= maximum_ && requested > capacity - bytes && capacity < maximum_) {
            const auto required = bytes + std::min(requested, maximum_ - bytes);
            const auto doubled = capacity + std::min(capacity, maximum_ - capacity);
            capacity = std::max(required, doubled);
            budget_->grow(capacity);
        }
        const auto target = requested <= capacity ? capacity - requested : capacity;
        const auto now = CacheEntry::Clock::now();
        for (auto pos = lru_.end(); pos != lru_.begin();) {
            auto candidate = std::prev(pos);
            auto it = slots_.find(*candidate);
            auto& entry = *it->second.entry;
            if (entry.evictable() && (bytes > target || !entry.reusable(now, ttl_))) {
                slots_.erase(it);
                bytes = budget_->used();
                pos = lru_.erase(candidate);
            } else {
                pos = candidate;
            }
        }
        ++generation_;
        collected_.notify_all();
    }
}
