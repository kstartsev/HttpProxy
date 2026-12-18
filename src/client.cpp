#include "client.hpp"

#include "http.hpp"
#include "log.hpp"
#include "net.hpp"

#include <poll.h>
#include <sys/socket.h>

#include <array>
#include <cerrno>
#include <list>
#include <new>
#include <stdexcept>
#include <system_error>

namespace {
constexpr std::size_t max_head = 16u << 10;
constexpr std::size_t max_body = 16u << 20;
constexpr std::size_t max_pending = 128;

class Session {
public:
    Session(Fd fd, Proxy& proxy, CacheEntry::Wake wake)
        : fd_(std::move(fd)), proxy_(proxy), wake_(std::move(wake)) {}
    ~Session() { release(); }

    int fd() const { return fd_.get(); }

    short events() const {
        if (output_) return POLLOUT;
        return waiting_for_request_ ? POLLIN : 0;
    }

    bool advance(short events) {
        try {
            if (events & (POLLERR | POLLNVAL | POLLHUP)) return false;
            if (waiting_for_request_ && (events & POLLIN) && !receive()) return false;
            if (sent_ == 0 && entry_ && !closing_) {
                if (auto failure = entry_->failure()) {
                    output_ = std::move(failure);
                    closing_ = true;
                }
            }
            if (output_ && (events & POLLOUT) && !send()) return false;
            if (!output_ && entry_) {
                auto next = entry_->read(reader_);
                output_ = std::move(next.chunk);
                closing_ = next.finished;
                if (closing_ && !output_ && sent_ == 0) output_ = entry_->failure();
            }
            return output_ || !closing_;
        } catch (const std::bad_alloc&) {
            return allocation_failure();
        } catch (const std::exception& e) {
            try {
                if (sent_ != 0) {
                    LOG_ERROR("fd=" << fd() << " url=" << url_ << " " << e.what());
                    return false;
                }
                release();
                error(500, "Internal Server Error", e.what());
                return true;
            } catch (const std::bad_alloc&) {
                return allocation_failure();
            }
        }
    }

private:
    bool allocation_failure() {
        if (sent_ != 0 || allocation_failed_) return false;
        release();
        output_ = CacheEntry::internal_error_response();
        offset_ = 0;
        waiting_for_request_ = false;
        closing_ = true;
        allocation_failed_ = true;
        return true;
    }

    void release() {
        if (!entry_) return;
        entry_->unsubscribe(reader_);
        entry_.reset();
        proxy_.cache.changed();
    }

    void error(int code, const char* reason, const std::string& details) {
        LOG_WARN("fd=" << fd() << " url=" << url_ << " " << code << " " << details);
        output_ = std::make_shared<const std::string>(http::error_response(code, reason, details));
        waiting_for_request_ = false;
        closing_ = true;
    }

    bool receive() {
        std::array<char, max_head> bytes;
        const ssize_t n = net::recv_some(fd(), bytes.data(), bytes.size());
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return true;
        if (n <= 0) {
            if (n == 0 && input_.empty()) return false;
            if (n == 0) error(400, "Bad Request", "incomplete request");
            else error(500, "Internal Server Error", net::error_string(errno));
            return true;
        }
        input_.append(bytes.data(), static_cast<std::size_t>(n));
        if (head_ == 0) {
            const auto end = http::find_head_end(input_);
            if ((end == std::string::npos && input_.size() >= max_head) ||
                (end != std::string::npos && end > max_head)) {
                error(400, "Bad Request", "request headers exceed 16 KiB");
                return true;
            }
            if (end == std::string::npos) return true;
            head_ = end;
            std::string details;
            const auto status = http::parse_request(std::string_view(input_).substr(0, head_), request_, details);
            if (status != http::ParseStatus::Ok) {
                if (status == http::ParseStatus::BadRequest) error(400, "Bad Request", details);
                else error(501, "Not Implemented", details);
                return true;
            }
            url_ = http::cache_key(request_);
            if (http::find_header(request_.headers, "Transfer-Encoding")) {
                error(400, "Bad Request", "unsupported request transfer encoding");
                return true;
            }
            bool seen_length = false;
            for (const auto& header : request_.headers) {
                if (!http::iequals(header.name, "Content-Length")) continue;
                auto length = http::parse_uint(header.value);
                if (!length || (seen_length && *length != length_)) {
                    error(400, "Bad Request", "invalid Content-Length");
                    return true;
                }
                if (*length > max_body) {
                    error(413, "Payload Too Large", "request body exceeds 16 MiB");
                    return true;
                }
                length_ = static_cast<std::size_t>(*length);
                seen_length = true;
            }
        }
        if (input_.size() - head_ < length_) return true;
        input_.resize(head_ + length_);
        waiting_for_request_ = false;
        start();
        return true;
    }

