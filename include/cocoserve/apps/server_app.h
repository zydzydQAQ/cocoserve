#pragma once

#include <asio.hpp>
#include <memory>
#include <string>
#include <unordered_map>
#include <mutex>
#include <functional>

#include "cocoserve/controller/profiler.h"
#include "cocoserve/controller/task_queue.h"
#include "cocoserve/controller/worker_registry.h"
#include "cocoserve/controller/scheduler_base.h"
#include "cocoserve/network/connection.h"
#include "proto/message.pb.h"

namespace cocoserve {
namespace apps {

/**
 * ServerApp：
 *   - 监听端口，同时接受 client 和 worker 连接
 *   - 通过首条 Envelope 的 type 字段区分连接角色
 *   - 维护 client 连接映射（task_id -> client connection）
 *   - 运行可插拔调度器（Clockwork/Proteus/Shepherd/CocoServe）
 *   - 将 worker 结果路由回对应 client
 */
class ServerApp {
public:
    explicit ServerApp(
        uint16_t                        port,
        const std::string&              profiler_csv,
        controller::SchedulerType       sched_type = controller::SchedulerType::Clockwork);
    ~ServerApp();

    /** 阻塞运行，直到收到停止信号 */
    void run();

    void stop();

private:
    void do_accept();
    void on_new_connection(asio::ip::tcp::socket socket);

    // 处理来自 client 的消息
    void on_client_message(network::Connection::Ptr conn,
                           const coco::Envelope& env);
    // 处理来自 worker 的消息
    void on_worker_message(network::Connection::Ptr conn,
                           const coco::Envelope& env,
                           const std::string&    worker_id);

    // 调度器回调：将 batch 发往对应 worker
    void dispatch_to_worker(const std::string& worker_id,
                            const std::vector<coco::Task>& tasks);

    // Clockwork admission control: send an immediate failure response for a
    // task that cannot meet its SLO given current worker availability.
    void reject_task(network::Connection::Ptr conn, const coco::Task& task);

    asio::io_context           ioc_;
    asio::ip::tcp::acceptor    acceptor_;

    controller::Profiler        profiler_;
    controller::TaskQueue       task_queue_;
    controller::WorkerRegistry  worker_registry_;
    std::unique_ptr<controller::IScheduler> scheduler_;

    // task_id -> client connection（用于回写结果）
    std::mutex                                               clients_mu_;
    std::unordered_map<uint64_t, network::Connection::Ptr>  pending_tasks_;

    std::atomic<uint64_t> next_task_id_{1};
};

} // namespace apps
} // namespace cocoserve
