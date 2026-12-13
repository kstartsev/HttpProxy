#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace http {
struct Header {
    std::string name;
    std::string value;
};
using Headers = std::vector<Header>;

bool iequals(std::string_view a, std::string_view b);
std::optional<std::string> find_header(const Headers& headers, std::string_view name);
std::optional<std::uint64_t> parse_uint(std::string_view text);

std::size_t find_head_end(std::string_view buf);

struct Request {
    std::string method;
    std::string target;
    std::string version;
    std::string host;
    std::string port;
    std::string path;
    Headers headers;
};

enum class ParseStatus { Ok, BadRequest, NotImplemented };

ParseStatus parse_request(std::string_view head, Request& request, std::string& error);

std::string build_upstream_request(const Request& request, std::string_view body);

std::string cache_key(const Request& request);

struct Response {
    std::string status_line;
    int status = 0;
    Headers headers;
};

bool parse_response_head(std::string_view head, Response& response);

std::string serialize_response_head(const Response& response);


std::string error_response(int code, std::string_view reason, std::string_view details);

}
