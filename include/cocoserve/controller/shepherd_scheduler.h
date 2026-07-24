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
 * ShepherdScheduler：HERD 分组 + FLEX 组内在线调度（NSDI'23 Shepherd）。
 *
 * HERD（层 1）：后台周期线程，用 HiGHS 求解 ILP，将 model 和 worker 各自划入
 *   G = min(W, M) 个组，最大化最小 burst tolerance。组映射固定后 FLEX 仅在组内调度。
 *
 * FLEX（层 2）：在线 work-conserving 调度，优先选择最大可行 batch：
 *   b_m* = max{ b (2^k) : now + latency(m, b) ≤ deadline(head_m) }
 *   m*   = argmax_m b_m*（仅考虑与当前 worker 同组的 model）
 * 支持抢占：若新候选 batch 大小 ≥ λ × 当前 batch 大小（λ ≈ 3.03），则抢占。
 */
class ShepherdScheduler : public IScheduler {
public:
    ShepherdScheduler(Profiler&       profiler,
                      TaskQueue&      task_queue,
                      WorkerRegistry& worker_registry,
                      DispatchFn      dispatch_fn,
                      int             interval_ms  = 1,
                      double          lambda       = 3.03,
                      int             num_groups   = 0,    // 0 = auto (min(W,M))
                      int             herd_period_ms = 5000);
    ~ShepherdScheduler() override;

    void start()         override;
    void stop()          override;
    void notify()        override;
    void schedule_once() override;

    std::string name() const override { return "Shepherd"; }

private:
    /** 当前正在执行的 batch 信息（用于抢占判断） */
    struct RunningBatch {
        std::string              model;
        std::vector<coco::Task>  tasks;
        TimePoint                start_time;
        double                   latency_ms;
    };

    // ---- FLEX 相关 ----

    void run_loop();
    void flex_dispatch();

    bool find_best_batch(const WorkerInfo& worker,
                         std::string&      out_model,
                         int&              out_bs) const;

    void check_preemptions();

    // ---- HERD 相关 ----

    /** 后台 HERD 线程主循环：每 herd_period_ms_ 触发一次 solve_herd() */
    void herd_run_loop();

    /**
     * 求解 HERD ILP（HiGHS）：
     *   变量：x[m][j] ∈ {0,1}（model m 在 group j），y[w][j] ∈ {0,1}（worker w 在 group j），z ∈ R≥0
     *   目标：max z
     *   约束：
     *     Σ_j x[m][j] = 1 ∀m
     *     Σ_j y[w][j] = 1 ∀w
     *     Σ_w y[w][j] − W·x[m][j] − throughput_m·z ≥ −W ∀m,j  (big-M burst tolerance)
     * 结果存入 herd_group_ / worker_group_。失败则回退至单组。
     */
    void solve_herd();

    // ---- 数据成员 ----

    Profiler&       profiler_;
    TaskQueue&      task_queue_;
    WorkerRegistry& worker_registry_;
    DispatchFn      dispatch_fn_;
    int             interval_ms_;
    double          lambda_;         // 抢占阈值，论文最优约 3.03
    int             num_groups_;     // 0 = auto
    int             herd_period_ms_; // HERD ILP 重解周期（ms）

    // FLEX 运行中 batch 跟踪（抢占用）
    std::unordered_map<std::string, RunningBatch> running_;
    std::mutex                                    running_mu_;

    // HERD 分组结果（受 herd_mu_ 保护）
    std::unordered_map<std::string, int> herd_group_;   // model  → group id
    std::unordered_map<std::string, int> worker_group_; // worker → group id
    mutable std::mutex                   herd_mu_;
    std::atomic<bool>                    herd_solved_{false};

    // FLEX 数据面线程
    std::atomic<bool>       running_flag_{false};
    std::thread             thread_;
    std::mutex              cv_mu_;
    std::condition_variable cv_;

    // HERD 控制面线程
    std::atomic<bool>       herd_running_{false};
    std::thread             herd_thread_;
    std::mutex              herd_cv_mu_;
    std::condition_variable herd_cv_;
};

} // namespace controller
} // namespace cocoserve
