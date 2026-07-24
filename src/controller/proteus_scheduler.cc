#include "cocoserve/controller/proteus_scheduler.h"

#include <algorithm>
#include <chrono>
#include <stdexcept>
#include <vector>

// HiGHS C API (suppresses output via Highs_create + option flag)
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

// Largest power of 2 that is <= n (n >= 1).
int floor_pow2(int n) {
    int b = 1;
    while (b * 2 <= n) b *= 2;
    return b;
}

} // anonymous namespace

// ---- ProteusScheduler ----

ProteusScheduler::ProteusScheduler(Profiler&       profiler,
                                   TaskQueue&      task_queue,
                                   WorkerRegistry& worker_registry,
                                   DispatchFn      dispatch_fn,
                                   int             interval_ms,
                                   int             lp_period_ms)
    : profiler_(profiler)
    , task_queue_(task_queue)
    , worker_registry_(worker_registry)
    , dispatch_fn_(std::move(dispatch_fn))
    , interval_ms_(interval_ms)
    , lp_period_ms_(lp_period_ms)
{}

ProteusScheduler::~ProteusScheduler() { stop(); }

void ProteusScheduler::start() {
    if (running_.exchange(true)) return;
    lp_running_.store(true);
    lp_thread_ = std::thread(&ProteusScheduler::lp_run_loop, this);
    thread_    = std::thread(&ProteusScheduler::run_loop, this);
}

void ProteusScheduler::stop() {
    running_.store(false);
    lp_running_.store(false);
    cv_.notify_all();
    lp_cv_.notify_all();
    if (thread_.joinable())    thread_.join();
    if (lp_thread_.joinable()) lp_thread_.join();
}

void ProteusScheduler::notify() {
    lp_triggered_.store(true);
    lp_cv_.notify_one();
    cv_.notify_one();
}

// AB 数据面循环
void ProteusScheduler::run_loop() {
    while (running_.load()) {
        schedule_once();
        std::unique_lock<std::mutex> lk(cv_mu_);
        cv_.wait_for(lk, std::chrono::milliseconds(interval_ms_),
                     [this] { return !running_.load(); });
    }
}

// LP 控制面循环：事件驱动（notify 触发）+ lp_period_ms_ 兜底
void ProteusScheduler::lp_run_loop() {
    while (lp_running_.load()) {
        // Fix 4: Clear lp_triggered_ BEFORE solve so any notify() that fires
        // during the solve is not lost (it sets lp_triggered_=true again and
        // the wait_for predicate immediately returns true on the next iteration).
        lp_triggered_.store(false);
        solve_assignment();
        std::unique_lock<std::mutex> lk(lp_cv_mu_);
        lp_cv_.wait_for(lk, std::chrono::milliseconds(lp_period_ms_),
                        [this] { return lp_triggered_.load() || !lp_running_.load(); });
    }
}

// schedule_once 仅执行 AB 数据面（LP 在独立线程运行）。
// 若 LP 线程尚未启动（单元测试场景），则在首次调用时内联执行一次 LP 以填充 assignment_。
void ProteusScheduler::schedule_once() {
    if (!lp_running_.load()) {
        bool needs_solve;
        {
            std::lock_guard<std::mutex> lk(assignment_mu_);
            needs_solve = assignment_.empty();
        }
        if (needs_solve) solve_assignment();
    }
    apply_ab_per_worker();
}

