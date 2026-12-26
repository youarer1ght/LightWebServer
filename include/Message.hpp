#ifndef __MESSAGE_HPP__
#define __MESSAGE_HPP__

#include "defs.hpp"
#include <string>
#include <sys/types.h>
#include <unordered_map>
#include <utility>
#include <vector>

/**
 * HTTP 状态码枚举
 */
enum class StatusCodes {
    UNKNOWN = -1,
    OK = 200,
    BAD_REQUEST = 400,
    FORBIDDEN = 403,
    NOT_FOUND = 404,
    METHOD_NOT_ALLOWED = 405,
    REQUEST_TIMEOUT = 408,
    PAYLOAD_TOO_LARGE = 413,
    URI_TOO_LONG = 414,
    REQUEST_HEADER_FIELDS_TOO_LARGE = 431,
    INTERNAL_SERVER_ERROR = 500,
    HTTP_VERSION_NOT_SUPPORTED = 505
};

/**
 * HTTP 方法类型枚举
 */
enum class MethodTypes {
    UNKNOWN = -1,
    GET = 0,
    POST = 1,
    HEAD = 2
};

std::string status_code_to_string(const StatusCodes &status_code);
std::string method_type_to_string(const MethodTypes &method_type);
std::string to_lower_ascii(const std::string &str);
std::string url_decode(const std::string &encoded);
std::pair<std::string, std::string> split_url_query(const std::string &raw_url);

/**
 * HTTP 消息基类
 */
class Message {
private:
    std::string version_;
    std::string body_;
    std::unordered_map<std::string, std::string> headers_;

public:
    Message() = delete;

    Message(
        const std::string &version,
        const std::string &body,
        const std::unordered_map<std::string, std::string> &headers
    );

    Message(const Message &other) = default;
    Message(Message &&other) noexcept = default;
    virtual ~Message() = default;

    const std::string &get_version() const;
    const std::string &get_body() const;
    const std::unordered_map<std::string, std::string> &get_headers() const;

    /**
     * 大小写不敏感地查找 HTTP 头部字段值
     */
    std::string get_header(const std::string &key) const;

    Message &operator=(const Message &other) = default;
    Message &operator=(Message &&other) noexcept = default;
};

/**
 * HTTP 请求类
 */
class Request : public Message {
private:
    MethodTypes method_type_;
    std::string raw_method_;
    std::string url_;

public:
    Request();

    Request(
        const MethodTypes &method_type,
        const std::string &url,
        const std::string &version,
        const std::string &body,
        const std::unordered_map<std::string, std::string> &headers,
        const std::string &raw_method = ""
    );

    Request(const Request &other) = default;
    Request(Request &&other) noexcept = default;
    ~Request() override = default;

    MethodTypes get_method_type() const;
    std::string get_method_string() const;
    const std::string &get_url() const;
    bool should_keep_alive() const;
    std::string to_string() const;

    Request &operator=(const Request &other) = default;
    Request &operator=(Request &&other) noexcept = default;
};

/**
 * HTTP 响应类
 */
class Response : public Message {
private:
    StatusCodes status_code_;

public:
    Response();

    Response(
        const StatusCodes &status_code,
        const std::string &version,
        const std::unordered_map<std::string, std::string> &headers,
        const std::string &body
    );

    Response(const Response &other) = default;
    Response(Response &&other) noexcept = default;
    ~Response() override = default;

    StatusCodes get_status_code() const;

    /**
     * 仅序列化状态行 + 响应头 + 空行（用于 HEAD 响应和 sendfile 零拷贝发送）
     */
    std::string serialize_headers() const;

    ssize_t serialize(std::vector<uint8_t> &buffer) const;
    std::string to_string() const;

    Response &operator=(const Response &other) = default;
    Response &operator=(Response &&other) noexcept = default;
};

#endif
