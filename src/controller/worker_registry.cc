#include "cocoserve/controller/worker_registry.h"

#include <algorithm>

namespace cocoserve {
namespace controller {

void WorkerRegistry::add(const WorkerInfo& info) {
    std::lock_guard<std::mutex> lk(mu_);
    workers_[info.worker_id] = info;
}

void WorkerRegistry::remove(const std::string& worker_id) {
    std::lock_guard<std::mutex> lk(mu_);
    workers_.erase(worker_id);
}

bool WorkerRegistry::get(const std::string& worker_id, WorkerInfo& out) const {
    std::lock_guard<std::mutex> lk(mu_);
    auto it = workers_.find(worker_id);
    if (it == workers_.end()) return false;
    out = it->second;
    return true;
}

bool WorkerRegistry::best_worker(const std::string& device_type, WorkerInfo& out) const {
    std::lock_guard<std::mutex> lk(mu_);
    const WorkerInfo* best = nullptr;
    for (auto& kv : workers_) {
        if (kv.second.device_type != device_type) continue;
        if (!best || kv.second.estimated_free_time < best->estimated_free_time) {
            best = &kv.second;
        }
    }
    if (!best) return false;
    out = *best;
    return true;
}

void WorkerRegistry::update_free_time(const std::string& worker_id,
                                       TimePoint new_free_time,
                                       double    added_busy_ms) {
    std::lock_guard<std::mutex> lk(mu_);
    auto it = workers_.find(worker_id);
    if (it == workers_.end()) return;
    it->second.estimated_free_time = new_free_time;
    it->second.busy_ms += added_busy_ms;
}

std::vector<WorkerInfo> WorkerRegistry::all() const {
    std::lock_guard<std::mutex> lk(mu_);
    std::vector<WorkerInfo> result;
    result.reserve(workers_.size());
    for (auto& kv : workers_) result.push_back(kv.second);
    return result;
}

std::size_t WorkerRegistry::count() const {
    std::lock_guard<std::mutex> lk(mu_);
    return workers_.size();
}

} // namespace controller
} // namespace cocoserve
