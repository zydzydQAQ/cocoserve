#include "cocoserve/network/connection.h"

#include <cassert>
#include <cstring>

namespace cocoserve {
namespace network {

namespace {

// Encode uint32 as 4-byte big-endian
void encode_u32(uint32_t v, uint8_t out[4]) {
    out[0] = (v >> 24) & 0xFF;
    out[1] = (v >> 16) & 0xFF;
    out[2] = (v >>  8) & 0xFF;
    out[3] = (v      ) & 0xFF;
}

uint32_t decode_u32(const uint8_t in[4]) {
    return (static_cast<uint32_t>(in[0]) << 24)
         | (static_cast<uint32_t>(in[1]) << 16)
         | (static_cast<uint32_t>(in[2]) <<  8)
         | (static_cast<uint32_t>(in[3])      );
}

} // anonymous namespace

Connection::Connection(asio::ip::tcp::socket socket)
    : socket_(std::move(socket))
    , strand_(asio::make_strand(socket_.get_executor()))
{}

Connection::~Connection() {
    close();
}

void Connection::start(MessageCb on_message, ErrorCb on_error) {
    on_message_ = std::move(on_message);
    on_error_   = std::move(on_error);
    do_read_header();
}

void Connection::set_handlers(MessageCb on_message, ErrorCb on_error) {
    on_message_ = std::move(on_message);
    on_error_   = std::move(on_error);
    // Do NOT call do_read_header() here — read loop is already running
}

void Connection::close() {
    if (socket_.is_open()) {
        std::error_code ec;
        socket_.shutdown(asio::ip::tcp::socket::shutdown_both, ec);
        socket_.close(ec);
    }
}

std::string Connection::remote_endpoint() const {
    try {
        auto ep = socket_.remote_endpoint();
        return ep.address().to_string() + ":" + std::to_string(ep.port());
    } catch (...) {
        return "<closed>";
    }
}

void Connection::do_read_header() {
    auto self = shared_from_this();
    asio::async_read(socket_,
        asio::buffer(header_buf_),
        [this, self](std::error_code ec, std::size_t /*bytes*/) {
            if (ec) {
                if (on_error_) on_error_(ec);
                return;
            }
            uint32_t length = decode_u32(header_buf_.data());
            if (length == 0 || length > 64 * 1024 * 1024) {
                // Reject unreasonable frame sizes (> 64 MB)
                std::error_code bad(asio::error::message_size);
                if (on_error_) on_error_(bad);
                return;
            }
            do_read_body(length);
        });
}

void Connection::do_read_body(uint32_t length) {
    body_buf_.resize(length);
    auto self = shared_from_this();
    asio::async_read(socket_,
        asio::buffer(body_buf_),
        [this, self](std::error_code ec, std::size_t /*bytes*/) {
            if (ec) {
                if (on_error_) on_error_(ec);
                return;
            }
            coco::Envelope env;
            if (!env.ParseFromArray(body_buf_.data(), static_cast<int>(body_buf_.size()))) {
                std::error_code bad(asio::error::invalid_argument);
                if (on_error_) on_error_(bad);
                return;
            }
            if (on_message_) on_message_(env);
            do_read_header();
        });
}

void Connection::send(const coco::Envelope& env) {
    std::string serialized;
    env.SerializeToString(&serialized);

    // Frame = [4-byte big-endian length][payload]
    uint32_t length = static_cast<uint32_t>(serialized.size());
    std::vector<uint8_t> frame(4 + length);
    encode_u32(length, frame.data());
    std::memcpy(frame.data() + 4, serialized.data(), length);

    auto self = shared_from_this();
    asio::post(strand_, [this, self, frame = std::move(frame)]() mutable {
        bool was_empty = write_queue_.empty();
        write_queue_.push_back(std::move(frame));
        if (was_empty) {
            do_write();
        }
    });
}

void Connection::do_write() {
    if (write_queue_.empty()) return;

    auto self = shared_from_this();
    asio::async_write(socket_,
        asio::buffer(write_queue_.front()),
        asio::bind_executor(strand_,
            [this, self](std::error_code ec, std::size_t /*bytes*/) {
                if (ec) {
                    if (on_error_) on_error_(ec);
                    return;
                }
                write_queue_.erase(write_queue_.begin());
                if (!write_queue_.empty()) {
                    do_write();
                }
            }));
}

} // namespace network
} // namespace cocoserve
