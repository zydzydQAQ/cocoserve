#pragma once

#include <asio.hpp>
#include <string>
#include <vector>
#include <queue>
#include <unordered_map>
#include <memory>
#include <mutex>
#include <condition_variable>
#include <atomic>
#include <chrono>
#include <thread>

#include "cocoserve/network/connection.h"
#include "proto/message.pb.h"

namespace cocoserve {
namespace apps {

class ClientAppMetricsTestPeer;

// 每个 worker 在本次客户端测量窗口内的忙碌统计
struct WorkerStat {
    std::string worker_id;
    int64_t     first_busy_ms{-1};  // 窗口内第一条结果携带的累计值（窗口起点）
    int64_t     last_busy_ms{0};    // 窗口内最后一条结果携带的累计值（窗口终点）
    // 时序快照：(end_time_ms, 累计 worker_busy_ms)，按 end_time_ms 单调递增
    std::vector<std::pair<int64_t, int64_t>> busy_timeline;
};

struct TaskRecord {
    uint64_t    task_id;
    int64_t     arrival_time_ms;
    int64_t     end_time_ms{0};
    uint32_t    latency_slo_ms;
    std::string target_model;   // 用于 retry 时复用相同模型
    bool        success{false};
    bool        completed{false};
};

struct Metrics {
    double effective_throughput{0.0};  // successful tasks / elapsed seconds
    double avg_latency_ms{0.0};
    double p25_ms{0.0};
    double p50_ms{0.0};
    double p75_ms{0.0};
    double p95_ms{0.0};
    double p99_ms{0.0};
    double success_avg_latency_ms{0.0};
    double success_p25_ms{0.0};
    double success_p50_ms{0.0};
    double success_p75_ms{0.0};
    double success_p95_ms{0.0};
    double success_p99_ms{0.0};
    int    total_tasks{0};
    int    success_count{0};
    int    executed_count{0};
    int    executed_slo_miss_count{0};
    int    rejected_count{0};
    int    missing_count{0};
    double elapsed_seconds{0.0};
};

/**
 * ClientApp：
 *   - 连接 server
 *   - 支持五种发送方式：
 *       1 = burst（task_num 个任务一次性发送）
 *       2 = trace_poisson（精确回放 Poisson CSV，task_num=秒数）
 *       3 = trace_mmpp（精确回放 MMPP CSV，task_num=秒数）
 *       4 = trace_poisson + retry（Poisson 初始发送，success=false 时自动重发直到全部成功）
 *       5 = trace_mmpp   + retry（MMPP 初始发送，success=false 时自动重发直到全部成功）
 */
class ClientApp {
public:
    ClientApp(const std::string& server_ip,
              uint16_t           server_port,
              const std::string& image_path,
              uint32_t           latency_slo_ms,
              int                task_num,
              int                send_method,
              const std::string& workload_csv = "");  // used by trace replay methods
    ~ClientApp();

    void run();
    void stop();

    Metrics compute_metrics() const;
    void    print_metrics() const;
    void    print_metrics_csv() const;

private:
    friend class ClientAppMetricsTestPeer;

    void connect();
    void send_tasks();
    void send_burst();                             // method 1: all tasks at t=0
    void send_trace_poisson();                     // method 2: exact replay from Poisson CSV
    void send_trace_mmpp();                        // method 3: exact replay from MMPP CSV
    void send_trace_with_retry(int base_method);   // method 4/5: trace + auto-retry on failure
    void replay_trace_csv(const char* label);

    void retry_worker();                           // background thread: drains retry_queue_

    void on_message(const coco::Envelope& env);
    void send_task(const coco::Task& task);

    std::string  server_ip_;
    uint16_t     server_port_;
    std::string  image_path_;
    uint32_t     latency_slo_ms_;
    int          task_num_;
    int          send_method_;
    std::string  workload_csv_;

    // retry 模式专属
    bool              retry_on_failure_{false};
    int               original_task_num_{0};   // 原始发送的任务数（metrics 分母）
    std::atomic<int>  success_count_{0};        // 最终 success=true 的原始任务数

    // retry 队列：on_message 将失败任务推入，retry_worker 取出重发
    std::mutex              retry_mu_;
    std::condition_variable retry_cv_;
    std::queue<coco::Task>  retry_queue_;
    std::atomic<bool>       retry_done_{false};  // 通知 retry_worker 退出
    std::thread             retry_thread_;

    static const std::vector<std::string> kModels;

    asio::io_context         ioc_;
    network::Connection::Ptr conn_;

    std::atomic<uint64_t> next_task_id_{1};

    mutable std::mutex                               records_mu_;
    std::unordered_map<uint64_t, TaskRecord>         records_;       // protected by records_mu_
    std::vector<double>                              executed_latencies_; // protected by records_mu_
    std::vector<double>                              success_latencies_; // protected by records_mu_
    int                                              executed_count_{0}; // protected by records_mu_
    int                                              executed_slo_miss_count_{0}; // protected by records_mu_
    int                                              rejected_count_{0}; // protected by records_mu_
    int64_t                                          first_arrival_ms_{INT64_MAX}; // protected by records_mu_
    std::unordered_map<std::string, WorkerStat>      worker_stats_;  // protected by records_mu_
    std::atomic<int>                                 received_count_{0};
    std::atomic<bool>                                all_sent_{false};

    std::chrono::steady_clock::time_point start_time_;
    std::chrono::steady_clock::time_point end_time_;
};

} // namespace apps
} // namespace cocoserve
