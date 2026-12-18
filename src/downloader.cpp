#include "proxy.hpp"

#include "http.hpp"
#include "log.hpp"
#include "net.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <optional>

namespace {
constexpr std::size_t max_response_head = 64u << 10;
constexpr std::size_t read_size = 16u << 10;

bool timeout(int error) {
    return error == EAGAIN || error == EWOULDBLOCK || error == ETIMEDOUT;
}

class TrackedSocket {
public:
    TrackedSocket(Proxy& proxy, int fd) : proxy_(proxy), fd_(fd), active_(proxy.track(fd)) {}
    ~TrackedSocket() { if (active_) proxy_.untrack(fd_); }
    bool active() const { return active_; }

private:
    Proxy& proxy_;
    int fd_;
    bool active_;
};

class ChunkFraming {
public:
    bool consume(std::string_view input) {
        while (!input.empty() && state_ != State::Done) {
            if (state_ == State::Data) {
                const auto n = static_cast<std::size_t>(std::min<std::uint64_t>(remaining_, input.size()));
                remaining_ -= n;
                input.remove_prefix(n);
                if (remaining_ == 0) state_ = State::DataEnd;
                continue;
            }
            const auto nl = input.find('\n');
            const std::size_t n = nl == std::string_view::npos ? input.size() : nl + 1;
            line_.append(input.substr(0, n));
            input.remove_prefix(n);
            if (line_.size() > max_response_head) return false;
            if (nl == std::string_view::npos) continue;
            if (line_.size() < 2 || line_[line_.size() - 2] != '\r') return false;
            line_.resize(line_.size() - 2);
            if (state_ == State::Size) {
                const auto ext = line_.find(';');
                const auto digits = std::string_view(line_).substr(0, ext);
                const auto end = digits.data() + digits.size();
                const auto result = std::from_chars(digits.data(), end, remaining_, 16);
                if (result.ec != std::errc{} || result.ptr != end) return false;
                state_ = remaining_ ? State::Data : State::Trailer;
            } else if (state_ == State::DataEnd) {
                if (!line_.empty()) return false;
                state_ = State::Size;
            } else if (line_.empty()) {
                state_ = State::Done;
            } else if (line_.find(':') == std::string::npos) {
                return false;
            }
            line_.clear();
        }
        return input.empty();
    }

    bool done() const { return state_ == State::Done; }

private:
    enum class State { Size, Data, DataEnd, Trailer, Done };
    State state_ = State::Size;
    std::uint64_t remaining_ = 0;
    std::string line_;
};

class Download {
public:
    Download(Proxy& proxy, std::shared_ptr<CacheEntry> entry, UpstreamJob job)
        : proxy_(proxy), entry_(std::move(entry)), job_(std::move(job)) {}

    void run() {
        std::string error;
        int code = 502;
        Fd socket = net::connect_tcp(job_.host, job_.port, proxy_.config.upstream_timeout_sec,
                                     error, &code, proxy_.signal_fd);
        if (!socket.valid()) return fail(code, error);
        fd_ = socket.get();
        TrackedSocket tracked(proxy_, fd_);
        if (!tracked.active()) return fail(500, "proxy is shutting down");

        if (!net::send_all(fd_, job_.request.data(), job_.request.size())) {
            const int err = errno;
            return fail(timeout(err) ? 504 : 502, "origin write: " + net::error_string(err));
        }

        std::array<char, read_size> bytes;
        while (!complete() && !proxy_.stopping) {
            const ssize_t n = net::recv_some(fd_, bytes.data(), bytes.size());
            if (n < 0) {
                const int err = errno;
                return fail(timeout(err) ? 504 : 502, "origin read: " + net::error_string(err));
            }
            if (n == 0) {
                if (!head_done_ || length_ || chunked_) return fail(502, "incomplete origin response");
                break;
            }
            const std::string_view data(bytes.data(), static_cast<std::size_t>(n));
            if (!(head_done_ ? body(data) : head(data))) return;
        }
        if (proxy_.stopping) entry_->invalidate();
        entry_->finish();
    }

