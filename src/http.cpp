#include "http.hpp"

#include "net.hpp"

#include <algorithm>
#include <cctype>
#include <charconv>

namespace http {
namespace {
constexpr auto npos = std::string_view::npos;

char to_lower_char(char c) {
    return static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
}

std::string to_lower(std::string_view s) {
    std::string result(s);
    for (char& c : result) c = to_lower_char(c);
    return result;
}

std::string_view trim(std::string_view s) {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.remove_prefix(1);
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r')) {
        s.remove_suffix(1);
    }
    return s;
}

bool starts_with_icase(std::string_view s, std::string_view prefix) {
    return s.size() >= prefix.size() && iequals(s.substr(0, prefix.size()), prefix);
}

std::vector<std::string_view> split_lines(std::string_view head) {
    std::vector<std::string_view> lines;
    while (!head.empty()) {
        const auto nl = head.find('\n');
        std::string_view line = head.substr(0, nl);
        if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
        if (line.empty()) break;
        lines.push_back(line);
        if (nl == npos) break;
        head.remove_prefix(nl + 1);
    }
    return lines;
}

bool token_char(char c) {
    constexpr std::string_view punctuation = "!#$%&'*+-.^_`|~";
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') ||
           (c >= 'A' && c <= 'Z') || punctuation.find(c) != npos;
}

bool field_char(unsigned char c) {
    return c == '\t' || (c >= 32 && c != 127);
}

bool parse_header_lines(const std::vector<std::string_view>& lines, Headers& headers) {
    for (std::size_t i = 1; i < lines.size(); ++i) {
        const auto line = lines[i];
        const auto colon = line.find(':');
        if (colon == npos || colon == 0) return false;
        const auto name = line.substr(0, colon);
        const auto value = line.substr(colon + 1);
        if (!std::all_of(name.begin(), name.end(), token_char) ||
            !std::all_of(value.begin(), value.end(), field_char)) return false;
        headers.push_back({std::string(name), std::string(trim(value))});
    }
    return true;
}

Headers strip_hop_by_hop(const Headers& headers) {
    std::vector<std::string> drop = {"connection", "proxy-connection", "keep-alive",
                                     "te",         "trailer",          "upgrade"};
    for (const Header& h : headers) {
        if (!iequals(h.name, "Connection")) continue;
        std::string_view tokens = h.value;
        while (!tokens.empty()) {
            const auto comma = tokens.find(',');
            const std::string_view token = trim(tokens.substr(0, comma));
            if (!token.empty()) drop.push_back(to_lower(token));
            if (comma == npos) break;
            tokens.remove_prefix(comma + 1);
        }
    }

    Headers result;
    for (const Header& h : headers) {
        const std::string name = to_lower(h.name);
        if (std::find(drop.begin(), drop.end(), name) == drop.end()) result.push_back(h);
    }
    return result;
}

bool parse_authority(std::string_view authority, std::string& host, std::string& port) {
    const auto at = authority.rfind('@');
    if (at != npos) authority.remove_prefix(at + 1);
    if (authority.empty()) return false;

    std::string_view host_part;
    std::string_view port_part;
    if (authority.front() == '[') {
        const auto close = authority.find(']');
        if (close == npos) return false;
        host_part = authority.substr(1, close - 1);
        const std::string_view rest = authority.substr(close + 1);
        if (!rest.empty()) {
            if (rest.front() != ':') return false;
            port_part = rest.substr(1);
        }
    } else {
        const auto colon = authority.rfind(':');
        host_part = authority.substr(0, colon);
        if (colon != npos) port_part = authority.substr(colon + 1);
    }
    if (host_part.empty() || authority.back() == ':' ||
        std::any_of(host_part.begin(), host_part.end(), [](unsigned char ch) {
            return ch <= 32 || ch == 127 || ch == '/' || ch == '?' || ch == '#';
        })) return false;

    std::uint16_t port_number = 80;
    if (!port_part.empty() && !net::parse_port(port_part, port_number)) return false;

    host = to_lower(host_part);
    port = std::to_string(port_number);
    return true;
}

std::string host_header_value(const Request& request) {
    std::string value = request.host.find(':') != std::string::npos
                            ? "[" + request.host + "]"
                            : request.host;
    if (request.port != "80") value += ":" + request.port;
    return value;
}

std::string html_escape(std::string_view text) {
    std::string out;
    for (char c : text) {
        switch (c) {
            case '<': out += "&lt;"; break;
            case '>': out += "&gt;"; break;
            case '&': out += "&amp;"; break;
            case '"': out += "&quot;"; break;
            default: out += c;
        }
    }
    return out;
}

}

bool iequals(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) return false;
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (to_lower_char(a[i]) != to_lower_char(b[i])) return false;
    }
    return true;
}

std::optional<std::string> find_header(const Headers& headers, std::string_view name) {
    for (const Header& h : headers) {
        if (iequals(h.name, name)) return h.value;
    }
    return std::nullopt;
}

std::optional<std::uint64_t> parse_uint(std::string_view text) {
    text = trim(text);
    if (text.empty()) return std::nullopt;
    std::uint64_t value = 0;
    const char* end = text.data() + text.size();
    auto [ptr, ec] = std::from_chars(text.data(), end, value);
    if (ec != std::errc() || ptr != end) return std::nullopt;
    return value;
}

std::size_t find_head_end(std::string_view buf) {
    for (auto i = buf.find('\n'); i != npos; i = buf.find('\n', i + 1)) {
        std::size_t j = i + 1;
        if (j < buf.size() && buf[j] == '\r') ++j;
        if (j < buf.size() && buf[j] == '\n') return j + 1;
    }
    return npos;
}

