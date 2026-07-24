#include "cocoserve/controller/task_queue.h"

namespace cocoserve {
namespace controller {

void TaskQueue::push(const coco::Task& task) {
    std::lock_guard<std::mutex> lk(mu_);
    queues_[task.target_model()].push_back(task);
}

std::vector<coco::Task> TaskQueue::pop(const std::string& model, int n) {
    std::lock_guard<std::mutex> lk(mu_);
    auto it = queues_.find(model);
    if (it == queues_.end()) return {};

    auto& dq = it->second;
    int take = std::min(n, static_cast<int>(dq.size()));
    std::vector<coco::Task> result(dq.begin(), dq.begin() + take);
    dq.erase(dq.begin(), dq.begin() + take);
    if (dq.empty()) queues_.erase(it);
    return result;
}

bool TaskQueue::peek(const std::string& model, coco::Task& out) const {
    std::lock_guard<std::mutex> lk(mu_);
    auto it = queues_.find(model);
    if (it == queues_.end() || it->second.empty()) return false;
    out = it->second.front();
    return true;
}

std::size_t TaskQueue::size(const std::string& model) const {
    std::lock_guard<std::mutex> lk(mu_);
    auto it = queues_.find(model);
    return it == queues_.end() ? 0 : it->second.size();
}

std::vector<std::string> TaskQueue::non_empty_models() const {
    std::lock_guard<std::mutex> lk(mu_);
    std::vector<std::string> result;
    for (auto& kv : queues_) {
        if (!kv.second.empty()) result.push_back(kv.first);
    }
    return result;
}

std::size_t TaskQueue::total_size() const {
    std::lock_guard<std::mutex> lk(mu_);
    std::size_t total = 0;
    for (auto& kv : queues_) total += kv.second.size();
    return total;
}

int64_t TaskQueue::count_recent(const std::string& model, int64_t since_ms) const {
    std::lock_guard<std::mutex> lk(mu_);
    auto it = queues_.find(model);
    if (it == queues_.end()) return 0;
    int64_t cnt = 0;
    for (const auto& task : it->second) {
        if (task.arrival_time_ms() >= since_ms) ++cnt;
    }
    return cnt;
}

} // namespace controller
} // namespace cocoserve
