#include "cocoserve/controller/shepherd_scheduler.h"

#include <algorithm>
#include <chrono>

#include "interfaces/highs_c_api.h"
#include "util/HighsInt.h"

namespace cocoserve {
namespace controller {

namespace {

int64_t now_wall_ms() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(
               system_clock::now().time_since_epoch())
               .count();
}

// Largest power of 2 <= n (n >= 1).
int floor_pow2(int n) {
    int b = 1;
    while (b * 2 <= n) b *= 2;
    return b;
}

} // anonymous namespace

// ---------------------------------------------------------------------------
// Constructor / destructor
// ---------------------------------------------------------------------------

ShepherdScheduler::ShepherdScheduler(Profiler&       profiler,
                                     TaskQueue&      task_queue,
                                     WorkerRegistry& worker_registry,
                                     DispatchFn      dispatch_fn,
                                     int             interval_ms,
                                     double          lambda,
                                     int             num_groups,
                                     int             herd_period_ms)
    : profiler_(profiler)
    , task_queue_(task_queue)
    , worker_registry_(worker_registry)
    , dispatch_fn_(std::move(dispatch_fn))
    , interval_ms_(interval_ms)
    , lambda_(lambda)
    , num_groups_(num_groups)
    , herd_period_ms_(herd_period_ms)
{}

ShepherdScheduler::~ShepherdScheduler() { stop(); }

// ---------------------------------------------------------------------------
// start / stop / notify
// ---------------------------------------------------------------------------

void ShepherdScheduler::start() {
    if (running_flag_.exchange(true)) return;
    herd_running_.store(true);
    herd_thread_ = std::thread(&ShepherdScheduler::herd_run_loop, this);
    thread_      = std::thread(&ShepherdScheduler::run_loop, this);
}

void ShepherdScheduler::stop() {
    running_flag_.store(false);
    herd_running_.store(false);
    cv_.notify_all();
    herd_cv_.notify_all();
    if (thread_.joinable())      thread_.join();
    if (herd_thread_.joinable()) herd_thread_.join();
}

void ShepherdScheduler::notify() {
    cv_.notify_one();
}

// ---------------------------------------------------------------------------
// FLEX data-plane loop
// ---------------------------------------------------------------------------

void ShepherdScheduler::run_loop() {
    while (running_flag_.load()) {
        schedule_once();
        std::unique_lock<std::mutex> lk(cv_mu_);
        cv_.wait_for(lk, std::chrono::milliseconds(interval_ms_),
                     [this] { return !running_flag_.load(); });
    }
}

void ShepherdScheduler::schedule_once() {
    // Bootstrap: solve HERD inline on the first call when HERD thread is absent.
    if (!herd_solved_.load()) {
        bool needs_solve;
        {
            std::lock_guard<std::mutex> lk(herd_mu_);
            needs_solve = !herd_solved_.load();
        }
        if (needs_solve) solve_herd();
    }
    check_preemptions();
    flex_dispatch();
}

// ---------------------------------------------------------------------------
// HERD control-plane loop
// ---------------------------------------------------------------------------

void ShepherdScheduler::herd_run_loop() {
    while (herd_running_.load()) {
        solve_herd();
        std::unique_lock<std::mutex> lk(herd_cv_mu_);
        herd_cv_.wait_for(lk, std::chrono::milliseconds(herd_period_ms_),
                          [this] { return !herd_running_.load(); });
    }
}

// ---------------------------------------------------------------------------
// HERD ILP: solve group assignment via HiGHS
//
// Variables (indexed column-major):
//   x[m][j] ∈ {0,1}  col = m*G + j          (model m → group j)
//   y[w][j] ∈ {0,1}  col = M*G + w*G + j    (worker w → group j)
//   z       ∈ R≥0    col = M*G + W*G
//
// Objective: minimize -z
//
// Rows:
//   (R1) Σ_j x[m][j] = 1          ∀m  (M rows)
//   (R2) Σ_j y[w][j] = 1          ∀w  (W rows)
//   (R3) Σ_w y[w][j] − W·x[m][j] − tp_m·z ≥ −W   ∀m,j  (M*G rows)
//         big-M linearization of "if x[m][j]=1 then Σ_w y[w][j] ≥ tp_m·z"
// ---------------------------------------------------------------------------

void ShepherdScheduler::solve_herd() {
    auto models  = profiler_.empty() ? task_queue_.non_empty_models()
                                     : task_queue_.non_empty_models();
    auto workers = worker_registry_.all();

    int M = static_cast<int>(models.size());
    int W = static_cast<int>(workers.size());

    // Fall back to single group when there is nothing to partition.
    if (M == 0 || W == 0) {
        std::lock_guard<std::mutex> lk(herd_mu_);
        herd_group_.clear();
        worker_group_.clear();
        herd_solved_.store(true);
        return;
    }

    int G = (num_groups_ > 0) ? num_groups_ : std::min(W, M);
    G = std::max(1, G);

    // Compute per-model best throughput (req/ms) from profiler.
    std::vector<double> tp(M, 0.0); // throughput_m
    for (int m = 0; m < M; ++m) {
        for (const auto& w : workers) {
            std::vector<int> bs_list;
            try { bs_list = profiler_.supported_batch_sizes(models[m], w.device_type); }
            catch (...) { continue; }
            for (int bs : bs_list) {
                if ((bs & (bs - 1)) != 0) continue; // powers of 2 only
                double lat = 0.0;
                try { lat = profiler_.get_latency(models[m], w.device_type, bs); }
                catch (...) { continue; }
                if (lat > 0.0) tp[m] = std::max(tp[m], bs / lat);
            }
        }
        if (tp[m] <= 0.0) tp[m] = 1.0; // fallback: unit throughput
    }

    // ---- Variable layout ----
    int num_x   = M * G;          // x[m][j] = col m*G+j
    int num_y   = W * G;          // y[w][j] = col num_x + w*G+j
    int col_z   = num_x + num_y;  // z = col col_z
    int num_col = col_z + 1;

    // ---- Objective ----
    std::vector<double> col_cost(num_col, 0.0);
    col_cost[col_z] = -1.0; // minimize -z

    std::vector<double> col_lower(num_col, 0.0);
    std::vector<double> col_upper(num_col);
    for (int i = 0; i < num_x + num_y; ++i) col_upper[i] = 1.0; // {0,1} relaxed to [0,1]
    col_upper[col_z] = static_cast<double>(W);                   // z ≤ W

    // ---- Row bounds ----
    int num_row = M + W + M * G;
    std::vector<double> row_lower(num_row, -1e30);
    std::vector<double> row_upper(num_row);

    // R1: Σ_j x[m][j] = 1
    for (int m = 0; m < M; ++m) { row_lower[m] = 1.0; row_upper[m] = 1.0; }
    // R2: Σ_j y[w][j] = 1
    for (int w = 0; w < W; ++w) { row_lower[M + w] = 1.0; row_upper[M + w] = 1.0; }
    // R3: Σ_w y[w][j] - W*x[m][j] - tp_m*z ≥ -W
    for (int r = M + W; r < num_row; ++r) {
        row_lower[r] = static_cast<double>(-W);
        row_upper[r] = 1e30;
    }

    // ---- Build CSR (row-wise) ----
    std::vector<HighsInt> a_start;
    std::vector<HighsInt> a_index;
    std::vector<double>   a_value;
    a_start.reserve(num_row + 1);

    // R1 rows: Σ_j x[m][j] = 1
    for (int m = 0; m < M; ++m) {
        a_start.push_back(static_cast<HighsInt>(a_index.size()));
        for (int j = 0; j < G; ++j) {
            a_index.push_back(static_cast<HighsInt>(m * G + j));
            a_value.push_back(1.0);
        }
    }
    // R2 rows: Σ_j y[w][j] = 1
    for (int w = 0; w < W; ++w) {
        a_start.push_back(static_cast<HighsInt>(a_index.size()));
        for (int j = 0; j < G; ++j) {
            a_index.push_back(static_cast<HighsInt>(num_x + w * G + j));
            a_value.push_back(1.0);
        }
    }
    // R3 rows: for each (m, j): Σ_w y[w][j] - W*x[m][j] - tp_m*z ≥ -W
    for (int m = 0; m < M; ++m) {
        for (int j = 0; j < G; ++j) {
            a_start.push_back(static_cast<HighsInt>(a_index.size()));
            // Σ_w y[w][j]
            for (int w = 0; w < W; ++w) {
                a_index.push_back(static_cast<HighsInt>(num_x + w * G + j));
                a_value.push_back(1.0);
            }
            // -W * x[m][j]
            a_index.push_back(static_cast<HighsInt>(m * G + j));
            a_value.push_back(-static_cast<double>(W));
            // -tp_m * z
            a_index.push_back(static_cast<HighsInt>(col_z));
            a_value.push_back(-tp[m]);
        }
    }
    a_start.push_back(static_cast<HighsInt>(a_index.size()));
    int num_nz = static_cast<int>(a_index.size());

    // ---- Solve with HiGHS ----
    void* highs = Highs_create();
    Highs_setBoolOptionValue(highs, "output_flag", 0);

    Highs_passLp(highs,
                 static_cast<HighsInt>(num_col),
                 static_cast<HighsInt>(num_row),
                 static_cast<HighsInt>(num_nz),
                 kHighsMatrixFormatRowwise,
                 kHighsObjSenseMinimize,
                 0.0,
                 col_cost.data(), col_lower.data(), col_upper.data(),
                 row_lower.data(), row_upper.data(),
                 a_start.data(), a_index.data(), a_value.data());

    // Mark x and y columns as binary integers.
    std::vector<HighsInt> integrality(num_x + num_y, kHighsVarTypeInteger);
    Highs_changeColsIntegralityByRange(highs, 0,
                                       static_cast<HighsInt>(num_x + num_y - 1),
                                       integrality.data());

    Highs_run(highs);

    HighsInt status = Highs_getModelStatus(highs);

    std::vector<double> col_val(num_col, 0.0);
    if (status == kHighsModelStatusOptimal ||
        status == kHighsModelStatusObjectiveBound ||
        status == kHighsModelStatusObjectiveTarget) {
        std::vector<double> col_dual(num_col), row_val(num_row), row_dual(num_row);
        Highs_getSolution(highs, col_val.data(), col_dual.data(),
                          row_val.data(), row_dual.data());
    }
    Highs_destroy(highs);

    // ---- Extract assignments (argmax over groups) ----
    std::lock_guard<std::mutex> lk(herd_mu_);
    herd_group_.clear();
    worker_group_.clear();

    if (status == kHighsModelStatusOptimal ||
        status == kHighsModelStatusObjectiveBound ||
        status == kHighsModelStatusObjectiveTarget) {
        for (int m = 0; m < M; ++m) {
            int best_j = 0;
            double best_v = col_val[m * G + 0];
            for (int j = 1; j < G; ++j) {
                double v = col_val[m * G + j];
                if (v > best_v) { best_v = v; best_j = j; }
            }
            herd_group_[models[m]] = best_j;
        }
        for (int w = 0; w < W; ++w) {
            int best_j = 0;
            double best_v = col_val[num_x + w * G + 0];
            for (int j = 1; j < G; ++j) {
                double v = col_val[num_x + w * G + j];
                if (v > best_v) { best_v = v; best_j = j; }
            }
            worker_group_[workers[w].worker_id] = best_j;
        }
    }
    // If solve failed, maps remain empty → fallback to single group (group 0).

    herd_solved_.store(true);
}

// ---------------------------------------------------------------------------
// FLEX: find the best (model, batch_size) for a given worker.
// Only considers models in the same HERD group as the worker.
// Selects b_m* = max{ b (pow-of-2) : now + latency(m,b) <= head_deadline }
// then picks m* = argmax_m b_m*.
// ---------------------------------------------------------------------------
bool ShepherdScheduler::find_best_batch(const WorkerInfo& worker,
                                        std::string&      out_model,
                                        int&              out_bs) const {
    // Determine this worker's HERD group (-1 = single-group fallback).
    int w_group = -1;
    {
        std::lock_guard<std::mutex> lk(herd_mu_);
        auto it = worker_group_.find(worker.worker_id);
        if (it != worker_group_.end()) w_group = it->second;
    }

    int64_t now = now_wall_ms();
    auto models = task_queue_.non_empty_models();

    int         best_bs    = 0;
    std::string best_model;

    for (const auto& model : models) {
        // Group filter: skip model not in the same group as this worker.
        if (w_group >= 0) {
            std::lock_guard<std::mutex> lk(herd_mu_);
            auto it = herd_group_.find(model);
            // Unknown model (no profiler entry yet) → allow in single-group fallback.
            if (it != herd_group_.end() && it->second != w_group) continue;
        }

        coco::Task head;
        if (!task_queue_.peek(model, head)) continue;

        int64_t deadline = head.arrival_time_ms() + head.latency_slo_ms();

        std::vector<int> bs_list;
        try {
            bs_list = profiler_.supported_batch_sizes(model, worker.device_type);
        } catch (...) { continue; }
        if (bs_list.empty()) continue;

        int q = static_cast<int>(task_queue_.size(model));
        int b_star = 0;
        int b_max  = floor_pow2(q);
        for (int b = b_max; b >= 1; b /= 2) {
            double lat = 0.0;
            try { lat = profiler_.get_latency(model, worker.device_type, b); }
            catch (...) { continue; }
            if (now + static_cast<int64_t>(lat) <= deadline) {
                b_star = b;
                break;
            }
        }

        if (b_star == 0) continue;

        if (b_star > best_bs) {
            best_bs    = b_star;
            best_model = model;
        }
    }

    if (best_bs == 0 || best_model.empty()) return false;
    out_model = best_model;
    out_bs    = best_bs;
    return true;
}

// ---------------------------------------------------------------------------
// FLEX dispatch: for each idle worker, dispatch the model with the largest
// feasible batch (within the worker's HERD group).
// ---------------------------------------------------------------------------
void ShepherdScheduler::flex_dispatch() {
    auto workers = worker_registry_.all();
    if (workers.empty()) return;

    auto    now_tp = SteadyClock::now();
    int64_t now    = now_wall_ms();

    // Prune expired head tasks from every model queue before dispatching.
    // Without this, under severe overload (arrival >> capacity) every model's
    // head is past its SLO deadline, find_best_batch() returns false for all
    // models, and workers idle indefinitely while tasks keep expiring — causing
    // near-zero success count even when the system has ample service capacity.
    // This mirrors Clockwork's admission-control guarantee (Gujarati OSDI'20 §4.2)
    // and is a standard overload-protection technique.
    for (const auto& model : task_queue_.non_empty_models()) {
        coco::Task head;
        while (task_queue_.peek(model, head)) {
            if (now > head.arrival_time_ms() + head.latency_slo_ms())
                task_queue_.pop(model, 1);
            else
                break;
        }
    }

    for (const auto& worker : workers) {
        if (worker.estimated_free_time > now_tp) continue;

        {
            std::lock_guard<std::mutex> lk(running_mu_);
            running_.erase(worker.worker_id);
        }

        std::string model;
        int         bs = 0;
        if (!find_best_batch(worker, model, bs)) continue;

        auto tasks = task_queue_.pop(model, bs);
        if (tasks.empty()) continue;

        double lat_ms = 0.0;
        try {
            lat_ms = profiler_.get_latency(model, worker.device_type,
                                           static_cast<int>(tasks.size()));
        } catch (...) {}

        TimePoint new_free = now_tp +
            std::chrono::milliseconds(static_cast<int64_t>(lat_ms));
        worker_registry_.update_free_time(worker.worker_id, new_free, lat_ms);

        {
            std::lock_guard<std::mutex> lk(running_mu_);
            running_[worker.worker_id] = {model, tasks, now_tp, lat_ms};
        }

        dispatch_fn_(worker.worker_id, tasks);
    }
}

// ---------------------------------------------------------------------------
// Preemption: for busy workers, if new candidate batch >= lambda * current,
// preempt: re-enqueue surviving tasks and dispatch new batch.
// ---------------------------------------------------------------------------
void ShepherdScheduler::check_preemptions() {
    auto workers = worker_registry_.all();
    if (workers.empty()) return;

    auto    now_tp = SteadyClock::now();
    int64_t now    = now_wall_ms();

    for (const auto& worker : workers) {
        if (worker.estimated_free_time <= now_tp) continue;

        RunningBatch cur;
        {
            std::lock_guard<std::mutex> lk(running_mu_);
            auto it = running_.find(worker.worker_id);
            if (it == running_.end()) continue;
            cur = it->second;
        }

        int cur_bs = static_cast<int>(cur.tasks.size());

        WorkerInfo fake = worker;
        fake.estimated_free_time = SteadyClock::time_point::min();

        std::string new_model;
        int         new_bs = 0;
        if (!find_best_batch(fake, new_model, new_bs)) continue;

        if (static_cast<double>(new_bs) < lambda_ * static_cast<double>(cur_bs))
            continue;

        worker_registry_.update_free_time(worker.worker_id, now_tp, 0.0);

        for (const auto& task : cur.tasks) {
            int64_t deadline = task.arrival_time_ms() + task.latency_slo_ms();
            if (deadline > now) task_queue_.push(task);
        }

        {
            std::lock_guard<std::mutex> lk(running_mu_);
            running_.erase(worker.worker_id);
        }

        std::string final_model;
        int         final_bs = 0;
        if (!find_best_batch(worker, final_model, final_bs)) continue;

        auto tasks = task_queue_.pop(final_model, final_bs);
        if (tasks.empty()) continue;

        double lat_ms = 0.0;
        try {
            lat_ms = profiler_.get_latency(final_model, worker.device_type,
                                           static_cast<int>(tasks.size()));
        } catch (...) {}

        TimePoint new_free = now_tp +
            std::chrono::milliseconds(static_cast<int64_t>(lat_ms));
        worker_registry_.update_free_time(worker.worker_id, new_free, lat_ms);

        {
            std::lock_guard<std::mutex> lk(running_mu_);
            running_[worker.worker_id] = {final_model, tasks, now_tp, lat_ms};
        }

        dispatch_fn_(worker.worker_id, tasks);
    }
}

} // namespace controller
} // namespace cocoserve
