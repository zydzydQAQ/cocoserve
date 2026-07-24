#pragma once

#include <asio.hpp>
#include <functional>
#include <memory>
#include <string>
#include <vector>
#include <cstdint>

#include "proto/message.pb.h"

namespace cocoserve {
namespace network {

/**
 * TCP 连接封装，使用 4 字节大端 length prefix 帧格式：
 *   [uint32 big-endian length][protobuf Envelope bytes]
 *
 * 生命周期由 shared_ptr 管理，使用 enable_shared_from_this
 * 以保证异步回调期间对象存活。
 */
class Connection : public std::enable_shared_from_this<Connection> {
public:
    using Ptr          = std::shared_ptr<Connection>;
    using MessageCb    = std::function<void(const coco::Envelope&)>;
    using ErrorCb      = std::function<void(const std::error_code&)>;

    explicit Connection(asio::ip::tcp::socket socket);
    ~Connection();

    // 禁止拷贝
    Connection(const Connection&)            = delete;
    Connection& operator=(const Connection&) = delete;

    /** 开始异步读循环；收到消息时调用 on_message，出错时调用 on_error */
    void start(MessageCb on_message, ErrorCb on_error);

    /**
     * 更新消息回调（不重启读循环）。
     * 在已调用 start() 之后，可以安全地从消息回调内部调用此方法
     * 来切换后续消息的处理函数。
     */
    void set_handlers(MessageCb on_message, ErrorCb on_error);

    /** 异步发送一条 Envelope 消息 */
    void send(const coco::Envelope& env);

    /** 关闭底层 socket */
    void close();

    bool is_open() const { return socket_.is_open(); }

    /** 返回远端地址字符串，形如 "192.168.1.1:9000" */
    std::string remote_endpoint() const;

private:
    void do_read_header();
    void do_read_body(uint32_t length);
    void do_write();

    asio::ip::tcp::socket socket_;
    MessageCb             on_message_;
    ErrorCb               on_error_;

    // 读缓冲
    std::array<uint8_t, 4> header_buf_;
    std::vector<uint8_t>   body_buf_;

    // 写队列（strand 保证顺序）
    asio::strand<asio::any_io_executor> strand_;
    std::vector<std::vector<uint8_t>>   write_queue_;
};

} // namespace network
} // namespace cocoserve
