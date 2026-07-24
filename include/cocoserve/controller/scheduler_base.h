#pragma once

#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "proto/message.pb.h"

namespace cocoserve {
namespace controller {

class Profiler;
class TaskQueue;
class WorkerRegistry;

/** 调度器类型枚举 */
enum class SchedulerType {
    Clockwork          = 1,  // EDF-batching（OSDI'20 Clockwork）
    Proteus            = 2,  // 全局在线 non-work-conserving（ASPLOS'24 Proteus）
    Shepherd           = 3,  // 组调度，周期规划+在线调度（NSDI'23 Shepherd）
    CocoServe          = 4,  // CocoServe 最终版本（含全部优化）
    // ---- 消融实验变体（Ablation variants） ----
    CocoServeNoUrgency = 5,  // CocoServe，关闭紧迫性加权（urgency_alpha=0）
    CocoServeNoNWC     = 6,  // CocoServe，关闭 NWC（nwc_disable_frac=1.0）
    CocoServeG1        = 7,  // CocoServe，单一亲和组（num_groups=1，无分组）
    CocoServeGInf      = 8,  // CocoServe，最大亲和组数（num_groups=999，最大隔离）
    CocoServeHerdILP = 9,  // CocoServe，强制 HERD ILP（use_distance_ilp=false，Experiment C 基线）
    CocoServeDistUrgencyILP = 10,  // Distance ILP with urgency-weighted demand.
};

/** 将调度器类型转换为可读字符串 */
inline std::string scheduler_type_name(SchedulerType t) {
    switch (t) {
        case SchedulerType::Clockwork:          return "Clockwork";
        case SchedulerType::Proteus:            return "Proteus";
        case SchedulerType::Shepherd:           return "Shepherd";
        case SchedulerType::CocoServe:          return "CocoServe";
        case SchedulerType::CocoServeNoUrgency: return "CocoServe-NoUrgency";
        case SchedulerType::CocoServeNoNWC:     return "CocoServe-NoNWC";
        case SchedulerType::CocoServeG1:        return "CocoServe-G1";
        case SchedulerType::CocoServeGInf:      return "CocoServe-GInf";
        case SchedulerType::CocoServeHerdILP:   return "CocoServe-HerdILP";
        case SchedulerType::CocoServeDistUrgencyILP:
            return "CocoServe-DistUrgencyILP";
    }
    return "Unknown";
}

/**
 * 调度器抽象接口。
 * 所有具体调度器均继承此类，实现 schedule_once() 核心逻辑。
 */
class IScheduler {
public:
    using DispatchFn = std::function<void(
        const std::string& worker_id,
        const std::vector<coco::Task>& tasks)>;

    virtual ~IScheduler() = default;

    virtual void start() = 0;
    virtual void stop()  = 0;

    /** 通知调度器有新任务到达，可立即触发一次调度 */
    virtual void notify() = 0;

    /** 执行单次调度（暴露给单元测试） */
    virtual void schedule_once() = 0;

    virtual std::string name() const = 0;
};

/**
 * 工厂函数：根据 SchedulerType 创建对应的调度器实例。
 * 实现在 scheduler.cc 中。
 */
// lp_period_ms: background solver period (ms) for Proteus (LP), Shepherd (HERD ILP),
// and CocoServe (distance ILP / HERD). Ignored by Clockwork.
std::unique_ptr<IScheduler> make_scheduler(
    SchedulerType          type,
    Profiler&              profiler,
    TaskQueue&             task_queue,
    WorkerRegistry&        worker_registry,
    IScheduler::DispatchFn dispatch_fn,
    int                    interval_ms  = 1,
    int                    lp_period_ms = 200);

} // namespace controller
} // namespace cocoserve