ParseStatus parse_request(std::string_view head, Request& request, std::string& error) {
    const auto lines = split_lines(head);
    if (lines.empty()) {
        error = "empty request";
        return ParseStatus::BadRequest;
    }

    const std::string_view first = lines[0];
    const auto sp1 = first.find(' ');
    const auto sp2 = first.rfind(' ');
    if (sp1 == npos || sp1 == sp2) {
        error = "malformed request line";
        return ParseStatus::BadRequest;
    }
    request.method = std::string(first.substr(0, sp1));
    request.target = std::string(first.substr(sp1 + 1, sp2 - sp1 - 1));
    request.version = std::string(first.substr(sp2 + 1));

    if (request.method.empty() ||
        !std::all_of(request.method.begin(), request.method.end(), token_char)) {
        error = "malformed method";
        return ParseStatus::BadRequest;
    }
    if (request.version != "HTTP/1.0" && request.version != "HTTP/1.1") {
        error = "malformed HTTP version";
        return ParseStatus::BadRequest;
    }
    if (!parse_header_lines(lines, request.headers)) {
        error = "malformed header line";
        return ParseStatus::BadRequest;
    }
    if (request.method == "CONNECT") {
        error = "CONNECT (HTTPS tunnelling) is not supported";
        return ParseStatus::NotImplemented;
    }

    std::string_view target = request.target;
    if (target.empty() || std::any_of(target.begin(), target.end(), [](unsigned char ch) {
            return ch <= 32 || ch == 127;
        })) {
        error = "invalid request target";
        return ParseStatus::BadRequest;
    }
    if (std::count_if(request.headers.begin(), request.headers.end(), [](const Header& header) {
            return iequals(header.name, "Host");
        }) > 1) {
        error = "duplicate Host";
        return ParseStatus::BadRequest;
    }
    std::string authority;
    if (starts_with_icase(target, "http://")) {
        target.remove_prefix(7);
        const auto end = target.find_first_of("/?#");
        authority = std::string(target.substr(0, end));
        target = end == npos ? std::string_view{} : target.substr(end);
    } else if (!target.empty() && target.front() == '/') {
        auto host = find_header(request.headers, "Host");
        if (!host) {
            error = "Host header is required";
            return ParseStatus::BadRequest;
        }
        authority = *host;
    } else if (target.find("://") != npos) {
        error = "only http:// URLs are supported";
        return ParseStatus::NotImplemented;
    } else {
        error = "unsupported request target";
        return ParseStatus::BadRequest;
    }

    const auto hash = target.find('#');
    if (hash != npos) target = target.substr(0, hash);
    request.path = (!target.empty() && target.front() == '/') ? std::string(target)
                                                               : "/" + std::string(target);

    if (!parse_authority(authority, request.host, request.port)) {
        error = "invalid host";
        return ParseStatus::BadRequest;
    }
    return ParseStatus::Ok;
}

std::string build_upstream_request(const Request& request, std::string_view body) {
    std::string out;
    out.reserve(512 + body.size());
    out += request.method;
    out += ' ';
    out += request.path;
    out += " HTTP/1.0\r\n";
    out += "Host: " + host_header_value(request) + "\r\n";
    for (const Header& h : strip_hop_by_hop(request.headers)) {
        if (iequals(h.name, "Host") || iequals(h.name, "Proxy-Authorization")) continue;
        out += h.name + ": " + h.value + "\r\n";
    }
    out += "Connection: close\r\n\r\n";
    out += body;
    return out;
}

std::string cache_key(const Request& request) {
    return "http://" + host_header_value(request) + request.path;
}

bool parse_response_head(std::string_view head, Response& response) {
    const auto lines = split_lines(head);
    if (lines.empty() || lines[0].compare(0, 5, "HTTP/") != 0) return false;

    const std::string_view line = lines[0];
    const auto sp = line.find(' ');
    if (sp != 8 || line.size() < sp + 4 ||
        (line.substr(0, sp) != "HTTP/1.0" && line.substr(0, sp) != "HTTP/1.1") ||
        (line.size() > sp + 4 && line[sp + 4] != ' ') ||
        !std::all_of(line.begin(), line.end(), field_char)) return false;
    const std::string_view code = line.substr(sp + 1, 3);
    int status = 0;
    auto [ptr, ec] = std::from_chars(code.data(), code.data() + code.size(), status);
    if (ec != std::errc() || ptr != code.data() + code.size() || status < 100 || status > 599) return false;

    response.status_line = std::string(line);
    response.status = status;
    return parse_header_lines(lines, response.headers);
}

std::string serialize_response_head(const Response& response) {
    std::string out = response.status_line + "\r\n";
    for (const Header& h : strip_hop_by_hop(response.headers)) {
        out += h.name + ": " + h.value + "\r\n";
    }
    out += "Connection: close\r\n\r\n";
    return out;
}

std::string error_response(int code, std::string_view reason, std::string_view details) {
    const std::string title = std::to_string(code) + " " + std::string(reason);
    const std::string body = "<html><head><title>" + title + "</title></head><body><h1>" +
                             title + "</h1><p>" + html_escape(details) +
                             "</p><hr><small>httpproxy</small></body></html>\n";
    return "HTTP/1.0 " + title +
           "\r\nContent-Type: text/html; charset=utf-8\r\nContent-Length: " +
           std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + body;
}

}
