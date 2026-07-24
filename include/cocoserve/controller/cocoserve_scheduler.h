#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <fstream>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "cocoserve/controller/scheduler_base.h"
#include "cocoserve/controller/profiler.h"
#include "cocoserve/controller/task_queue.h"
#include "cocoserve/controller/worker_registry.h"

namespace cocoserve {
namespace controller {

/**
 * CocoServeScheduler: HERD-variant two-phase scheduler.
 *
 * Phase 1 (plan_thread_): periodically solves a MILP to assign models and
 *   workers into groups.  Two ILP choices:
 *     - HERD ILP (use_distance_ilp_=false, default): same as Shepherd,
 *       maximises minimum burst tolerance, fast to solve.
 *     - Distance ILP (use_distance_ilp_=true): maximises minimum coverage
 *       ratio, heterogeneous-device-aware, demand-adaptive; slower.
 *
 * Phase 2 (thread_): per-worker urgency-weighted EDF batch selection.
 *   No preemption.  NWC defers dispatch only when the next larger batch
 *   can still fit within the deadline and the task is not yet urgent.
 *
 *   score = (b_star / lat_star) * (1 + urgency_alpha * elapsed_frac)
 *   elapsed_frac = clamp((now - arrival_ms) / slo_ms, 0, 1)
 *
 *   NWC: skip if b_next fits deadline AND elapsed_frac < nwc_disable_frac
 */
class CocoServeScheduler : public IScheduler {
public:
    CocoServeScheduler(Profiler&       profiler,
                       TaskQueue&      task_queue,
                       WorkerRegistry& worker_registry,
                       DispatchFn      dispatch_fn,
                       int             interval_ms           = 1,
                       int             q_min                 = 2,
                       int             plan_period_ms        = 1000,
                       int             smoothing_window_ms   = 100,
                       int             num_groups            = 0,
                       double          urgency_alpha         = 3.0,
                       double          nwc_disable_frac      = 0.3,
                       bool            use_distance_ilp      = false,
                       bool            use_urgency_ilp       = false);

    ~CocoServeScheduler() override;

    void start()         override;
    void stop()          override;
    void notify()        override;
    void schedule_once() override;

    void plan_once_for_benchmark();

    std::string name() const override { return "CocoServe"; }

private:
    struct PlanningOverheadScope {
        PlanningOverheadScope(CocoServeScheduler& scheduler,
                              const std::string& stage);

        void finish(const std::string& status);

        CocoServeScheduler& scheduler;
        std::string         stage;
        bool                enabled = false;
        int64_t             wall_start_ms = 0;
        std::chrono::steady_clock::time_point start;
        double              cpu_start_ms = 0.0;
    };

    struct OverheadEvent {
        std::string event;
        std::string stage;
        int64_t     wall_start_ms = 0;
        double      wall_ms = 0.0;
        double      cpu_ms = 0.0;
        bool        active_tick = false;
        int         active_model_count = 0;
        int         worker_count = 0;
        int         idle_worker_count = 0;
        int         dispatch_count = 0;
        int         dispatched_task_count = 0;
        bool        replan_triggered = false;
        std::string status;
    };

    void init_overhead_from_env();
    void record_overhead_event(const OverheadEvent& event);
    void clear_plan_assignment();

    void run_loop();
    void plan_run_loop();
    void solve_herd();
    void solve_distance_ilp();

    std::unordered_map<std::string, int> herd_group_;
    std::unordered_map<std::string, int> worker_group_;
    mutable std::mutex                   herd_mu_;
    std::atomic<bool>                    herd_solved_{false};

    Profiler&       profiler_;
    TaskQueue&      task_queue_;
    WorkerRegistry& worker_registry_;
    DispatchFn      dispatch_fn_;

    int    interval_ms_;
    int    q_min_;
    int    plan_period_ms_;
    int    smoothing_window_ms_;
    int    num_groups_;
    double urgency_alpha_;
    double nwc_disable_frac_;
    bool   use_distance_ilp_;
    bool   use_urgency_ilp_;

    // EMA rate state for distance ILP arrival rate estimation.
    std::unordered_map<std::string, double> ema_rate_;

    std::atomic<bool>       running_{false};
    std::thread             thread_;
    std::mutex              cv_mu_;
    std::condition_variable cv_;

    std::atomic<bool>       plan_running_{false};
    std::atomic<bool>       plan_triggered_{false};
    std::atomic<int64_t>    last_plan_ms_{0};
    std::thread             plan_thread_;
    std::mutex              plan_cv_mu_;
    std::condition_variable plan_cv_;

    bool          overhead_enabled_{false};
    std::ofstream overhead_csv_;
    std::mutex    overhead_mu_;
    uint64_t      overhead_seq_{0};
};

} // namespace controller
} // namespace cocoserve
