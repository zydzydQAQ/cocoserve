#pragma once

#include <atomic>
#include <thread>
#include <mutex>
#include <condition_variable>

#include "cocoserve/controller/scheduler_base.h"
#include "cocoserve/controller/profiler.h"
#include "cocoserve/controller/task_queue.h"
#include "cocoserve/controller/worker_registry.h"

namespace cocoserve {
namespace controller {

/**
 * ClockworkScheduler：EDF-batching 调度器（复现 OSDI'20 Clockwork 核心思路）。
 *
 * 调度逻辑（每个调度周期）:
 *   对每个非空模型队列:
 *     1. 取队头任务 head（最早到达，SLO 相同则 deadline 最早）
 *     2. 找该模型 device_type 中 estimated_free_time 最小的 worker
 *     3. eft = max(now, worker.free_time)
 *     4. 从大到小遍历 batch size，找满足
 *          eft + latency(model, device_type, bs) <= head.deadline
 *        且队列任务数 >= bs 的最大 bs
 *     5. 若找到合法 bs，弹出 bs 个任务，发送给 worker，更新 free_time
 *
 * 调度器在独立线程中以 interval_ms 为周期循环；也可通过 notify() 立即触发。
 */
class ClockworkScheduler : public IScheduler {
public:
    ClockworkScheduler(Profiler&       profiler,
                       TaskQueue&      task_queue,
                       WorkerRegistry& worker_registry,
                       DispatchFn      dispatch_fn,
                       int             interval_ms = 1);
    ~ClockworkScheduler() override;

    void start()         override;
    void stop()          override;
    void notify()        override;
    void schedule_once() override;

    std::string name() const override { return "Clockwork"; }

private:
    void run_loop();

    Profiler&       profiler_;
    TaskQueue&      task_queue_;
    WorkerRegistry& worker_registry_;
    DispatchFn      dispatch_fn_;
    int             interval_ms_;

    std::atomic<bool>       running_{false};
    std::thread             thread_;
    std::mutex              cv_mu_;
    std::condition_variable cv_;
};

} // namespace controller
} // namespace cocoserve
