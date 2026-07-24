#include "cocoserve/apps/client_app.h"

#include <iostream>
#include <fstream>
#include <sstream>
#include <iomanip>
#include <algorithm>
#include <numeric>
#include <thread>
#include <chrono>
#include <stdexcept>

namespace cocoserve {
namespace apps {

// Round-robin model list
const std::vector<std::string> ClientApp::kModels = {
    "alexnet", "inception_v1", "inception_v3", "mobileNet",
    "resnet18_v1", "resnet34_v1", "resnet101_v2", "resnet152_v2",
    "squeezenet", "vgg16", "vgg19"
};

static int64_t now_ms_wall() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
}

// Load up to max_seconds integers from a per-second count CSV (one int per line).
// Used by send_trace_poisson / send_trace_mmpp (method 2/3).
static std::vector<int> load_second_counts(const std::string& path, int max_seconds) {
    std::ifstream f(path);
    if (!f.is_open())
        throw std::runtime_error("ClientApp: cannot open trace CSV: " + path);

    std::vector<int> counts;
    counts.reserve(max_seconds);
    std::string line;
    while (static_cast<int>(counts.size()) < max_seconds && std::getline(f, line)) {
        if (line.empty()) continue;
        try { counts.push_back(std::stoi(line)); }
        catch (...) { counts.push_back(0); }
    }
    return counts;
}

static void fill_latency_stats(const std::vector<double>& samples,
                               double& avg,
                               double& p25,
                               double& p50,
                               double& p75,
                               double& p95,
                               double& p99) {
    std::vector<double> latencies = samples;
    if (latencies.empty()) return;

    std::sort(latencies.begin(), latencies.end());
    avg = std::accumulate(latencies.begin(), latencies.end(), 0.0)
        / latencies.size();

    auto percentile = [&](double p) -> double {
        std::size_t idx = static_cast<std::size_t>(p * (latencies.size() - 1));
        return latencies[idx];
    };
    p25 = percentile(0.25);
    p50 = percentile(0.50);
    p75 = percentile(0.75);
    p95 = percentile(0.95);
    p99 = percentile(0.99);
}

ClientApp::ClientApp(const std::string& server_ip,
                     uint16_t           server_port,
                     const std::string& image_path,
                     uint32_t           latency_slo_ms,
                     int                task_num,
                     int                send_method,
                     const std::string& workload_csv)
    : server_ip_(server_ip)
    , server_port_(server_port)
    , image_path_(image_path)
    , latency_slo_ms_(latency_slo_ms)
    , task_num_(task_num)
    , send_method_(send_method)
    , workload_csv_(workload_csv)
    , retry_on_failure_(send_method == 4 || send_method == 5)
{}

ClientApp::~ClientApp() {
    stop();
}

void ClientApp::run() {
    connect();
    start_time_ = std::chrono::steady_clock::now();

    // Run io_context in background thread
    std::thread io_thread([this] { ioc_.run(); });

    // Send tasks in the main thread (methods 4/5 also start the retry_thread internally)
    send_tasks();
    all_sent_ = true;

    // Determine how many completions to wait for
    if (retry_on_failure_) {
        // original_task_num_ was set in send_trace_with_retry; wait for all to succeed
        // Timeout: 10 minutes — generous enough for heavy retry workloads
        auto wait_deadline = std::chrono::steady_clock::now()
                             + std::chrono::minutes(10);
        while (success_count_.load() < original_task_num_) {
            if (std::chrono::steady_clock::now() > wait_deadline) {
                int missing = original_task_num_ - success_count_.load();
                std::cerr << "[Client] Timeout (retry mode): " << missing
                          << " task(s) never succeeded. Exiting.\n";
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }

        // Signal retry_worker to stop and wait for it
        {
            std::lock_guard<std::mutex> lk(retry_mu_);
            retry_done_ = true;
        }
        retry_cv_.notify_all();
        if (retry_thread_.joinable()) retry_thread_.join();

    } else {
        // Non-retry: wait until all sent tasks have received any response
        int actual_sent;
        {
            std::lock_guard<std::mutex> lk(records_mu_);
            actual_sent = static_cast<int>(records_.size());
        }
        auto wait_deadline = std::chrono::steady_clock::now()
                             + std::chrono::milliseconds(
                                   static_cast<int64_t>(latency_slo_ms_) * 4 + 10000);
        while (received_count_.load() < actual_sent) {
            if (std::chrono::steady_clock::now() > wait_deadline) {
                int missing = actual_sent - received_count_.load();
                std::cerr << "[Client] Timeout: " << missing
                          << " task(s) never responded. Exiting.\n";
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    }

    end_time_ = std::chrono::steady_clock::now();

    stop();
    if (io_thread.joinable()) io_thread.join();

    print_metrics();
    print_metrics_csv();
}

void ClientApp::stop() {
    if (conn_) conn_->close();
    ioc_.stop();
}

void ClientApp::connect() {
    asio::ip::tcp::resolver resolver(ioc_);
    auto endpoints = resolver.resolve(server_ip_, std::to_string(server_port_));

    asio::ip::tcp::socket socket(ioc_);
    asio::connect(socket, endpoints);  // synchronous connect
    conn_ = std::make_shared<network::Connection>(std::move(socket));

    conn_->start(
        [this](const coco::Envelope& env) { on_message(env); },
        [](const std::error_code& ec) {
            std::cerr << "[Client] Connection error: " << ec.message() << std::endl;
        });

    // Send CLIENT_REGISTER
    coco::Envelope reg_env;
    reg_env.set_type(coco::CLIENT_REGISTER);
    conn_->send(reg_env);

    std::cout << "[Client] Connected to " << server_ip_ << ":" << server_port_ << std::endl;
}

void ClientApp::send_tasks() {
    switch (send_method_) {
        case 1: send_burst();                   break;
        case 2: send_trace_poisson();           break;
        case 3: send_trace_mmpp();              break;
        case 4: send_trace_with_retry(2);       break;
        case 5: send_trace_with_retry(3);       break;
        default:
            throw std::invalid_argument("send_method must be 1-5");
    }
}

void ClientApp::send_burst() {
    int model_idx = 0;
    for (int i = 0; i < task_num_; ++i) {
        coco::Task task;
        task.set_task_id(next_task_id_++);
        task.set_image_path(image_path_);
        task.set_target_model(kModels[model_idx % kModels.size()]);
        task.set_latency_slo_ms(latency_slo_ms_);
        task.set_arrival_time_ms(now_ms_wall());
        ++model_idx;

        send_task(task);
    }
    std::cout << "[Client] Burst sent " << task_num_ << " tasks" << std::endl;
}

void ClientApp::replay_trace_csv(const char* label) {
    // Exact replay: send precisely n_s tasks per second as specified in the CSV.
    // Tasks within each second are distributed evenly across 1000 x 1ms slots:
    //   base = n_s / 1000  tasks per slot (floor)
    //   first (n_s % 1000) slots each carry one extra task
    // This guarantees sum(sent) == sum(CSV counts) exactly, making every
    // scheduler run receive the identical workload for a fair comparison.
    int max_seconds = (task_num_ > 0) ? task_num_ : 60;
    auto counts = load_second_counts(workload_csv_, max_seconds);

    int model_idx = 0, sent = 0;
    for (int n_s : counts) {
        int base  = n_s / 1000;
        int extra = n_s % 1000;
        for (int slot = 0; slot < 1000; ++slot) {
            auto t0 = std::chrono::steady_clock::now();
            int tasks_this_slot = base + (slot < extra ? 1 : 0);
            for (int i = 0; i < tasks_this_slot; ++i) {
                coco::Task task;
                task.set_task_id(next_task_id_++);
                task.set_image_path(image_path_);
                task.set_target_model(kModels[model_idx % kModels.size()]);
                task.set_latency_slo_ms(latency_slo_ms_);
                task.set_arrival_time_ms(now_ms_wall());
                ++model_idx;
                ++sent;
                send_task(task);
            }
            std::this_thread::sleep_until(t0 + std::chrono::milliseconds(1));
        }
    }
    std::cout << "[Client] " << label << " sent " << sent
              << " tasks over " << counts.size() << "s" << std::endl;
}

void ClientApp::send_trace_poisson() {
    replay_trace_csv("Trace-Poisson");
}

void ClientApp::send_trace_mmpp() {
    replay_trace_csv("Trace-MMPP");
}

void ClientApp::send_trace_with_retry(int base_method) {
    // Precompute original task count directly from the CSV *before* any thread
    // starts. on_message() checks (success_count_ < original_task_num_) to
    // decide whether to count a success; if original_task_num_ were still 0
    // during the trace, every success would be silently dropped.
    {
        int max_s = (task_num_ > 0) ? task_num_ : 60;
        auto counts = load_second_counts(workload_csv_, max_s);
        original_task_num_ = 0;
        for (int c : counts) original_task_num_ += c;
    }
    std::cout << "[Client] Retry mode: original_task_num=" << original_task_num_ << std::endl;

    retry_thread_ = std::thread([this] { retry_worker(); });

    const char* label = (base_method == 2) ? "Trace-Poisson+Retry" : "Trace-MMPP+Retry";
    replay_trace_csv(label);
}

// Background thread: takes failed tasks from retry_queue_ and re-sends them.
void ClientApp::retry_worker() {
    while (true) {
        coco::Task task;
        {
            std::unique_lock<std::mutex> lk(retry_mu_);
            retry_cv_.wait(lk, [this] {
                return !retry_queue_.empty() || retry_done_.load();
            });
            if (retry_queue_.empty()) break;  // retry_done_ set and queue drained
            task = retry_queue_.front();
            retry_queue_.pop();
        }
        // Assign a fresh task_id and current arrival_time for the retry attempt
        task.set_task_id(next_task_id_++);
        task.set_arrival_time_ms(now_ms_wall());
        send_task(task);
    }
}

void ClientApp::send_task(const coco::Task& task) {
    {
        std::lock_guard<std::mutex> lk(records_mu_);
        records_.emplace(task.task_id(),
                         TaskRecord{task.task_id(),
                                    task.arrival_time_ms(),
                                    0,
                                    task.latency_slo_ms(),
                                    task.target_model(),
                                    false, false});
        if (task.arrival_time_ms() > 0)
            first_arrival_ms_ = std::min(first_arrival_ms_, task.arrival_time_ms());
    }

    coco::Request req;
    *req.add_tasks() = task;

    coco::Envelope env;
    env.set_type(coco::TASK_REQUEST);
    env.set_payload(req.SerializeAsString());
    conn_->send(env);
}

void ClientApp::on_message(const coco::Envelope& env) {
    if (env.type() != coco::TASK_RESPONSE) return;

    coco::Response resp;
    resp.ParseFromString(env.payload());

    std::vector<coco::Task> to_retry;

    for (const auto& result : resp.results()) {
        {
            std::lock_guard<std::mutex> lk(records_mu_);

            const std::string& wid = result.worker_id();
            if (!wid.empty()) {
                auto& ws = worker_stats_[wid];
                ws.worker_id = wid;
                if (ws.first_busy_ms < 0) {
                    ws.first_busy_ms = result.worker_busy_ms();
                }
                ws.last_busy_ms = result.worker_busy_ms();
                ws.busy_timeline.push_back({result.end_time_ms(), result.worker_busy_ms()});
            }

            auto it = records_.find(result.task_id());
            if (it != records_.end() && !it->second.completed) {
                auto& rec = it->second;
                rec.end_time_ms = result.end_time_ms();
                rec.success     = result.success();
                rec.completed   = true;
                received_count_++;

                const bool executed = !result.worker_id().empty();
                const double latency_ms = std::max(
                    0.0,
                    static_cast<double>(rec.end_time_ms - rec.arrival_time_ms));

                if (executed) {
                    executed_latencies_.push_back(latency_ms);
                    executed_count_++;
                    if (!result.success()) executed_slo_miss_count_++;
                } else if (!result.success()) {
                    rejected_count_++;
                }

                if (retry_on_failure_) {
                    if (result.success()) {
                        success_latencies_.push_back(latency_ms);
                        if (success_count_.load() < original_task_num_) {
                            success_count_++;
                        }
                    } else {
                        coco::Task retry_task;
                        retry_task.set_image_path(image_path_);
                        retry_task.set_target_model(rec.target_model);
                        retry_task.set_latency_slo_ms(latency_slo_ms_);
                        to_retry.push_back(std::move(retry_task));
                    }
                    records_.erase(it);  // 完成即删，保持 records_ 大小有界
                } else {
                    if (result.success()) {
                        success_latencies_.push_back(latency_ms);
                    }
                }
            }
        }
    }

    if (!to_retry.empty()) {
        {
            std::lock_guard<std::mutex> rl(retry_mu_);
            for (auto& t : to_retry) retry_queue_.push(std::move(t));
        }
        retry_cv_.notify_all();
    }
}

Metrics ClientApp::compute_metrics() const {
    std::lock_guard<std::mutex> lk(records_mu_);
    Metrics m;

    // In retry mode, report original task count as total_tasks so that
    // goodput_pct and energy_per_req use the correct denominator.
    // success_latencies_ accumulates one entry per successful completion in both
    // retry and non-retry modes (retry records are erased from records_ after
    // processing, so we can no longer scan them here).
    if (retry_on_failure_) {
        m.total_tasks   = original_task_num_;
        m.success_count = std::min(success_count_.load(), original_task_num_);
    } else {
        m.total_tasks   = static_cast<int>(records_.size());
        m.success_count = static_cast<int>(success_latencies_.size());
    }
    m.executed_count          = executed_count_;
    m.executed_slo_miss_count = executed_slo_miss_count_;
    m.rejected_count          = rejected_count_;
    m.missing_count           = std::max(
        0, m.total_tasks - m.executed_count - m.rejected_count);

    double elapsed = std::chrono::duration<double>(end_time_ - start_time_).count();
    m.elapsed_seconds = elapsed > 0 ? elapsed : 1.0;

    m.effective_throughput = m.success_count / m.elapsed_seconds;

    // latency_* reports executed-request latency, including worker-completed
    // SLO misses. success_latency_* preserves the previous success-only view.
    fill_latency_stats(executed_latencies_,
                       m.avg_latency_ms,
                       m.p25_ms,
                       m.p50_ms,
                       m.p75_ms,
                       m.p95_ms,
                       m.p99_ms);
    fill_latency_stats(success_latencies_,
                       m.success_avg_latency_ms,
                       m.success_p25_ms,
                       m.success_p50_ms,
                       m.success_p75_ms,
                       m.success_p95_ms,
                       m.success_p99_ms);
    return m;
}

void ClientApp::print_metrics() const {
    auto m = compute_metrics();
    std::cout << "\n===== Metrics =====\n"
              << "Total tasks     : " << m.total_tasks      << "\n"
              << "Success count   : " << m.success_count    << "\n"
              << "Executed count  : " << m.executed_count   << "\n"
              << "Executed misses : " << m.executed_slo_miss_count << "\n"
              << "Rejected count  : " << m.rejected_count   << "\n"
              << "Missing count   : " << m.missing_count    << "\n"
              << "Elapsed(s)      : " << m.elapsed_seconds  << "\n"
              << "Effective tput  : " << m.effective_throughput << " tasks/s\n"
              << "Latency p25(ms) : " << m.p25_ms           << "\n"
              << "Latency p50(ms) : " << m.p50_ms           << "\n"
              << "Latency p75(ms) : " << m.p75_ms           << "\n"
              << "Latency p95(ms) : " << m.p95_ms           << "\n"
              << "Latency p99(ms) : " << m.p99_ms           << "\n"
              << "Latency avg(ms) : " << m.avg_latency_ms   << "\n"
              << "Success p99(ms) : " << m.success_p99_ms   << "\n"
              << "Success avg(ms) : " << m.success_avg_latency_ms << "\n"
              << "===================\n";
}

void ClientApp::print_metrics_csv() const {
    auto m = compute_metrics();
    double elapsed_ms = m.elapsed_seconds * 1000.0;

    // ---- Summary block ----
    std::cout << "[METRICS_BEGIN]\n"
              << "metric,value\n"
              << "total_tasks,"          << m.total_tasks                         << "\n"
              << "success_count,"        << m.success_count                       << "\n"
              << "executed_count,"       << m.executed_count                      << "\n"
              << "executed_slo_miss_count,"
                                         << m.executed_slo_miss_count             << "\n"
              << "rejected_count,"       << m.rejected_count                      << "\n"
              << "missing_count,"        << m.missing_count                       << "\n"
              << "elapsed_seconds,"      << std::fixed << std::setprecision(3)
                                         << m.elapsed_seconds                     << "\n"
              << "effective_throughput," << std::setprecision(3)
                                         << m.effective_throughput                << "\n"
              << "latency_p25_ms,"       << std::setprecision(3) << m.p25_ms      << "\n"
              << "latency_p50_ms,"       << m.p50_ms                              << "\n"
              << "latency_p75_ms,"       << m.p75_ms                              << "\n"
              << "latency_p95_ms,"       << m.p95_ms                              << "\n"
              << "latency_p99_ms,"       << m.p99_ms                              << "\n"
              << "latency_avg_ms,"       << m.avg_latency_ms                      << "\n"
              << "success_latency_p25_ms,"
                                         << m.success_p25_ms                      << "\n"
              << "success_latency_p50_ms,"
                                         << m.success_p50_ms                      << "\n"
              << "success_latency_p75_ms,"
                                         << m.success_p75_ms                      << "\n"
              << "success_latency_p95_ms,"
                                         << m.success_p95_ms                      << "\n"
              << "success_latency_p99_ms,"
                                         << m.success_p99_ms                      << "\n"
              << "success_latency_avg_ms,"
                                         << m.success_avg_latency_ms              << "\n"
              << "goodput_pct,"
                  << std::setprecision(2)
                  << (m.total_tasks > 0
                          ? 100.0 * m.success_count / m.total_tasks
                          : 0.0)                                                  << "\n"
              << "slo_violation_pct,"
                  << (m.total_tasks > 0
                          ? 100.0 * (m.total_tasks - m.success_count)
                                / m.total_tasks
                          : 100.0)                                                << "\n"
              << "[METRICS_END]\n";

    // ---- Per-worker utilization block ----
    std::cout << "[WORKERS_BEGIN]\n"
              << "worker_id,window_busy_ms,elapsed_ms,utilization_pct\n";
    {
        std::lock_guard<std::mutex> lk(records_mu_);
        for (const auto& kv : worker_stats_) {
            const auto& ws = kv.second;
            int64_t window_busy = ws.last_busy_ms - std::max(ws.first_busy_ms, int64_t(0));
            double util = elapsed_ms > 0
                ? 100.0 * window_busy / elapsed_ms : 0.0;
            std::cout << ws.worker_id << ","
                      << window_busy  << ","
                      << static_cast<int64_t>(elapsed_ms) << ","
                      << std::fixed << std::setprecision(1) << util << "\n";
        }
    }
    std::cout << "[WORKERS_END]\n";

    // ---- Per-second energy series block ----
    // 以第一个任务的 arrival_time_ms 作为 t=0 基准（对齐 μ-serve 论文 §4.1：
    // 能耗窗口 = 第一个请求到达 → 最后一个响应返回），
    // 每秒采样一次各 worker 的瞬时利用率，输出给后处理脚本计算能耗。
    // retry 模式下能耗窗口自然延伸至最后一次重试完成，正确反映全部 worker 活动。
    {
        std::lock_guard<std::mutex> lk(records_mu_);

        // 找全局 t0：由 send_task() 在发送第一个任务时记录，避免扫 records_
        // （retry 模式下已完成的 record 会被删除，无法再扫全表）
        int64_t t0_ms = first_arrival_ms_;
        if (worker_stats_.empty() || t0_ms == INT64_MAX) {
            std::cout << "[ENERGY_SERIES_BEGIN]\n"
                      << "second,worker_id,util_pct\n"
                      << "[ENERGY_SERIES_END]\n";
        } else {
            // 确定 trace 秒数：以最晚 end_time_ms 推算，
            // 并确保覆盖完整客户端会话（发送+超时等待），对齐 μ-serve §4.1：
            // 服务窗口 = 第一个请求到达 → 客户端会话结束（最后响应或超时）。
            // 若最后一个响应很早就到达（overloaded调度器只完成少量任务），
            // 仍需将剩余时间计为 idle 功率，避免"早失败=假节能"的错误结论。
            int64_t t_max_ms = 0;
            for (const auto& kv : worker_stats_) {
                if (!kv.second.busy_timeline.empty()) {
                    t_max_ms = std::max(t_max_ms, kv.second.busy_timeline.back().first);
                }
            }
            t_max_ms = std::max(t_max_ms, t0_ms + static_cast<int64_t>(elapsed_ms));
            int trace_secs = static_cast<int>((t_max_ms - t0_ms) / 1000) + 1;

            std::cout << "[ENERGY_SERIES_BEGIN]\n"
                      << "second,worker_id,util_pct\n";

            for (const auto& kv : worker_stats_) {
                const auto& ws = kv.second;
                if (ws.busy_timeline.empty()) continue;

                // 在时序中查找某时刻之前的最后一个累计 busy_ms
                auto busy_at = [&](int64_t t_abs_ms) -> int64_t {
                    int64_t val = 0;
                    for (const auto& snap : ws.busy_timeline) {
                        if (snap.first <= t_abs_ms) val = snap.second;
                        else break;
                    }
                    return val;
                };

                for (int s = 0; s < trace_secs; ++s) {
                    int64_t sec_start = t0_ms + static_cast<int64_t>(s)     * 1000;
                    int64_t sec_end   = t0_ms + static_cast<int64_t>(s + 1) * 1000;
                    int64_t busy_start = busy_at(sec_start);
                    int64_t busy_end   = busy_at(sec_end);
                    int64_t delta_busy = busy_end - busy_start;
                    double util = std::min(100.0, std::max(0.0,
                                      static_cast<double>(delta_busy) / 10.0));  // /1000*100
                    std::cout << s << "," << ws.worker_id << ","
                              << std::fixed << std::setprecision(2) << util << "\n";
                }
            }

            std::cout << "[ENERGY_SERIES_END]\n";
        }
    }
}

} // namespace apps
} // namespace cocoserve
