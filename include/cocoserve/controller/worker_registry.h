#pragma once

#include <string>
#include <unordered_map>
#include <vector>
#include <mutex>
#include <memory>
#include <chrono>
#include <cstdint>

namespace cocoserve {

namespace network { class Connection; }

namespace controller {

using SteadyClock = std::chrono::steady_clock;
using TimePoint   = std::chrono::time_point<SteadyClock>;

struct WorkerInfo {
    std::string                          worker_id;   // "{ip}:{device_type}:{index}"
    std::string                          device_type; // "mlu100" or "mlu270"
    uint32_t                             device_index;
    std::shared_ptr<network::Connection> conn;

    // 预计空闲时间（单调时钟）；初始值为 epoch 表示立即可用
    TimePoint estimated_free_time{SteadyClock::time_point::min()};

    // 统计忙碌时长（ms）用于利用率计算
    double busy_ms{0.0};
    // 运行开始时间
    TimePoint start_time{SteadyClock::now()};
};

/**
 * 维护所有已注册 worker 的状态与空闲时间估计。
 * 线程安全。
 */
class WorkerRegistry {
public:
    WorkerRegistry() = default;

    /** 注册一个 worker；若 worker_id 已存在则更新连接 */
    void add(const WorkerInfo& info);

    /** 注销 worker（断开连接时调用） */
    void remove(const std::string& worker_id);

    /** 获取 worker 副本；不存在则返回 false */
    bool get(const std::string& worker_id, WorkerInfo& out) const;

    /**
     * 返回指定 device_type 中预计最早空闲的 worker。
     * 若无对应 worker 则返回 false。
     */
    bool best_worker(const std::string& device_type, WorkerInfo& out) const;

    /** 更新 worker 的预计空闲时间并累计忙碌时长 */
    void update_free_time(const std::string& worker_id,
                          TimePoint new_free_time,
                          double    added_busy_ms);

    /** 返回所有 worker 的副本 */
    std::vector<WorkerInfo> all() const;

    std::size_t count() const;
    bool empty() const { return count() == 0; }

private:
    mutable std::mutex                           mu_;
    std::unordered_map<std::string, WorkerInfo>  workers_;
};

} // namespace controller
} // namespace cocoserve