    void start() {
        const bool cacheable = request_.method == "GET" && length_ == 0;
        auto lookup = proxy_.cache.acquire(url_, wake_, cacheable);
        entry_ = std::move(lookup.entry);
        reader_ = lookup.reader;
        if (lookup.created) {
            try {
                proxy_.fetch(entry_, {request_.host, request_.port,
                    http::build_upstream_request(request_, std::string_view(input_).substr(head_)),
                    url_, cacheable, fd()});
            } catch (const std::bad_alloc&) {
                entry_->finish_internal_error();
                proxy_.cache.changed();
                throw;
            } catch (const std::exception& e) {
                entry_->finish_internal_error();
                proxy_.cache.changed();
                LOG_ERROR("fd=" << fd() << " url=" << url_ << " " << e.what());
            }
        }
    }

    bool send() {
        const auto n = ::send(fd(), output_->data() + offset_, output_->size() - offset_, 0);
        if (n < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) return true;
        if (n <= 0) {
            LOG_WARN("fd=" << fd() << " url=" << url_ << " client write: " << net::error_string(errno));
            return false;
        }
        offset_ += static_cast<std::size_t>(n);
        sent_ += static_cast<std::size_t>(n);
        if (offset_ != output_->size()) return true;
        output_.reset();
        offset_ = 0;
        return !closing_;
    }

    Fd fd_;
    Proxy& proxy_;
    CacheEntry::Wake wake_;
    http::Request request_;
    std::string input_;
    std::string url_ = "-";
    std::shared_ptr<CacheEntry> entry_;
    CacheEntry::ReaderId reader_ = 0;
    CacheEntry::Chunk output_;
    std::size_t head_ = 0;
    std::size_t length_ = 0;
    std::size_t offset_ = 0;
    std::size_t sent_ = 0;
    bool waiting_for_request_ = true;
    bool closing_ = false;
    bool allocation_failed_ = false;
};
}

ClientWorker::ClientWorker(Proxy& proxy) : proxy_(proxy) {
    int pipe_fds[2];
    if (::pipe(pipe_fds) != 0) throw std::system_error(errno, std::generic_category(), "worker pipe");
    input_.reset(pipe_fds[0]);
    output_.reset(pipe_fds[1]);
    if (!net::set_nonblocking(input_.get()) || !net::set_nonblocking(output_.get())) {
        throw std::system_error(errno, std::generic_category(), "worker pipe nonblocking");
    }
    thread_ = std::thread(&ClientWorker::run, this);
}

ClientWorker::~ClientWorker() {
    stop();
    join();
}

bool ClientWorker::enqueue(Fd& fd) {
    std::lock_guard lock(mutex_);
    if (stopping_ || pending_.size() == max_pending) return false;
    pending_.push_back(std::move(fd));
    wake();
    return true;
}

void ClientWorker::wake() const noexcept {
    const char byte = 0;
    while (::write(output_.get(), &byte, 1) < 0 && errno == EINTR) {}
}

void ClientWorker::stop() {
    std::lock_guard lock(mutex_);
    stopping_ = true;
    wake();
}

void ClientWorker::join() {
    if (thread_.joinable()) thread_.join();
}

void ClientWorker::run() {
    std::list<Session> sessions;
    std::vector<pollfd> poll_fds;
    try {
        for (;;) {
            poll_fds.clear();
            poll_fds.push_back({input_.get(), POLLIN, 0});
            for (const auto& session : sessions) poll_fds.push_back({session.fd(), session.events(), 0});
            if (::poll(poll_fds.data(), poll_fds.size(), -1) < 0) {
                if (errno == EINTR) continue;
                throw std::system_error(errno, std::generic_category(), "worker poll");
            }
            if (poll_fds.front().revents) {
                char bytes[256];
                while (::read(input_.get(), bytes, sizeof bytes) > 0) {}
            }
            std::deque<Fd> incoming;
            {
                std::lock_guard lock(mutex_);
                if (stopping_) {
                    pending_.clear();
                    return;
                }
                incoming.swap(pending_);
            }
            std::size_t index = 1;
            for (auto it = sessions.begin(); it != sessions.end();) {
                if (it->advance(poll_fds[index++].revents)) ++it;
                else it = sessions.erase(it);
            }
            for (auto& fd : incoming) sessions.emplace_back(std::move(fd), proxy_, [this] { wake(); });
        }
    } catch (const std::exception& e) {
        LOG_ERROR("worker stopped: " << e.what());
        std::lock_guard lock(mutex_);
        stopping_ = true;
        pending_.clear();
    }
}