    void fail(int code, const std::string& details) {
        entry_->invalidate();
        LOG_WARN("fd=" << (fd_ >= 0 ? fd_ : job_.client_fd) << " url=" << job_.url
                       << " " << code << " " << details);
        const char* reason = code == 504 ? "Gateway Timeout" :
                             code == 500 ? "Internal Server Error" : "Bad Gateway";
        entry_->finish(http::error_response(code, reason, details));
    }

private:
    bool complete() const {
        return head_done_ && ((length_ && *length_ == body_bytes_) || (chunked_ && framing_.done()));
    }

    bool head(std::string_view data) {
        head_.append(data);
        for (;;) {
            const auto end = http::find_head_end(head_);
            if (end == std::string::npos && head_.size() <= max_response_head) return true;
            http::Response response;
            if (end == std::string::npos || end > max_response_head ||
                !http::parse_response_head(std::string_view(head_).substr(0, end), response)) {
                fail(502, "invalid origin response headers");
                return false;
            }
            if (response.status < 200) {
                if (response.status == 101) {
                    fail(502, "origin protocol upgrade is unsupported");
                    return false;
                }
                head_.erase(0, end);
                continue;
            }
            if (!configure(response)) {
                fail(502, "invalid origin response framing");
                return false;
            }
            if (response.status != 200) entry_->passthrough();
            const auto tail = std::string_view(head_).substr(end);
            if (!validate(tail)) {
                fail(502, "invalid origin response body");
                return false;
            }
            std::string out = response.status >= 300 && response.status < 400 &&
                http::find_header(response.headers, "Location") ? head_.substr(0, end)
                                                                : http::serialize_response_head(response);
            out.append(tail);
            head_.clear();
            head_done_ = true;
            return publish(std::move(out));
        }
    }

    bool configure(const http::Response& response) {
        for (const auto& header : response.headers) {
            if (http::iequals(header.name, "Content-Length")) {
                auto value = http::parse_uint(header.value);
                if (!value || (length_ && *length_ != *value)) return false;
                length_ = value;
            }
            if (http::iequals(header.name, "Transfer-Encoding")) {
                if (chunked_ || !http::iequals(header.value, "chunked") ||
                    response.status_line.compare(0, 8, "HTTP/1.1") != 0) return false;
                chunked_ = true;
            }
        }
        if (chunked_ && length_) return false;
        if (job_.request.compare(0, 5, "HEAD ") == 0 || response.status == 204 || response.status == 304) {
            chunked_ = false;
            length_ = 0;
        }
        return true;
    }

    bool validate(std::string_view data) {
        if (length_ && data.size() > *length_ - body_bytes_) return false;
        body_bytes_ += data.size();
        return !chunked_ || framing_.consume(data);
    }

    bool body(std::string_view data) {
        if (!validate(data)) {
            fail(502, "invalid origin response body");
            return false;
        }
        return publish(std::string(data));
    }

    bool publish(std::string data) {
        if (data.empty()) return true;
        if (!entry_->append(std::move(data), [this](std::size_t bytes) { proxy_.cache.make_room(bytes); })) {
            entry_->invalidate();
            entry_->finish();
            return false;
        }
        proxy_.cache.changed();
        return true;
    }

    Proxy& proxy_;
    std::shared_ptr<CacheEntry> entry_;
    UpstreamJob job_;
    int fd_ = -1;
    std::string head_;
    bool head_done_ = false;
    bool chunked_ = false;
    std::optional<std::uint64_t> length_;
    std::uint64_t body_bytes_ = 0;
    ChunkFraming framing_;
};
}

void download(Proxy& proxy, std::shared_ptr<CacheEntry> entry, UpstreamJob job) {
    Download fetch(proxy, entry, std::move(job));
    try {
        fetch.run();
    } catch (const std::exception& e) {
        try {
            fetch.fail(500, e.what());
        } catch (const std::bad_alloc&) {
            entry->finish_internal_error();
        }
    }
    proxy.cache.changed();
}
