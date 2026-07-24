#pragma once

#include <asio.hpp>
#include <string>
#include <memory>
#include <atomic>
#include <thread>
#include <vector>
#include <chrono>

#include "cocoserve/controller/profiler.h"
#include "cocoserve/network/connection.h"
#include "proto/message.pb.h"

namespace cocoserve {
namespace apps {

/**
 * WorkerApp：
 *   - 连接 server，注册所有设备（每设备一个 WorkerApp 实例）
 *   - 接收 WORKER_TASK batch，通过模拟器或外部 MLU runner 执行，
 *     返回 WORKER_RESULT
 */
class WorkerApp {
public:
    WorkerApp(const std::string& server_ip,
              uint16_t           server_port,
              const std::string& device_type,
              uint32_t           device_index,
              const std::string& profiler_csv,
              const std::string& backend = "simulator",
              const std::string& runner_path = "",
              const std::string& worker_name = "");
    ~WorkerApp();

    void run();  // 阻塞直到断开
    void stop();

    std::string worker_id() const { return worker_id_; }

private:
    void connect_and_register();
    void on_message(const coco::Envelope& env);
    void process_batch(const std::vector<coco::Task>& tasks);

    std::string        server_ip_;
    uint16_t           server_port_;
    std::string        device_type_;
    uint32_t           device_index_;
    std::string        worker_id_;
    std::string        worker_name_;
    std::string        backend_;
    std::string        runner_path_;
    controller::Profiler profiler_;

    asio::io_context              ioc_;
    network::Connection::Ptr      conn_;
    std::atomic<bool>             running_{false};

    // Utilization tracking
    std::chrono::steady_clock::time_point run_start_time_;
    std::atomic<int64_t>                  total_busy_us_{0};
};

} // namespace apps
} // namespace cocoserve
