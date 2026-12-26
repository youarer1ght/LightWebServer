#ifndef __HTTP_PARSER_HPP__
#define __HTTP_PARSER_HPP__

#include "defs.hpp"
#include "Message.hpp"
#include <cstddef>
#include <string>
#include <unordered_map>

/**
 * 增量式 HTTP/1.1 请求解析状态机
 *
 * 解决原有 Receiver::get_request() 的核心缺陷：
 * 1. 分离请求头解析与请求体解析状态，避免 TCP 分包丢失头部；
 * 2. 所有头部键名归一化为小写，符合 RFC 9110 大小写不敏感要求；
 * 3. 使用无符号 size_t 解析并严格校验 Content-Length 及上限，杜绝负数/OOM；
 * 4. 解析完成后保留缓冲区中多余字节，天然支持 Keep-Alive 与 HTTP Pipelining。
 */
class HttpParser {
public:
    enum class Result {
        NEED_MORE,
        COMPLETE,
        ERROR
    };

private:
    enum class State {
        HEADERS,
        BODY
    };

    State state_;
    std::string buffer_;

    MethodTypes method_type_;
    std::string raw_method_;
    std::string url_;
    std::string version_;
    std::unordered_map<std::string, std::string> headers_;
    size_t expected_body_len_;
    StatusCodes error_status_;

    void reset_current_request();
    bool parse_headers_block(const std::string &headers_str);

public:
    HttpParser();

    /**
     * 向解析缓冲区追加新接收到的原始字节
     */
    void feed(const char *data, size_t len);

    /**
     * 尝试推进状态机解析一个完整请求
     */
    Result parse(Request &out_request);

    /**
     * 若 parse() 返回 ERROR，可通过本方法获取标准 HTTP 错误状态码
     */
    StatusCodes get_error_status() const;

    /**
     * 当前缓冲区是否残留待解析数据（如 Pipelining 的下一条请求）
     */
    bool has_buffered_data() const;

    /**
     * 当前解析缓冲区字节数
     */
    size_t buffered_size() const;

    /**
     * 是否已处于半包请求接收中（用于区分空闲 Keep-Alive 与 Slowloris 慢请求）
     */
    bool is_request_in_progress() const;

    /**
     * 清空状态机和缓冲区
     */
    void clear();
};

#endif
