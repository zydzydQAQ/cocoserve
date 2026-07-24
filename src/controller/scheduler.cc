#include "cocoserve/controller/clockwork_scheduler.h"
#include "cocoserve/controller/proteus_scheduler.h"
#include "cocoserve/controller/shepherd_scheduler.h"
#include "cocoserve/controller/cocoserve_scheduler.h"

#include <cerrno>
#include <cstdlib>
#include <stdexcept>

namespace cocoserve {
namespace controller {

namespace {

int env_positive_int(const char* name, int default_value) {
    const char* raw = std::getenv(name);
    if (raw == nullptr || *raw == '\0') return default_value;

    char* end = nullptr;
    errno = 0;
    long value = std::strtol(raw, &end, 10);
    if (errno != 0 || end == raw || *end != '\0' || value <= 0) {
        return default_value;
    }
    return static_cast<int>(value);
}

double env_nonnegative_double(const char* name, double default_value) {
    const char* raw = std::getenv(name);
    if (raw == nullptr || *raw == '\0') return default_value;

    char* end = nullptr;
    errno = 0;
    double value = std::strtod(raw, &end);
    if (errno != 0 || end == raw || *end != '\0' || value < 0.0) {
        return default_value;
    }
    return value;
}

} // namespace

// ---- make_scheduler 工厂函数 ----

std::unique_ptr<IScheduler> make_scheduler(
    SchedulerType          type,
    Profiler&              profiler,
    TaskQueue&             task_queue,
    WorkerRegistry&        worker_registry,
    IScheduler::DispatchFn dispatch_fn,
    int                    interval_ms,
    int                    lp_period_ms)
{
    switch (type) {
        case SchedulerType::Clockwork:
            return std::make_unique<ClockworkScheduler>(
                profiler, task_queue, worker_registry,
                std::move(dispatch_fn), interval_ms);
        case SchedulerType::Proteus:
            return std::make_unique<ProteusScheduler>(
                profiler, task_queue, worker_registry,
                std::move(dispatch_fn), interval_ms, lp_period_ms);
        case SchedulerType::Shepherd:
            return std::make_unique<ShepherdScheduler>(
                profiler, task_queue, worker_registry,
                std::move(dispatch_fn), interval_ms,
                3.03,        // lambda
                0,           // num_groups (auto)
                // lp_period_ms // herd_period_ms
                5000        // 论文中 5000
            );
        case SchedulerType::CocoServe:
        {
            // CocoServe 完整版：Distance ILP 是 CocoServe 真实的控制平面 ILP
            int coco_plan_period_ms =
                env_positive_int("COCOSERVE_PLAN_PERIOD_MS", lp_period_ms);
            int coco_smoothing_window_ms =
                env_positive_int("COCOSERVE_SMOOTHING_WINDOW_MS", 100);
            double coco_urgency_alpha =
                env_nonnegative_double("COCOSERVE_URGENCY_ALPHA", 3.0);

            return std::make_unique<CocoServeScheduler>(
                profiler, task_queue, worker_registry,
                std::move(dispatch_fn), interval_ms,
                /*q_min=*/1,
                /*plan_period_ms=*/coco_plan_period_ms,
                /*smoothing_window_ms=*/coco_smoothing_window_ms,
                /*num_groups=*/0,
                /*urgency_alpha=*/coco_urgency_alpha,
                /*nwc_disable_frac=*/0.02,
                /*use_distance_ilp=*/true,
                /*use_urgency_ilp=*/false);
        }

        // ---- 消融实验变体 ----

        case SchedulerType::CocoServeNoUrgency:
            // 关闭紧迫性加权（urgency_alpha=0），控制平面仍使用 Distance ILP
            return std::make_unique<CocoServeScheduler>(
                profiler, task_queue, worker_registry,
                std::move(dispatch_fn), interval_ms,
                /*q_min=*/2,
                /*plan_period_ms=*/lp_period_ms,
                /*smoothing_window_ms=*/100,
                /*num_groups=*/0,
                /*urgency_alpha=*/0.0,
                /*nwc_disable_frac=*/0.1,
                /*use_distance_ilp=*/true,
                /*use_urgency_ilp=*/false);

        case SchedulerType::CocoServeNoNWC:
            // 关闭 NWC（nwc_disable_frac=1.0），控制平面仍使用 Distance ILP
            return std::make_unique<CocoServeScheduler>(
                profiler, task_queue, worker_registry,
                std::move(dispatch_fn), interval_ms,
                /*q_min=*/2,
                /*plan_period_ms=*/lp_period_ms,
                /*smoothing_window_ms=*/100,
                /*num_groups=*/0,
                /*urgency_alpha=*/3.0,
                /*nwc_disable_frac=*/1.0,
                /*use_distance_ilp=*/true,
                /*use_urgency_ilp=*/false);

        case SchedulerType::CocoServeG1:
            // 单一亲和组（num_groups=1），控制平面使用 Distance ILP
            return std::make_unique<CocoServeScheduler>(
                profiler, task_queue, worker_registry,
                std::move(dispatch_fn), interval_ms,
                /*q_min=*/2,
                /*plan_period_ms=*/lp_period_ms,
                /*smoothing_window_ms=*/100,
                /*num_groups=*/1,
                /*urgency_alpha=*/3.0,
                /*nwc_disable_frac=*/0.1,
                /*use_distance_ilp=*/true,
                /*use_urgency_ilp=*/false);

        case SchedulerType::CocoServeGInf:
            // 最大亲和组数（num_groups=999），每个模型独占一组，控制平面使用 Distance ILP
            return std::make_unique<CocoServeScheduler>(
                profiler, task_queue, worker_registry,
                std::move(dispatch_fn), interval_ms,
                /*q_min=*/2,
                /*plan_period_ms=*/lp_period_ms,
                /*smoothing_window_ms=*/100,
                /*num_groups=*/999,
                /*urgency_alpha=*/3.0,
                /*nwc_disable_frac=*/0.1,
                /*use_distance_ilp=*/true,
                /*use_urgency_ilp=*/false);

        case SchedulerType::CocoServeHerdILP:
            // Experiment C 对比基线：强制使用 HERD ILP（SHEPHERD 方案），关闭异构感知
            return std::make_unique<CocoServeScheduler>(
                profiler, task_queue, worker_registry,
                std::move(dispatch_fn), interval_ms,
                /*q_min=*/2,
                /*plan_period_ms=*/lp_period_ms,
                /*smoothing_window_ms=*/100,
                /*num_groups=*/0,
                /*urgency_alpha=*/3.0,
                /*nwc_disable_frac=*/0.1,
                /*use_distance_ilp=*/false,
                /*use_urgency_ilp=*/false);

        case SchedulerType::CocoServeDistUrgencyILP:
            return std::make_unique<CocoServeScheduler>(
                profiler, task_queue, worker_registry,
                std::move(dispatch_fn), interval_ms,
                /*q_min=*/2,
                /*plan_period_ms=*/lp_period_ms,
                /*smoothing_window_ms=*/100,
                /*num_groups=*/0,
                /*urgency_alpha=*/3.0,
                /*nwc_disable_frac=*/0.1,
                /*use_distance_ilp=*/true,
                /*use_urgency_ilp=*/true);

    }
    throw std::invalid_argument("Unknown SchedulerType");
}

} // namespace controller
} // namespace cocoserve