// ---------------------------------------------------------------------------
// Phase 1: LP-based global assignment via HiGHS (runs in lp_thread_)
// ---------------------------------------------------------------------------
void ProteusScheduler::solve_assignment() {
    auto models   = task_queue_.non_empty_models();
    auto workers  = worker_registry_.all();

    // When no demand or workers, keep the existing assignment intact so the AB
    // thread can still dispatch tasks that arrived after the last LP solve.
    if (models.empty() || workers.empty()) return;

    int M = static_cast<int>(models.size());
    int W = static_cast<int>(workers.size());

    int64_t now_lp = now_wall_ms();

    // Snapshot arrival-rate EMA from the previous solve cycle (protected by
    // assignment_mu_).  Using last-cycle values avoids a chicken-and-egg: we
    // need the EMA to build the LP, and we update the EMA after solving.
    std::unordered_map<std::string, double> ema_snap;
    {
        std::lock_guard<std::mutex> lk(assignment_mu_);
        ema_snap = arrival_rate_ema_;
    }

    // Determine per-model SLO (ms) from the head task of each model's queue.
    // Used to restrict LP capacity to only SLO-feasible batch sizes: the LP
    // must not overestimate throughput using batches that would always violate
    // the SLO (e.g. resnet152 bs=128 >> 250ms SLO on mlu100).
    std::vector<double> model_slo_ms(M, 1e9);
    for (int m = 0; m < M; ++m) {
        coco::Task head;
        if (task_queue_.peek(models[m], head) && head.latency_slo_ms() > 0)
            model_slo_ms[m] = static_cast<double>(head.latency_slo_ms());
    }

    // Compute per-model arrival-rate snapshot (req/ms) using a sliding window
    // floored by the backlog drain rate.
    //
    //  sliding_lambda = count_recent(200ms) / 200ms
    //    Tracks the ADMITTED arrival rate: accurate under admission-control
    //    rejection (unlike queue_depth/elapsed which over-estimates).
    //
    //  drain_lambda = queue_size / slo_ms
    //    Minimum throughput needed to drain the existing backlog before SLO
    //    expiry.  At heavy load, admission control reduces sliding_lambda to
    //    near-zero while the queue remains deep; drain_lambda ensures the LP
    //    still allocates workers proportional to the backlog, preventing all
    //    workers from being starved (row_upper → 0 → z* = 0).
    //
    // current_lambda = max(sliding, drain) feeds the EMA used by the LP's
    // demand constraint.  The AB NWC check uses count_recent directly (not
    // the EMA) so it sees the true admission rate and does not perpetually
    // wait when new arrivals have stopped.
    constexpr int64_t kLambdaWindowMs = 200;
    std::vector<double> current_lambda(M, 0.0);
    for (int m = 0; m < M; ++m) {
        int64_t cnt = task_queue_.count_recent(models[m], now_lp - kLambdaWindowMs);
        double sliding_lambda = static_cast<double>(cnt) /
                                static_cast<double>(kLambdaWindowMs);
        double drain_lambda   = (model_slo_ms[m] > 0.0)
            ? static_cast<double>(task_queue_.size(models[m])) / model_slo_ms[m]
            : 0.0;
        current_lambda[m] = std::max(sliding_lambda, drain_lambda);
    }

    // capacity[w][m] = max SLO-feasible throughput (reqs/ms) of model m on worker w.
    // Only power-of-2 batch sizes where lat <= slo_ms are considered; this prevents
    // the LP from assigning workers based on infeasible large-batch throughput that
    // the AB dispatch layer can never actually use.
    std::vector<std::vector<double>> cap(W, std::vector<double>(M, 0.0));
    for (int w = 0; w < W; ++w) {
        const std::string& dtype = workers[w].device_type;
        for (int m = 0; m < M; ++m) {
            try {
                auto bs_list = profiler_.supported_batch_sizes(models[m], dtype);
                if (bs_list.empty()) continue;
                double best = 0.0;
                for (int bs : bs_list) {
                    if ((bs & (bs - 1)) != 0) continue;  // only powers of 2
                    double lat = profiler_.get_latency(models[m], dtype, bs);
                    if (lat > 0 && lat <= model_slo_ms[m])
                        best = std::max(best, bs / lat);
                }
                cap[w][m] = best;
            } catch (...) {}
        }
    }

    // Compute per-model urgency weight based on head-task deadline proximity.
    // Models closer to SLO deadline get higher LP cost weight (higher priority).
    std::vector<double> urgency(M, 1.0);
    for (int m = 0; m < M; ++m) {
        coco::Task head;
        if (task_queue_.peek(models[m], head)) {
            int64_t deadline  = head.arrival_time_ms() + head.latency_slo_ms();
            int64_t remaining = deadline - now_lp;
            int64_t slo_ms    = head.latency_slo_ms();
            double elapsed_frac = 1.0 - std::max(0.0,
                static_cast<double>(remaining) / std::max(slo_ms, int64_t{1}));
            // urgency in [1.0, 10.0]: 1 for fresh tasks, 10 for near-expired
            urgency[m] = 1.0 + 9.0 * std::min(1.0, std::max(0.0, elapsed_frac));
        }
    }

    // Variables: z[w*M + m]  (W*M total)
    int num_col = W * M;
    int num_row = M + W;  // demand rows + utilization rows

    // LP cost weighted by urgency — urgent models are preferred in assignment
    std::vector<double> col_cost(num_col);
    for (int w = 0; w < W; ++w)
        for (int m = 0; m < M; ++m)
            col_cost[w * M + m] = -urgency[m];  // minimize -urgency * Σ z

    std::vector<double> col_lower(num_col, 0.0);
    std::vector<double> col_upper(num_col);
    for (int w = 0; w < W; ++w)
        for (int m = 0; m < M; ++m)
            col_upper[w * M + m] = cap[w][m];

    std::vector<double> row_lower(num_row, -1e30);
    std::vector<double> row_upper(num_row);

    // Fix 2: Demand rows — use the arrival-rate EMA (req/ms) as the upper bound,
    // matching the paper's constraint Σ_w z_{w,m} ≤ λ_m.  This prevents the LP
    // from over-assigning workers when demand is low: under light load the LP
    // concentrates assignment on a single worker per model, leaving other workers
    // free for different models and reducing unnecessary AB-wait contention.
    // Cold-start fallback: if EMA is unavailable, use total_cap so the LP is
    // always feasible on the first solve (the AB layer still enforces actual queue
    // depth at dispatch time).
    for (int m = 0; m < M; ++m) {
        double total_cap = 0.0;
        for (int w = 0; w < W; ++w) total_cap += cap[w][m];

        auto it = ema_snap.find(models[m]);
        double lambda_m = (it != ema_snap.end()) ? it->second : 0.0;
        row_upper[m] = (lambda_m > 0.0) ? lambda_m : total_cap;
    }
    // Utilization rows: Σ_m z_{w,m}/C_{w,m} ≤ 1
    for (int w = 0; w < W; ++w)
        row_upper[M + w] = 1.0;

    // Build rowwise CSR
    std::vector<HighsInt> a_start;
    std::vector<HighsInt> a_index;
    std::vector<double>   a_value;
    a_start.reserve(num_row + 1);

    // Demand rows: row m — columns {w*M+m for all w}, coefficient 1
    for (int m = 0; m < M; ++m) {
        a_start.push_back(static_cast<HighsInt>(a_index.size()));
        for (int w = 0; w < W; ++w) {
            a_index.push_back(static_cast<HighsInt>(w * M + m));
            a_value.push_back(1.0);
        }
    }
    // Utilization rows: row M+w — columns {w*M+m where cap>0}, coeff 1/cap
    for (int w = 0; w < W; ++w) {
        a_start.push_back(static_cast<HighsInt>(a_index.size()));
        for (int m = 0; m < M; ++m) {
            if (cap[w][m] <= 0.0) continue;
            a_index.push_back(static_cast<HighsInt>(w * M + m));
            a_value.push_back(1.0 / cap[w][m]);
        }
    }
    int num_nz = static_cast<int>(a_index.size());

    // Solve LP with HiGHS (suppressing console output)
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

    Highs_run(highs);

    HighsInt model_status = Highs_getModelStatus(highs);

    std::vector<double> col_val(num_col, 0.0);
    if (model_status == kHighsModelStatusOptimal ||
        model_status == kHighsModelStatusObjectiveBound ||
        model_status == kHighsModelStatusObjectiveTarget) {
        std::vector<double> col_dual(num_col), row_val(num_row), row_dual(num_row);
        Highs_getSolution(highs, col_val.data(), col_dual.data(),
                          row_val.data(), row_dual.data());
    }
    Highs_destroy(highs);

    // Update arrival_rate_ema_ and assignment_ together under one lock.
    // EMA: exponential moving average with α=0.3 for responsive tracking.
    // Cold-start: seed the EMA with the first sample (no prior history).
    // α=0.5: faster decay after MMPP bursts (EMA → 12% of burst within 3 LP cycles
    // / 150ms), while still smoothing per-cycle noise.  α=0.3 (old) decayed too
    // slowly, causing spurious non-work-conserving waits during quiet phases.
    constexpr double kEmaAlpha = 0.5;
    constexpr double kEps      = 1e-6;
    std::lock_guard<std::mutex> lk(assignment_mu_);

    for (int m = 0; m < M; ++m) {
        double& ema = arrival_rate_ema_[models[m]];
        if (ema <= 0.0)
            ema = current_lambda[m];   // cold start: seed directly
        else
            ema = kEmaAlpha * current_lambda[m] + (1.0 - kEmaAlpha) * ema;
    }

    assignment_.clear();
    for (int m = 0; m < M; ++m) {
        for (int w = 0; w < W; ++w) {
            if (col_val[w * M + m] > kEps) {
                assignment_[models[m]].push_back(workers[w].worker_id);
            }
        }
    }
}

