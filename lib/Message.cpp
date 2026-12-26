#include "Message.hpp"
#include <algorithm>
#include <cctype>
#include <stdexcept>

namespace {
const std::unordered_map<StatusCodes, std::string> STATUS_STRINGS = {
    {StatusCodes::OK, "200 OK"},
    {StatusCodes::BAD_REQUEST, "400 Bad Request"},
    {StatusCodes::FORBIDDEN, "403 Forbidden"},
    {StatusCodes::NOT_FOUND, "404 Not Found"},
    {StatusCodes::METHOD_NOT_ALLOWED, "405 Method Not Allowed"},
    {StatusCodes::REQUEST_TIMEOUT, "408 Request Timeout"},
    {StatusCodes::PAYLOAD_TOO_LARGE, "413 Payload Too Large"},
    {StatusCodes::URI_TOO_LONG, "414 URI Too Long"},
    {StatusCodes::REQUEST_HEADER_FIELDS_TOO_LARGE, "431 Request Header Fields Too Large"},
    {StatusCodes::INTERNAL_SERVER_ERROR, "500 Internal Server Error"},
    {StatusCodes::HTTP_VERSION_NOT_SUPPORTED, "505 HTTP Version Not Supported"}
};

const std::unordered_map<MethodTypes, std::string> METHOD_STRINGS = {
    {MethodTypes::GET, "GET"},
    {MethodTypes::POST, "POST"},
    {MethodTypes::HEAD, "HEAD"}
};

int hex_to_int(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}
} // namespace

std::string status_code_to_string(const StatusCodes &status_code) {
    auto it = STATUS_STRINGS.find(status_code);
    if (it != STATUS_STRINGS.end()) {
        return it->second;
    }
    return "500 Internal Server Error";
}

std::string method_type_to_string(const MethodTypes &method_type) {
    auto it = METHOD_STRINGS.find(method_type);
    if (it != METHOD_STRINGS.end()) {
        return it->second;
    }
    return "UNKNOWN";
}

std::string to_lower_ascii(const std::string &str) {
    std::string out = str;
    for (char &ch : out) {
        ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    }
    return out;
}

std::string url_decode(const std::string &encoded) {
    std::string out;
    out.reserve(encoded.size());
    for (size_t i = 0; i < encoded.size(); ++i) {
        if (encoded[i] == '+') {
            out.push_back(' ');
        } else if (encoded[i] == '%' && i + 2 < encoded.size()) {
            int hi = hex_to_int(encoded[i + 1]);
            int lo = hex_to_int(encoded[i + 2]);
            if (hi >= 0 && lo >= 0) {
                out.push_back(static_cast<char>((hi << 4) | lo));
                i += 2;
            } else {
                out.push_back(encoded[i]);
            }
        } else {
            out.push_back(encoded[i]);
        }
    }
    return out;
}

std::pair<std::string, std::string> split_url_query(const std::string &raw_url) {
    size_t qpos = raw_url.find('?');
    if (qpos == std::string::npos) {
        return {raw_url, ""};
    }
    return {raw_url.substr(0, qpos), raw_url.substr(qpos + 1)};
}

// Message 实现
Message::Message(
    const std::string &version,
    const std::string &body,
    const std::unordered_map<std::string, std::string> &headers
) : version_(version), body_(body), headers_(headers) {}

const std::string &Message::get_version() const {
    return version_;
}

const std::string &Message::get_body() const {
    return body_;
}

const std::unordered_map<std::string, std::string> &Message::get_headers() const {
    return headers_;
}

std::string Message::get_header(const std::string &key) const {
    // 优先精确匹配，未命中时回退至大小写不敏感查找
    auto it = headers_.find(key);
    if (it != headers_.end()) {
        return it->second;
    }
    std::string target = to_lower_ascii(key);
    it = headers_.find(target);
    if (it != headers_.end()) {
        return it->second;
    }
    for (const auto &kv : headers_) {
        if (to_lower_ascii(kv.first) == target) {
            return kv.second;
        }
    }
    return "";
}

// Request 实现
Request::Request()
    : Message("", "", {}),
      method_type_(MethodTypes::UNKNOWN),
      raw_method_("UNKNOWN"),
      url_("") {}

Request::Request(
    const MethodTypes &method_type,
    const std::string &url,
    const std::string &version,
    const std::string &body,
    const std::unordered_map<std::string, std::string> &headers,
    const std::string &raw_method
) : Message(version, body, headers),
    method_type_(method_type),
    raw_method_(raw_method.empty() ? method_type_to_string(method_type) : raw_method),
    url_(url) {}

MethodTypes Request::get_method_type() const {
    return method_type_;
}

std::string Request::get_method_string() const {
    return raw_method_;
}

const std::string &Request::get_url() const {
    return url_;
}

bool Request::should_keep_alive() const {
    std::string conn = to_lower_ascii(get_header("connection"));
    if (get_version() == "HTTP/1.1") {
        // HTTP/1.1 默认 Keep-Alive，除非显式包含 close
        return conn.find("close") == std::string::npos;
    }
    if (get_version() == "HTTP/1.0") {
        // HTTP/1.0 默认关闭，除非显式声明 keep-alive
        return conn.find("keep-alive") != std::string::npos;
    }
    return false;
}

std::string Request::to_string() const {
    std::string out;
    out.reserve(256 + get_body().size());
    out.append(get_method_string());
    out.push_back(' ');
    out.append(url_);
    out.push_back(' ');
    out.append(get_version());
    out.append("\r\n");

    for (const auto &header : get_headers()) {
        out.append(header.first);
        out.append(": ");
        out.append(header.second);
        out.append("\r\n");
    }

    out.append("\r\n");
    out.append(get_body());
    return out;
}

// Response 实现
Response::Response()
    : Message("", "", {}),
      status_code_(StatusCodes::UNKNOWN) {}

Response::Response(
    const StatusCodes &status_code,
    const std::string &version,
    const std::unordered_map<std::string, std::string> &headers,
    const std::string &body
) : Message(version, body, headers),
    status_code_(status_code) {}

StatusCodes Response::get_status_code() const {
    return status_code_;
}

std::string Response::serialize_headers() const {
    std::string out;
    out.reserve(256);
    out.append(get_version().empty() ? "HTTP/1.1" : get_version());
    out.push_back(' ');
    out.append(status_code_to_string(status_code_));
    out.append("\r\n");

    for (const auto &header : get_headers()) {
        out.append(header.first);
        out.append(": ");
        out.append(header.second);
        out.append("\r\n");
    }

    out.append("\r\n");
    return out;
}

ssize_t Response::serialize(std::vector<uint8_t> &buffer) const {
    std::string str = to_string();
    buffer.assign(str.begin(), str.end());
    return static_cast<ssize_t>(str.size());
}

std::string Response::to_string() const {
    std::string out = serialize_headers();
    out.append(get_body());
    return out;
}
