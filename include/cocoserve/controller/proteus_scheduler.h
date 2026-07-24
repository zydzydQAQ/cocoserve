#pragma once

#include <atomic>
#include <thread>
#include <mutex>
#include <condition_variable>
#include <string>
#include <unordered_map>
#include <vector>

#include "cocoserve/controller/scheduler_base.h"
#include "cocoserve/controller/profiler.h"
#include "cocoserve/controller/task_queue.h"
#include "cocoserve/controller/worker_registry.h"

namespace cocoserve {
namespace controller {

/**
 * ProteusScheduler：全局在线 non-work-conserving 调度器。
 * 复现：ASPLOS'24 Proteus。
 *
 * 双线程架构：
 *   控制面（lp_thread_）：事件驱动触发 LP 求解，更新 assignment_；
 *     每当 notify() 被调用（新任务到达）时立即触发，另有 lp_period_ms_ 兜底。
 *   数据面（thread_）：以 interval_ms_ 为周期持续执行 Proteus-AB，
 *     从 assignment_ 读取分配结果，执行 non-work-conserving 派发。
 *
 * 两面通过 assignment_（受 assignment_mu_ 保护）共享数据，彼此不阻塞。
 */
class ProteusScheduler : public IScheduler {
public:
    // lp_period_ms: max interval between LP re-solves (ms). Lower values keep
    // assignment fresh under dynamic workloads at the cost of more CPU.
    // 50ms is a practical balance for SLO windows of 100–1000ms; notify() also
    // triggers the LP immediately on new arrivals so the fallback is rarely hit.
    ProteusScheduler(Profiler&       profiler,
                     TaskQueue&      task_queue,
                     WorkerRegistry& worker_registry,
                     DispatchFn      dispatch_fn,
                     int             interval_ms  = 1,
                     int             lp_period_ms = 50);
    ~ProteusScheduler() override;

    void start()         override;
    void stop()          override;
    void notify()        override;
    void schedule_once() override;

    std::string name() const override { return "Proteus"; }

private:
    // AB 数据面循环（thread_）
    void run_loop();

    // LP 控制面循环（lp_thread_）
    void lp_run_loop();

    /**
     * Phase 1: 求解 LP，更新 assignment_ 和 arrival_rate_ema_。
     * LP 变量 z_{w,m} ≥ 0：worker w 分配给 model m 的吞吐（reqs/ms）。
     * 目标：max Σ urgency_m * z_{w,m}
     * 约束：
     *   Σ_w z_{w,m} ≤ λ_m   （需求上限；λ_m = 到达率 EMA，req/ms）
     *   Σ_m z_{w,m}/C_{w,m} ≤ 1  （worker 利用率上限）
     *   0 ≤ z_{w,m} ≤ C_{w,m}
     * 其中 C_{w,m} = argmax(bs/lat) for SLO-feasible batch sizes.
     * 冷启动时 λ_m 用 total_cap 兜底，保证 LP 可行。
     */
    void solve_assignment();

    /**
     * Phase 2: 对每个空闲 worker 执行 Proteus-AB（二幂次 batch，non-work-conserving）。
     */
    void apply_ab_per_worker();

    Profiler&       profiler_;
    TaskQueue&      task_queue_;
    WorkerRegistry& worker_registry_;
    DispatchFn      dispatch_fn_;
    int             interval_ms_;
    int             lp_period_ms_;   // LP 控制面兜底周期（ms）

    // assignment_[model] = {worker_id, ...}（LP 求解结果）
    // arrival_rate_ema_[model] = per-model arrival rate EMA（req/ms）
    // Both are protected by assignment_mu_.
    std::unordered_map<std::string, std::vector<std::string>> assignment_;
    std::unordered_map<std::string, double>                   arrival_rate_ema_;
    std::mutex      assignment_mu_;

    // AB 数据面线程
    std::atomic<bool>       running_{false};
    std::thread             thread_;
    std::mutex              cv_mu_;
    std::condition_variable cv_;

    // LP 控制面线程
    std::atomic<bool>       lp_running_{false};
    std::atomic<bool>       lp_triggered_{false};
    std::thread             lp_thread_;
    std::mutex              lp_cv_mu_;
    std::condition_variable lp_cv_;
};

} // namespace controller
} // namespace cocoserve
