#pragma once

#include <deque>
#include <string>
#include <unordered_map>
#include <mutex>
#include <vector>
#include <cstdint>

#include "proto/message.pb.h"

namespace cocoserve {
namespace controller {

/**
 * 按 target_model 分类的线程安全任务队列。
 * 每个模型队列为 FIFO，因所有任务 SLO 相同，FIFO 顺序等价于 EDF 顺序。
 */
class TaskQueue {
public:
    TaskQueue() = default;

    /** 将 task 入队到对应模型队列 */
    void push(const coco::Task& task);

    /**
     * 从指定模型队列弹出前 n 个任务。
     * 若队列任务数 < n，弹出全部；实际弹出数量由返回值大小决定。
     */
    std::vector<coco::Task> pop(const std::string& model, int n);

    /** 查看（不弹出）指定模型队列头部任务；队列为空时返回 false */
    bool peek(const std::string& model, coco::Task& out) const;

    /** 返回指定模型队列当前任务数 */
    std::size_t size(const std::string& model) const;

    /** 返回所有非空模型队列名称 */
    std::vector<std::string> non_empty_models() const;

    /** 总任务数（所有模型之和） */
    std::size_t total_size() const;

    bool empty() const { return total_size() == 0; }

    /**
     * 返回模型 model 中到达时间 >= since_ms 的任务数。
     * 用于滑动窗口速率估计（线性扫描 deque，典型队列长度不大）。
     */
    int64_t count_recent(const std::string& model, int64_t since_ms) const;

private:
    mutable std::mutex                                    mu_;
    std::unordered_map<std::string, std::deque<coco::Task>> queues_;
};

} // namespace controller
} // namespace cocoserve
