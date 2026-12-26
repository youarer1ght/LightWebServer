#include "HttpParser.hpp"
#include <cctype>
#include <sstream>
#include <stdexcept>

namespace {
std::string trim_ows(const std::string &s) {
    size_t start = s.find_first_not_of(" \t");
    if (start == std::string::npos) {
        return "";
    }
    size_t end = s.find_last_not_of(" \t");
    return s.substr(start, end - start + 1);
}

bool parse_strict_content_length(const std::string &val, size_t &out_len) {
    if (val.empty()) {
        return false;
    }
    for (char ch : val) {
        if (!std::isdigit(static_cast<unsigned char>(ch))) {
            return false;
        }
    }
    try {
        unsigned long long parsed = std::stoull(val);
        out_len = static_cast<size_t>(parsed);
        return true;
    } catch (const std::exception &) {
        return false;
    }
}
} // namespace

HttpParser::HttpParser()
    : state_(State::HEADERS),
      method_type_(MethodTypes::UNKNOWN),
      expected_body_len_(0),
      error_status_(StatusCodes::OK) {}

void HttpParser::reset_current_request() {
    state_ = State::HEADERS;
    method_type_ = MethodTypes::UNKNOWN;
    raw_method_.clear();
    url_.clear();
    version_.clear();
    headers_.clear();
    expected_body_len_ = 0;
    error_status_ = StatusCodes::OK;
}

void HttpParser::clear() {
    buffer_.clear();
    reset_current_request();
}

void HttpParser::feed(const char *data, size_t len) {
    if (data != nullptr && len > 0) {
        buffer_.append(data, len);
    }
}

bool HttpParser::parse_headers_block(const std::string &headers_str) {
    std::istringstream stream(headers_str);
    std::string request_line;
    if (!std::getline(stream, request_line)) {
        error_status_ = StatusCodes::BAD_REQUEST;
        return false;
    }
    if (!request_line.empty() && request_line.back() == '\r') {
        request_line.pop_back();
    }

    // 严格解析请求行：METHOD SP REQUEST-TARGET SP HTTP-VERSION
    std::istringstream line_stream(request_line);
    std::string extra;
    if (!(line_stream >> raw_method_ >> url_ >> version_) || (line_stream >> extra)) {
        error_status_ = StatusCodes::BAD_REQUEST;
        return false;
    }

    if (url_.size() > MAX_URI_LENGTH) {
        error_status_ = StatusCodes::URI_TOO_LONG;
        return false;
    }
    if (url_.empty() || url_[0] != '/') {
        error_status_ = StatusCodes::BAD_REQUEST;
        return false;
    }

    if (version_ != "HTTP/1.1" && version_ != "HTTP/1.0") {
        if (version_.rfind("HTTP/", 0) == 0) {
            error_status_ = StatusCodes::HTTP_VERSION_NOT_SUPPORTED;
        } else {
            error_status_ = StatusCodes::BAD_REQUEST;
        }
        return false;
    }

    if (raw_method_ == "GET") {
        method_type_ = MethodTypes::GET;
    } else if (raw_method_ == "POST") {
        method_type_ = MethodTypes::POST;
    } else if (raw_method_ == "HEAD") {
        method_type_ = MethodTypes::HEAD;
    } else {
        method_type_ = MethodTypes::UNKNOWN;
    }

    // 解析请求头（键名全部归一化为小写）
    std::string header_line;
    while (std::getline(stream, header_line)) {
        if (!header_line.empty() && header_line.back() == '\r') {
            header_line.pop_back();
        }
        if (header_line.empty()) {
            continue;
        }
        size_t colon_pos = header_line.find(':');
        if (colon_pos == std::string::npos || colon_pos == 0) {
            error_status_ = StatusCodes::BAD_REQUEST;
            return false;
        }
        std::string key = to_lower_ascii(trim_ows(header_line.substr(0, colon_pos)));
        std::string value = trim_ows(header_line.substr(colon_pos + 1));
        if (key.empty()) {
            error_status_ = StatusCodes::BAD_REQUEST;
            return false;
        }
        headers_[key] = value;
    }

    // 检查 Transfer-Encoding（暂不支持分块传输，明确拒收避免静默吞体）
    auto te_it = headers_.find("transfer-encoding");
    if (te_it != headers_.end() && to_lower_ascii(te_it->second) != "identity") {
        error_status_ = StatusCodes::BAD_REQUEST;
        return false;
    }

    // 大小写不敏感解析 Content-Length，严格校验格式与大小上限
    expected_body_len_ = 0;
    auto cl_it = headers_.find("content-length");
    if (cl_it != headers_.end()) {
        size_t parsed_len = 0;
        if (!parse_strict_content_length(cl_it->second, parsed_len)) {
            error_status_ = StatusCodes::BAD_REQUEST;
            return false;
        }
        if (parsed_len > MAX_BODY_SIZE) {
            error_status_ = StatusCodes::PAYLOAD_TOO_LARGE;
            return false;
        }
        expected_body_len_ = parsed_len;
    }

    return true;
}

HttpParser::Result HttpParser::parse(Request &out_request) {
    if (state_ == State::HEADERS) {
        size_t header_end = buffer_.find("\r\n\r\n");
        if (header_end == std::string::npos) {
            if (buffer_.size() > MAX_HEADER_SIZE) {
                error_status_ = StatusCodes::REQUEST_HEADER_FIELDS_TOO_LARGE;
                return Result::ERROR;
            }
            return Result::NEED_MORE;
        }

        if (header_end > MAX_HEADER_SIZE) {
            error_status_ = StatusCodes::REQUEST_HEADER_FIELDS_TOO_LARGE;
            return Result::ERROR;
        }

        std::string headers_str = buffer_.substr(0, header_end);
        // 仅在状态切换到 BODY 前消费头部字节，后续分包不再重复查找 \r\n\r\n
        buffer_.erase(0, header_end + 4);

        if (!parse_headers_block(headers_str)) {
            return Result::ERROR;
        }

        state_ = State::BODY;
    }

    if (state_ == State::BODY) {
        if (buffer_.size() < expected_body_len_) {
            return Result::NEED_MORE;
        }

        std::string body = buffer_.substr(0, expected_body_len_);
        buffer_.erase(0, expected_body_len_);

        out_request = Request(
            method_type_,
            url_,
            version_,
            body,
            headers_,
            raw_method_
        );

        // 重置当前请求解析状态，同时保留 buffer_ 中可能存在的下一条流水线请求
        reset_current_request();
        return Result::COMPLETE;
    }

    error_status_ = StatusCodes::INTERNAL_SERVER_ERROR;
    return Result::ERROR;
}

StatusCodes HttpParser::get_error_status() const {
    return error_status_;
}

bool HttpParser::has_buffered_data() const {
    return !buffer_.empty();
}

size_t HttpParser::buffered_size() const {
    return buffer_.size();
}

bool HttpParser::is_request_in_progress() const {
    return state_ == State::BODY || !buffer_.empty();
}