// ---------------------------------------------------------------------------
// Phase 2: Proteus-AB adaptive batching per worker (runs in thread_)
// ---------------------------------------------------------------------------
void ProteusScheduler::apply_ab_per_worker() {
    auto all_workers = worker_registry_.all();
    if (all_workers.empty()) return;

    auto now_tp  = SteadyClock::now();
    int64_t now_ms = now_wall_ms();

    // Expired-task pruning: discard head tasks whose absolute deadline has
    // already passed.  Without this, workers waste time executing tasks that
    // will certainly fail SLO, blocking fresher tasks in the queue behind them.
    // This mirrors the identical fix applied to Clockwork, Shepherd, and
    // CocoServe (result.md §2.2-2.4).
    for (const auto& model : task_queue_.non_empty_models()) {
        coco::Task head;
        while (task_queue_.peek(model, head) &&
               now_ms > head.arrival_time_ms() + head.latency_slo_ms()) {
            task_queue_.pop(model, 1);
        }
    }

    for (const auto& worker : all_workers) {
        // Skip busy workers
        if (worker.estimated_free_time > now_tp) continue;

        // Collect models assigned to this worker by the LP.
        std::vector<std::string> assigned_models;
        {
            std::lock_guard<std::mutex> lk(assignment_mu_);
            for (const auto& kv : assignment_) {
                for (const auto& wid : kv.second) {
                    if (wid == worker.worker_id) {
                        assigned_models.push_back(kv.first);
                        break;
                    }
                }
            }
        }

        struct Candidate {
            std::string model;
            int         batch_size;
            int64_t     deadline;
        };
        std::vector<Candidate> candidates;

        for (const auto& model : assigned_models) {
            std::size_t q = task_queue_.size(model);
            if (q == 0) continue;

            coco::Task head;
            if (!task_queue_.peek(model, head)) continue;

            int64_t deadline  = head.arrival_time_ms() + head.latency_slo_ms();
            int64_t slo_ms    = head.latency_slo_ms();

            // In a single pass find both:
            //   b     — largest power-of-2 batch ≤ queue depth (dispatch candidate)
            //   b_opt — argmax(bs/lat) over ALL SLO-feasible power-of-2 batches
            //           (throughput-optimal target; may be larger than current q)
            int    b      = 0;   double lat_b    = 0.0;
            int    b_opt  = 0;   double lat_opt  = 0.0;
            double best_rate = 0.0;
            try {
                auto bs_list = profiler_.supported_batch_sizes(model, worker.device_type);
                for (auto it = bs_list.rbegin(); it != bs_list.rend(); ++it) {
                    int bs = *it;
                    if ((bs & (bs - 1)) != 0) continue;  // power of 2 only
                    double lat = 0.0;
                    try { lat = profiler_.get_latency(model, worker.device_type, bs); }
                    catch (...) { continue; }
                    if (lat <= 0.0) continue;

                    // b: largest pow2 ≤ q (first match when iterating rbegin→rend)
                    if (b == 0 && static_cast<std::size_t>(bs) <= q) {
                        b = bs; lat_b = lat;
                    }
                    // b_opt: argmax bs/lat within SLO (independent of queue depth)
                    if (lat <= static_cast<double>(slo_ms)) {
                        double rate = bs / lat;
                        if (rate > best_rate) {
                            best_rate = rate;
                            b_opt = bs; lat_opt = lat;
                        }
                    }
                }
            } catch (...) {}
            if (b == 0) continue;  // no usable batch size in profiler → skip
            if (b_opt == 0) b_opt = b;  // fallback: no SLO-feasible opt found

            int dispatch_bs = std::min(b, b_opt);

            // Proteus-AB: arrival-rate-aware non-work-conserving wait.
            // Wait for b_opt only if the arrival-rate EMA predicts enough tasks will
            // accumulate before t_max_wait_opt, and the head task is not yet urgent.
            if (b_opt > b) {
                int64_t t_max_wait_opt = deadline - static_cast<int64_t>(lat_opt);

                int64_t waited_ms  = now_ms - head.arrival_time_ms();
                bool urgent        = (waited_ms * 4 >= slo_ms);  // 25% SLO threshold
                bool near_deadline = (now_ms + static_cast<int64_t>(lat_b) >= deadline);

                if (!urgent && !near_deadline && now_ms < t_max_wait_opt) {
                    // Use count_recent directly for the NWC lambda estimate —
                    // NOT the EMA (which includes the drain-floor and reflects
                    // LP demand, not actual admitted arrival rate).  Using
                    // count_recent here means: "how many tasks were actually
                    // admitted in the last 200ms?" — the correct signal for
                    // predicting future arrivals to fill b_opt.
                    constexpr int64_t kNwcWindowMs = 200;
                    double lambda_m = static_cast<double>(
                        task_queue_.count_recent(model, now_ms - kNwcWindowMs)) /
                        static_cast<double>(kNwcWindowMs);

                    // Head-age gate: if the head task has been waiting longer than
                    // max(50ms, SLO/5), new arrivals have likely stopped (MMPP
                    // quiet phase or post-AC-rejection drought).  Skip the NWC
                    // check entirely and dispatch immediately.
                    constexpr int64_t kMinFreshWindowMs = 50;
                    int64_t head_age_ms  = now_ms - head.arrival_time_ms();
                    int64_t fresh_window = std::max(kMinFreshWindowMs, slo_ms / 5);
                    bool    stale_ema    = (head_age_ms > fresh_window);

                    if (!stale_ema) {
                        int    still_needed = b_opt - static_cast<int>(q);
                        double remaining_ms = static_cast<double>(t_max_wait_opt - now_ms);
                        if (lambda_m <= 0.0 ||
                            lambda_m * remaining_ms >= static_cast<double>(still_needed)) {
                            continue;  // non-work-conserving wait for b_opt
                        }
                    }
                }
            }

            candidates.push_back({model, dispatch_bs, deadline});
        }

        // Work-stealing: when LP-assigned models produce no dispatchable candidate,
        // scan all non-empty models for tasks that have consumed >= 25% of their SLO.
        // NWC is disabled for work-stealing; use the largest deadline-feasible batch.
        if (candidates.empty()) {
            for (const auto& model : task_queue_.non_empty_models()) {
                coco::Task head;
                if (!task_queue_.peek(model, head)) continue;
                int64_t waited_ms = now_ms - head.arrival_time_ms();
                int64_t slo_ms    = head.latency_slo_ms();
                if (waited_ms * 4 < slo_ms) continue;  // not yet urgent (< 25% SLO)
                int64_t deadline = head.arrival_time_ms() + slo_ms;
                std::size_t q    = task_queue_.size(model);
                int    b_steal   = 0;
                try {
                    for (int bs : profiler_.supported_batch_sizes(model, worker.device_type)) {
                        if (bs & (bs - 1)) continue;  // power of 2 only
                        if (static_cast<std::size_t>(bs) > q) continue;
                        double lat = 0.0;
                        try { lat = profiler_.get_latency(model, worker.device_type, bs); }
                        catch (...) { continue; }
                        if (lat > 0.0 && now_ms + static_cast<int64_t>(lat) <= deadline)
                            b_steal = bs;  // keep largest feasible
                    }
                } catch (...) {}
                if (b_steal > 0) candidates.push_back({model, b_steal, deadline});
            }
        }

        if (candidates.empty()) continue;

        // EDF: dispatch the model with the earliest deadline
        auto& chosen = *std::min_element(
            candidates.begin(), candidates.end(),
            [](const Candidate& a, const Candidate& b) {
                return a.deadline < b.deadline;
            });

        auto tasks = task_queue_.pop(chosen.model, chosen.batch_size);
        if (tasks.empty()) continue;

        double lat_ms = 0.0;
        try {
            lat_ms = profiler_.get_latency(
                chosen.model, worker.device_type,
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
