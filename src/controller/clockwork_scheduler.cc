#include "cocoserve/controller/clockwork_scheduler.h"

#include <chrono>
#include <algorithm>

namespace cocoserve {
namespace controller {

namespace {

int64_t now_ms() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(
               system_clock::now().time_since_epoch())
               .count();
}

} // anonymous namespace

ClockworkScheduler::ClockworkScheduler(Profiler&       profiler,
                                       TaskQueue&      task_queue,
                                       WorkerRegistry& worker_registry,
                                       DispatchFn      dispatch_fn,
                                       int             interval_ms)
    : profiler_(profiler)
    , task_queue_(task_queue)
    , worker_registry_(worker_registry)
    , dispatch_fn_(std::move(dispatch_fn))
    , interval_ms_(interval_ms)
{}

ClockworkScheduler::~ClockworkScheduler() {
    stop();
}

void ClockworkScheduler::start() {
    if (running_.exchange(true)) return;
    thread_ = std::thread(&ClockworkScheduler::run_loop, this);
}

void ClockworkScheduler::stop() {
    if (!running_.exchange(false)) return;
    cv_.notify_all();
    if (thread_.joinable()) thread_.join();
}

void ClockworkScheduler::notify() {
    cv_.notify_one();
}

void ClockworkScheduler::run_loop() {
    while (running_.load()) {
        schedule_once();

        std::unique_lock<std::mutex> lk(cv_mu_);
        cv_.wait_for(lk, std::chrono::milliseconds(interval_ms_),
                     [this] { return !running_.load(); });
    }
}

void ClockworkScheduler::schedule_once() {
    auto all_workers = worker_registry_.all();
    if (all_workers.empty()) return;

    auto now_tp = SteadyClock::now();
    int64_t now = now_ms();

    // Admission control (Gujarati OSDI'20 §4.2): discard tasks whose absolute
    // deadline has already passed so they never block fresher tasks.
    for (const auto& model : task_queue_.non_empty_models()) {
        coco::Task head;
        while (task_queue_.peek(model, head)) {
            if (now > head.arrival_time_ms() + head.latency_slo_ms())
                task_queue_.pop(model, 1);
            else
                break;
        }
    }

    // Dispatch to free workers: for each idle worker, EDF selects the model
    // whose head task has the earliest deadline, then picks the largest batch
    // size b such that now + lat(model, device, b) <= deadline and b <= q.
    for (const auto& worker : all_workers) {
        if (worker.estimated_free_time > now_tp) continue;

        auto models = task_queue_.non_empty_models();
        if (models.empty()) return;

        std::string best_model;
        int         best_bs       = 0;
        int64_t     best_deadline = std::numeric_limits<int64_t>::max();

        for (const auto& model : models) {
            coco::Task head;
            if (!task_queue_.peek(model, head)) continue;

            int64_t deadline = head.arrival_time_ms() + head.latency_slo_ms();

            std::vector<int> bs_list;
            try {
                bs_list = profiler_.supported_batch_sizes(model, worker.device_type);
            } catch (...) { continue; }
            if (bs_list.empty()) continue;

            std::size_t q = task_queue_.size(model);
            int chosen_bs = 0;
            // Descending batch sizes: pick largest that fits within SLO,
            // capped at kMaxBatchSize per Clockwork §3 batch-size constraint.
            static constexpr int kMaxBatchSize = 4;
            for (auto it = bs_list.rbegin(); it != bs_list.rend(); ++it) {
                int bs = *it;
                if (bs > kMaxBatchSize) continue;
                if (static_cast<std::size_t>(bs) > q) continue;
                double lat = 0.0;
                try { lat = profiler_.get_latency(model, worker.device_type, bs); }
                catch (...) { continue; }
                if (now + static_cast<int64_t>(lat) <= deadline) {
                    chosen_bs = bs;
                    break;
                }
            }
            if (chosen_bs == 0) continue;  // no SLO-feasible batch; skip

            // EDF: prefer model with earliest head-task deadline.
            if (deadline < best_deadline ||
                (deadline == best_deadline && chosen_bs > best_bs)) {
                best_deadline = deadline;
                best_bs       = chosen_bs;
                best_model    = model;
            }
        }

        if (best_model.empty() || best_bs == 0) continue;

        auto tasks = task_queue_.pop(best_model, best_bs);
        if (tasks.empty()) continue;

        double lat_ms = 0.0;
        try {
            lat_ms = profiler_.get_latency(best_model, worker.device_type,
                                           static_cast<int>(tasks.size()));
        } catch (...) {}

        TimePoint new_free = now_tp +
            std::chrono::milliseconds(static_cast<int64_t>(lat_ms));
        worker_registry_.update_free_time(worker.worker_id, new_free, lat_ms);

        dispatch_fn_(worker.worker_id, tasks);
    }
}

} // namespace controller
} // namespace cocoserve
