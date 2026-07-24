#include "cocoserve/controller/cocoserve_scheduler.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <ctime>
#include <iomanip>
#include <iostream>
#include <set>

// HiGHS C API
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

double elapsed_ms(std::chrono::steady_clock::time_point start,
                  std::chrono::steady_clock::time_point end) {
    return std::chrono::duration<double, std::milli>(end - start).count();
}

double current_thread_cpu_ms() {
#if defined(CLOCK_THREAD_CPUTIME_ID)
    timespec ts;
    if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts) == 0) {
        return static_cast<double>(ts.tv_sec) * 1000.0 +
               static_cast<double>(ts.tv_nsec) / 1e6;
    }
#endif
    return 0.0;
}

bool env_truthy(const char* name) {
    const char* raw = std::getenv(name);
    if (raw == nullptr || *raw == '\0') return false;
    std::string value(raw);
    return value != "0" && value != "false" && value != "FALSE";
}

} // anonymous namespace

// ===========================================================================
// Constructor / Destructor
// ===========================================================================

CocoServeScheduler::CocoServeScheduler(Profiler&       profiler,
                                       TaskQueue&      task_queue,
                                       WorkerRegistry& worker_registry,
                                       DispatchFn      dispatch_fn,
                                       int             interval_ms,
                                       int             q_min,
                                       int             plan_period_ms,
                                       int             smoothing_window_ms,
                                       int             num_groups,
                                       double          urgency_alpha,
                                       double          nwc_disable_frac,
                                       bool            use_distance_ilp,
                                       bool            use_urgency_ilp)
    : profiler_(profiler)
    , task_queue_(task_queue)
    , worker_registry_(worker_registry)
    , dispatch_fn_(std::move(dispatch_fn))
    , interval_ms_(interval_ms)
    , q_min_(q_min)
    , plan_period_ms_(plan_period_ms)
    , smoothing_window_ms_(std::max(1, smoothing_window_ms))
    , num_groups_(num_groups)
    , urgency_alpha_(urgency_alpha)
    , nwc_disable_frac_(nwc_disable_frac)
    , use_distance_ilp_(use_distance_ilp)
    , use_urgency_ilp_(use_urgency_ilp)
{
    init_overhead_from_env();
}

CocoServeScheduler::~CocoServeScheduler() {
    stop();
}

void CocoServeScheduler::init_overhead_from_env() {
    if (!env_truthy("COCOSERVE_OVERHEAD_ENABLE")) return;

    const char* path = std::getenv("COCOSERVE_OVERHEAD_CSV");
    if (path == nullptr || *path == '\0') {
        std::cerr << "[CocoServeScheduler] COCOSERVE_OVERHEAD_ENABLE is set "
                  << "but COCOSERVE_OVERHEAD_CSV is empty; overhead logging disabled\n";
        return;
    }

    overhead_csv_.open(path, std::ios::out | std::ios::trunc);
    if (!overhead_csv_.is_open()) {
        std::cerr << "[CocoServeScheduler] failed to open overhead CSV: "
                  << path << "\n";
        return;
    }

    overhead_enabled_ = true;
    overhead_csv_
        << "event,seq,stage,wall_start_ms,wall_ms,cpu_ms,active_tick,"
        << "active_model_count,worker_count,idle_worker_count,dispatch_count,"
        << "dispatched_task_count,replan_triggered,planner_period_ms,status\n";
}

void CocoServeScheduler::record_overhead_event(const OverheadEvent& event) {
    if (!overhead_enabled_) return;

    std::lock_guard<std::mutex> lk(overhead_mu_);
    if (!overhead_csv_.is_open()) return;

    overhead_csv_ << event.event << ','
                  << (++overhead_seq_) << ','
                  << event.stage << ','
                  << event.wall_start_ms << ','
                  << std::fixed << std::setprecision(3)
                  << event.wall_ms << ','
                  << event.cpu_ms << ','
                  << (event.active_tick ? 1 : 0) << ','
                  << event.active_model_count << ','
                  << event.worker_count << ','
                  << event.idle_worker_count << ','
                  << event.dispatch_count << ','
                  << event.dispatched_task_count << ','
                  << (event.replan_triggered ? 1 : 0) << ','
                  << plan_period_ms_ << ','
                  << event.status << '\n';
}

CocoServeScheduler::PlanningOverheadScope::PlanningOverheadScope(
    CocoServeScheduler& scheduler,
    const std::string& stage)
    : scheduler(scheduler)
    , stage(stage)
    , enabled(scheduler.overhead_enabled_)
{
    if (!enabled) return;
    wall_start_ms = now_wall_ms();
    start = std::chrono::steady_clock::now();
    cpu_start_ms = current_thread_cpu_ms();
}

void CocoServeScheduler::PlanningOverheadScope::finish(
    const std::string& status)
{
    if (!enabled) return;

    OverheadEvent event;
    event.event = "planning";
    event.stage = stage;
    event.wall_start_ms = wall_start_ms;
    event.wall_ms = elapsed_ms(start, std::chrono::steady_clock::now());
    event.cpu_ms = current_thread_cpu_ms() - cpu_start_ms;
    event.status = status;
    scheduler.record_overhead_event(event);
}

void CocoServeScheduler::clear_plan_assignment() {
    std::lock_guard<std::mutex> lk(herd_mu_);
    herd_group_.clear();
    worker_group_.clear();
    herd_solved_.store(true);
}

// ===========================================================================
// IScheduler interface
// ===========================================================================

void CocoServeScheduler::start() {
    if (running_.exchange(true)) return;

    plan_running_.store(true);
    plan_thread_ = std::thread(&CocoServeScheduler::plan_run_loop, this);

    thread_ = std::thread(&CocoServeScheduler::run_loop, this);
}

void CocoServeScheduler::stop() {
    running_.store(false);
    plan_running_.store(false);

    cv_.notify_all();
    plan_cv_.notify_all();

    if (thread_.joinable())      thread_.join();
    if (plan_thread_.joinable()) plan_thread_.join();
}

void CocoServeScheduler::notify() {
    cv_.notify_one();
}

void CocoServeScheduler::plan_once_for_benchmark() {
    if (use_distance_ilp_) solve_distance_ilp();
    else                   solve_herd();
}

// ===========================================================================
// Data-plane loop
// ===========================================================================

void CocoServeScheduler::run_loop() {
    while (running_.load()) {
        schedule_once();
        std::unique_lock<std::mutex> lk(cv_mu_);
        cv_.wait_for(lk, std::chrono::milliseconds(interval_ms_),
                     [this] { return !running_.load(); });
    }
}

// ===========================================================================
// schedule_once
//
// For each idle worker:
//   1. Find best model in the worker's HERD group using urgency-weighted score.
//   2. NWC: defer if a larger batch can fit within deadline and task is not urgent.
//   3. Dispatch the winning (model, batch).
//
// score = (b_star / lat_star) * (1 + urgency_alpha * elapsed_frac)
// NWC:   skip if b_next fits deadline AND elapsed_frac < nwc_disable_frac
// ===========================================================================

void CocoServeScheduler::schedule_once() {
    int  overhead_active_model_count = 0;
    int  overhead_worker_count = 0;
    int  overhead_idle_worker_count = 0;
    int  overhead_dispatch_count = 0;
    int  overhead_dispatched_task_count = 0;
    bool overhead_replan_triggered = false;

    if (overhead_enabled_) {
        overhead_active_model_count =
            static_cast<int>(task_queue_.non_empty_models().size());
        auto overhead_workers = worker_registry_.all();
        overhead_worker_count = static_cast<int>(overhead_workers.size());
        auto overhead_now = SteadyClock::now();
        for (const auto& worker : overhead_workers) {
            if (worker.estimated_free_time <= overhead_now) {
                ++overhead_idle_worker_count;
            }
        }
    }

    struct TickScope {
        CocoServeScheduler* self;
        bool enabled;
        int64_t wall_start_ms;
        std::chrono::steady_clock::time_point start;
        int& dispatch_count;
        int& dispatched_task_count;
        bool& replan_triggered;
        int active_model_count;
        int worker_count;
        int idle_worker_count;

        ~TickScope() {
            if (!enabled) return;
            CocoServeScheduler::OverheadEvent event;
            event.event = "tick";
            event.stage = "online";
            event.wall_start_ms = wall_start_ms;
            event.wall_ms = elapsed_ms(start, std::chrono::steady_clock::now());
            event.active_model_count = active_model_count;
            event.worker_count = worker_count;
            event.idle_worker_count = idle_worker_count;
            event.dispatch_count = dispatch_count;
            event.dispatched_task_count = dispatched_task_count;
            event.replan_triggered = replan_triggered;
            event.active_tick = active_model_count > 0 ||
                                dispatch_count > 0 ||
                                replan_triggered;
            event.status = "ok";
            self->record_overhead_event(event);
        }
    } overhead_scope{
        this,
        overhead_enabled_,
        now_wall_ms(),
        std::chrono::steady_clock::now(),
        overhead_dispatch_count,
        overhead_dispatched_task_count,
        overhead_replan_triggered,
        overhead_active_model_count,
        overhead_worker_count,
        overhead_idle_worker_count
    };

    // Bootstrap: solve inline on first call when plan thread has not run yet.
    // Check without holding herd_mu_ to avoid deadlock (solve_*() acquires it).
    if (!herd_solved_.load()) {
        bool needs_solve;
        {
            std::lock_guard<std::mutex> lk(herd_mu_);
            needs_solve = !herd_solved_.load();
        }
        if (needs_solve) {
            if (use_distance_ilp_) solve_distance_ilp();
            else                   solve_herd();
        }
    }

    auto workers = worker_registry_.all();
    if (workers.empty()) return;

    auto    now_tp = SteadyClock::now();
    int64_t now    = now_wall_ms();

    // Snapshot HERD group assignment for this scheduling round.
    std::unordered_map<std::string, int> herd_snap;
    std::unordered_map<std::string, int> worker_snap;
    {
        std::lock_guard<std::mutex> lk(herd_mu_);
        herd_snap   = herd_group_;
        worker_snap = worker_group_;
    }

    // Prune expired and twilight head tasks from every model queue.
    //
    // Expired tasks (now > arrival + slo): past their deadline, will certainly
    // fail SLO — drop immediately to unblock fresher tasks behind them.
    //
    // Twilight tasks (remaining < min_lat1): not yet formally expired but no
    // worker can finish even a single-item batch before the deadline.  Without
    // this pruning, twilight tasks sit at the queue head indefinitely (the
    // fallback in eval_model skips but does not remove them), causing all
    // workers to idle for the entire twilight window and collapsing utilization.
    for (const auto& m : task_queue_.non_empty_models()) {
        // Fastest possible execution for this model (b=1 on any worker).
        double min_lat1 = std::numeric_limits<double>::max();
        for (const auto& w : workers) {
            try {
                double l = profiler_.get_latency(m, w.device_type, 1);
                if (l < min_lat1) min_lat1 = l;
            } catch (...) {}
        }

        coco::Task hd;
        while (task_queue_.peek(m, hd)) {
            int64_t deadline  = hd.arrival_time_ms() + hd.latency_slo_ms();
            int64_t remaining = deadline - now;
            if (remaining <= 0) {
                task_queue_.pop(m, 1);   // expired: past deadline
            } else if (min_lat1 < std::numeric_limits<double>::max() &&
                       remaining < static_cast<int64_t>(min_lat1)) {
                task_queue_.pop(m, 1);   // twilight: doomed even at b=1
            } else {
                break;
            }
        }
    }

    // Urgency-triggered plan rerun: wake plan thread early when any head task
    // has consumed > 20% of its SLO budget.  Cooldown: skip if the plan thread
    // completed a solve less than kMinRePlanMs ago to prevent continuous MILP
    // solving under extreme overload (where urgency is always triggered).
    constexpr int64_t kMinRePlanMs = 200;
    if (!plan_triggered_.load() &&
        (now - last_plan_ms_.load()) >= kMinRePlanMs) {
        for (const auto& m : task_queue_.non_empty_models()) {
            coco::Task head;
            if (!task_queue_.peek(m, head)) continue;
            int64_t slo_ms  = head.latency_slo_ms();
            int64_t elapsed = now - head.arrival_time_ms();
            if (slo_ms > 0 &&
                static_cast<double>(elapsed) / slo_ms > 0.2) {
                plan_triggered_.store(true);
                overhead_replan_triggered = true;
                plan_cv_.notify_one();
                break;
            }
        }
    }

    // eval_model: compute the best (b_star, score) for a model on this worker.
    // allow_dispatched: if false, skip models already dispatched this round.
    // nwc_enabled: if true, apply NWC deferral logic.
    // nwc_deferred (out): set to true if NWC caused a deferral on any model.
    auto eval_model = [&](const std::string& model,
                          bool               allow_dispatched,
                          bool               nwc_enabled,
                          const WorkerInfo&  worker,
                          int                w_group,
                          double&            best_score,
                          int&               best_bs,
                          std::string&       best_model,
                          int64_t&           best_deadline,
                          std::unordered_map<std::string, int>& dispatch_count,
                          bool&              nwc_deferred)
    {
        if (!allow_dispatched) {
            // dispatch_count early-exit: skip models already served this round.
            auto it = dispatch_count.find(model);
            if (it != dispatch_count.end() && it->second >= 1) return;
        }

        // Group filter: only serve models in this worker's HERD group.
        if (w_group >= 0) {
            auto git = herd_snap.find(model);
            if (git != herd_snap.end() && git->second != w_group) return;
        }

        coco::Task head;
        if (!task_queue_.peek(model, head)) return;

        int64_t deadline    = head.arrival_time_ms() + head.latency_slo_ms();
        int64_t slo_ms      = head.latency_slo_ms();
        int64_t elapsed_ms  = now - head.arrival_time_ms();
        double  elapsed_frac = (slo_ms > 0)
            ? std::min(1.0, std::max(0.0,
                  static_cast<double>(elapsed_ms) / static_cast<double>(slo_ms)))
            : 0.0;

        // SLO-adaptive q_min: when the head task has consumed ≥30% of its SLO
        // budget, lower the threshold to 1 so a single queued task is not
        // indefinitely starved waiting for a second arrival.
        if (!allow_dispatched) {
            int q_size = static_cast<int>(task_queue_.size(model));
            int effective_q_min = (elapsed_frac >= 0.3) ? 1 : q_min_;
            if (q_size < effective_q_min) return;
        }

        std::size_t q     = task_queue_.size(model);
        int         b_max = 1;
        while (b_max * 2 <= static_cast<int>(q)) b_max *= 2;

        // Largest feasible power-of-2 batch that finishes before deadline.
        int    b_star   = 0;
        double lat_star = 0.0;
        for (int b = b_max; b >= 1; b /= 2) {
            double lat = 0.0;
            try { lat = profiler_.get_latency(model, worker.device_type, b); }
            catch (...) { continue; }
            if (now + static_cast<int64_t>(lat) <= deadline) {
                b_star = b; lat_star = lat; break;
            }
        }
        // Best-effort fallback: dispatch b=1 only when it can still meet the
        // deadline.  Dispatching tasks that will certainly miss their SLO wastes
        // worker cycles that could serve fresher, feasible requests.
        if (b_star == 0) {
            double lat1 = 0.0;
            try { lat1 = profiler_.get_latency(model, worker.device_type, 1); }
            catch (...) { return; }
            if (now + static_cast<int64_t>(lat1) > deadline) return;
            b_star = 1; lat_star = lat1;
        }

        // NWC: defer if the next larger batch can still meet the deadline
        // and the task has not consumed nwc_disable_frac of its SLO budget.
        // Only defer when q < b_next (accumulating more tasks is still useful).
        if (nwc_enabled) {
            int    b_next   = b_star * 2;
            double lat_next = 0.0;
            bool   has_next = false;
            try {
                lat_next = profiler_.get_latency(model, worker.device_type, b_next);
                has_next = true;
            } catch (...) {}
            if (has_next && static_cast<std::size_t>(b_next) > q) {
                bool can_wait = (now + static_cast<int64_t>(lat_next) <= deadline);
                // At tight SLOs (< 100ms) shrink the "fresh task" window so NWC
                // almost never defers: only tasks younger than 1ms qualify.
                double effective_nwc_frac = (slo_ms > 0 && slo_ms < 100)
                    ? std::min(nwc_disable_frac_, 0.02)
                    : nwc_disable_frac_;
                bool not_urgent = (elapsed_frac < effective_nwc_frac);
                if (can_wait && not_urgent) {
                    nwc_deferred = true;
                    return;  // defer: wait for a larger batch
                }
            }
        }

        // Urgency-weighted throughput score.
        double throughput = (lat_star > 0.0)
            ? static_cast<double>(b_star) / lat_star
            : static_cast<double>(b_star);
        double score = throughput * (1.0 + urgency_alpha_ * elapsed_frac);

        if (score > best_score ||
            (score == best_score && deadline < best_deadline)) {
            best_score    = score;
            best_bs       = b_star;
            best_model    = model;
            best_deadline = deadline;
        }
    };

    for (const auto& worker : workers) {
        if (worker.estimated_free_time > now_tp) continue;

        int w_group = -1;
        {
            auto it = worker_snap.find(worker.worker_id);
            if (it != worker_snap.end()) w_group = it->second;
        }

        double      best_score    = -1.0;
        int         best_bs       = 0;
        std::string best_model;
        int64_t     best_deadline = std::numeric_limits<int64_t>::max();
        std::unordered_map<std::string, int> dispatch_count;
        bool        nwc_deferred  = false;

        // Primary pass: group-filtered, NWC enabled.
        for (const auto& model : task_queue_.non_empty_models()) {
            eval_model(model, false, true, worker, w_group,
                       best_score, best_bs, best_model, best_deadline,
                       dispatch_count, nwc_deferred);
        }

        // Work-stealing fallback: if own group had nothing, try other groups.
        if (best_bs == 0 && !nwc_deferred && w_group >= 0) {
            for (const auto& model : task_queue_.non_empty_models()) {
                auto git = herd_snap.find(model);
                if (git != herd_snap.end() && git->second == w_group) continue;
                eval_model(model, false, true, worker, -1,
                           best_score, best_bs, best_model, best_deadline,
                           dispatch_count, nwc_deferred);
            }
        }

        // Last resort: NWC off, allow already-dispatched models.
        // Fire whenever the primary and work-stealing passes found nothing,
        // regardless of whether NWC deferred a model.  NWC deferring model B
        // must not prevent model A (queue < q_min) from being served; the last
        // resort bypasses both q_min and NWC so every non-empty queue is a
        // candidate, and workers never idle when there is work to do.
        if (best_bs == 0) {
            for (const auto& model : task_queue_.non_empty_models()) {
                eval_model(model, true, false, worker, -1,
                           best_score, best_bs, best_model, best_deadline,
                           dispatch_count, nwc_deferred);
            }
        }

        if (best_bs == 0 || best_model.empty()) continue;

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

        dispatch_count[best_model]++;
        ++overhead_dispatch_count;
        overhead_dispatched_task_count += static_cast<int>(tasks.size());
        dispatch_fn_(worker.worker_id, tasks);
    }
}

// ===========================================================================
// Control-plane loop
// ===========================================================================

void CocoServeScheduler::plan_run_loop() {
    while (plan_running_.load()) {
        plan_triggered_.store(false);
        if (use_distance_ilp_) solve_distance_ilp();
        else                   solve_herd();
        // Record wall-clock time of last completed plan solve.
        // Used by schedule_once() to enforce a minimum re-plan interval so
        // that continuous MILP solving (triggered by urgency at extreme load)
        // does not starve the data-plane loop.
        last_plan_ms_.store(now_wall_ms());

        std::unique_lock<std::mutex> lk(plan_cv_mu_);
        plan_cv_.wait_for(
            lk,
            std::chrono::milliseconds(plan_period_ms_),
            [this] { return plan_triggered_.load() || !plan_running_.load(); });
    }
}

// ===========================================================================
// solve_herd — HERD ILP via HiGHS
//
// Same formulation as Shepherd's HERD, with SPT urgency weighting added to
// the coupling coefficient so fast, high-demand models attract more workers.
//
// Variables: x[m][j] ∈ {0,1}, y[w][j] ∈ {0,1}, z ∈ R≥0
// Objective: max z
// R1: Σ_j x[m][j] = 1  ∀m
// R2: Σ_j y[w][j] = 1  ∀w
// R3: Σ_w y[w][j] - W·x[m][j] - (tp[m]/lat_min[m])·urgency[m]·z ≥ -W  ∀m,j
// ===========================================================================

void CocoServeScheduler::solve_herd() {
    PlanningOverheadScope overhead(*this, "herd_ilp");

    auto models  = task_queue_.non_empty_models();
    auto workers = worker_registry_.all();

    int M = static_cast<int>(models.size());
    int W = static_cast<int>(workers.size());

    if (M == 0 || W == 0) {
        clear_plan_assignment();
        overhead.finish("empty");
        return;
    }

    // G: number of groups = number of distinct device types when auto.
    std::set<std::string> device_type_set;
    for (const auto& w : workers) device_type_set.insert(w.device_type);
    int num_dt = static_cast<int>(device_type_set.size());
    int G = (num_groups_ > 0) ? num_groups_ : std::min(W, M);
    G = std::max(1, std::min(G, std::min(W, M)));
    (void)num_dt;

    // Peak throughput and minimum bs=1 latency per model (for SPT coefficient).
    std::vector<double> tp(M, 0.0);
    std::vector<double> lat_min(M, 1.0);
    for (int m = 0; m < M; ++m) {
        double min_lat_1 = 1e9;
        for (const auto& w : workers) {
            std::vector<int> bs_list;
            try { bs_list = profiler_.supported_batch_sizes(models[m], w.device_type); }
            catch (...) { continue; }
            for (int bs : bs_list) {
                if ((bs & (bs - 1)) != 0) continue;
                double lat = 0.0;
                try { lat = profiler_.get_latency(models[m], w.device_type, bs); }
                catch (...) { continue; }
                if (lat > 0.0) {
                    tp[m] = std::max(tp[m], bs / lat);
                    if (bs == 1) min_lat_1 = std::min(min_lat_1, lat);
                }
            }
        }
        if (tp[m] <= 0.0) tp[m] = 1.0;
        lat_min[m] = (min_lat_1 < 1e9 && min_lat_1 > 0.0) ? min_lat_1 : 1.0;
    }

    std::vector<double> urgency(M, 1.0);
    if (use_urgency_ilp_) {
        // Models near their SLO deadline receive a larger coupling
        // coefficient, attracting more worker capacity in the ILP.
        int64_t now_ms = now_wall_ms();
        for (int m = 0; m < M; ++m) {
            coco::Task head;
            if (task_queue_.peek(models[m], head)) {
                int64_t slo_ms  = head.latency_slo_ms();
                int64_t elapsed = now_ms - head.arrival_time_ms();
                double ef = (slo_ms > 0)
                    ? std::min(1.0, std::max(0.0,
                          static_cast<double>(elapsed) / slo_ms))
                    : 0.0;
                urgency[m] = 1.0 + 9.0 * ef;
            }
        }
    }

    int num_x   = M * G;
    int num_y   = W * G;
    int col_z   = num_x + num_y;
    int num_col = col_z + 1;

    std::vector<double> col_cost(num_col, 0.0);
    col_cost[col_z] = -1.0;

    std::vector<double> col_lower(num_col, 0.0);
    std::vector<double> col_upper(num_col);
    for (int i = 0; i < num_x + num_y; ++i) col_upper[i] = 1.0;
    col_upper[col_z] = static_cast<double>(W);

    int num_row = M + W + M * G;
    std::vector<double> row_lower(num_row, -1e30);
    std::vector<double> row_upper(num_row);

    for (int m = 0; m < M; ++m) { row_lower[m] = 1.0; row_upper[m] = 1.0; }
    for (int w = 0; w < W; ++w) { row_lower[M + w] = 1.0; row_upper[M + w] = 1.0; }
    for (int r = M + W; r < num_row; ++r) {
        row_lower[r] = static_cast<double>(-W);
        row_upper[r] = 1e30;
    }

    std::vector<HighsInt> a_start;
    std::vector<HighsInt> a_index;
    std::vector<double>   a_value;
    a_start.reserve(num_row + 1);

    for (int m = 0; m < M; ++m) {
        a_start.push_back(static_cast<HighsInt>(a_index.size()));
        for (int j = 0; j < G; ++j) {
            a_index.push_back(static_cast<HighsInt>(m * G + j));
            a_value.push_back(1.0);
        }
    }
    for (int w = 0; w < W; ++w) {
        a_start.push_back(static_cast<HighsInt>(a_index.size()));
        for (int j = 0; j < G; ++j) {
            a_index.push_back(static_cast<HighsInt>(num_x + w * G + j));
            a_value.push_back(1.0);
        }
    }
    for (int m = 0; m < M; ++m) {
        for (int j = 0; j < G; ++j) {
            a_start.push_back(static_cast<HighsInt>(a_index.size()));
            for (int w = 0; w < W; ++w) {
                a_index.push_back(static_cast<HighsInt>(num_x + w * G + j));
                a_value.push_back(1.0);
            }
            a_index.push_back(static_cast<HighsInt>(m * G + j));
            a_value.push_back(-static_cast<double>(W));
            double spt_coeff = (tp[m] / lat_min[m]) * urgency[m];
            a_index.push_back(static_cast<HighsInt>(col_z));
            a_value.push_back(-spt_coeff);
        }
    }
    a_start.push_back(static_cast<HighsInt>(a_index.size()));
    int num_nz = static_cast<int>(a_index.size());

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

    std::lock_guard<std::mutex> lk(herd_mu_);
    herd_group_.clear();
    worker_group_.clear();

    if (status == kHighsModelStatusOptimal ||
        status == kHighsModelStatusObjectiveBound ||
        status == kHighsModelStatusObjectiveTarget) {
        for (int m = 0; m < M; ++m) {
            int best_j = 0; double best_v = col_val[m * G];
            for (int j = 1; j < G; ++j) {
                if (col_val[m * G + j] > best_v) { best_v = col_val[m * G + j]; best_j = j; }
            }
            herd_group_[models[m]] = best_j;
        }
        for (int w = 0; w < W; ++w) {
            int best_j = 0; double best_v = col_val[num_x + w * G];
            for (int j = 1; j < G; ++j) {
                if (col_val[num_x + w * G + j] > best_v) {
                    best_v = col_val[num_x + w * G + j]; best_j = j;
                }
            }
            worker_group_[workers[w].worker_id] = best_j;
        }
    }

    herd_solved_.store(true);
    overhead.finish(
        (status == kHighsModelStatusOptimal ||
         status == kHighsModelStatusObjectiveBound ||
         status == kHighsModelStatusObjectiveTarget)
            ? "ok"
            : "fallback");
}

// ===========================================================================
// solve_distance_ilp — Distance-based ILP via HiGHS
//
// Maximises minimum coverage ratio z = min_m Σ_{j,k} q[m][j][k]/need[m][j]
// where need[m][j] = rate[m] / tp[m][j].  Device-type-aware: each device
// type j has its own integer worker count a[j][k] per group k.
//
// Variable layout:
//   x[m][k]    col = m*G + k                        (M*G binary)
//   a[j][k]    col = M*G + j*G + k                  (J*G integer, 0..Wj)
//   q[m][j][k] col = M*G + J*G + (m*J+j)*G + k     (M*J*G integer)
//   z          col = M*G + J*G + M*J*G              (continuous)
// ===========================================================================

void CocoServeScheduler::solve_distance_ilp() {
    PlanningOverheadScope overhead(*this, "distance_ilp");

    auto models  = task_queue_.non_empty_models();
    auto workers = worker_registry_.all();

    int M = static_cast<int>(models.size());
    int W = static_cast<int>(workers.size());

    if (M == 0 || W == 0) {
        clear_plan_assignment();
        overhead.finish("empty");
        return;
    }

    // Enumerate distinct device types.
    std::vector<std::string>              dev_types;
    std::unordered_map<std::string, int>  dev_index;
    std::vector<std::vector<std::string>> workers_of_type;

    for (const auto& w : workers) {
        if (dev_index.find(w.device_type) == dev_index.end()) {
            dev_index[w.device_type] = static_cast<int>(dev_types.size());
            dev_types.push_back(w.device_type);
            workers_of_type.emplace_back();
        }
        workers_of_type[dev_index[w.device_type]].push_back(w.worker_id);
    }
    int J = static_cast<int>(dev_types.size());

    std::vector<int> Wj(J, 0);
    for (int j = 0; j < J; ++j) Wj[j] = static_cast<int>(workers_of_type[j].size());

    int G = (num_groups_ > 0) ? num_groups_ : std::min(W, M);
    if (num_groups_ >= 999) {
        // GInf：每 worker 独占一组，上限为 W（不限于 M）
        G = std::max(1, std::min(G, W));
    } else {
        G = std::max(1, std::min(G, std::min(W, M)));
    }

    // Peak throughput t[m][j] (req/ms).
    std::vector<std::vector<double>> tp(M, std::vector<double>(J, 0.0));
    for (int m = 0; m < M; ++m) {
        for (int j = 0; j < J; ++j) {
            std::vector<int> bs_list;
            try { bs_list = profiler_.supported_batch_sizes(models[m], dev_types[j]); }
            catch (...) { continue; }
            for (int bs : bs_list) {
                if ((bs & (bs - 1)) != 0) continue;
                double lat = 0.0;
                try { lat = profiler_.get_latency(models[m], dev_types[j], bs); }
                catch (...) { continue; }
                if (lat > 0.0) tp[m][j] = std::max(tp[m][j], bs / lat);
            }
        }
    }

    // EMA arrival rate r[m] (req/ms).
    static constexpr double  kEmaAlpha     = 0.5;
    int64_t now_ms   = now_wall_ms();
    int64_t ema_window_ms = std::max<int64_t>(1, smoothing_window_ms_);
    int64_t since_ms = now_ms - ema_window_ms;
    std::vector<double> rate(M, 0.0);
    for (int m = 0; m < M; ++m) {
        int64_t cnt = task_queue_.count_recent(models[m], since_ms);
        if (cnt == 0) cnt = static_cast<int64_t>(task_queue_.size(models[m]));
        double win_rate = static_cast<double>(cnt) / static_cast<double>(ema_window_ms);
        auto it = ema_rate_.find(models[m]);
        double prev = (it != ema_rate_.end()) ? it->second : win_rate;
        ema_rate_[models[m]] = kEmaAlpha * win_rate + (1.0 - kEmaAlpha) * prev;
        rate[m] = std::max(ema_rate_[models[m]], 1e-6);
    }

    // servable[m]: at least one device type has profiler data.
    std::vector<bool> servable(M, false);
    for (int m = 0; m < M; ++m)
        for (int j = 0; j < J; ++j)
            if (tp[m][j] > 0.0) { servable[m] = true; break; }

    // need[m][j] = rate[m] / tp[m][j], clamped to 1/tp so coverage is meaningful.
    std::vector<std::vector<double>> need(M, std::vector<double>(J, 0.0));
    for (int m = 0; m < M; ++m)
        for (int j = 0; j < J; ++j)
            need[m][j] = (tp[m][j] > 0.0)
                ? std::max(rate[m] / tp[m][j], 1.0 / tp[m][j])
                : 0.0;

    // Variable layout
    int MG  = M * G;
    int JG  = J * G;
    int MJG = M * J * G;
    int col_z   = MG + JG + MJG;
    int num_col = col_z + 1;

    auto col_x = [&](int m, int k) { return m * G + k; };
    auto col_a = [&](int j, int k) { return MG + j * G + k; };
    auto col_q = [&](int m, int j, int k) { return MG + JG + (m * J + j) * G + k; };

    std::vector<double> col_cost(num_col, 0.0);
    col_cost[col_z] = -1.0;

    std::vector<double> col_lower(num_col, 0.0);
    std::vector<double> col_upper(num_col, 0.0);
    for (int m = 0; m < M; ++m) for (int k = 0; k < G; ++k) col_upper[col_x(m,k)] = 1.0;
    for (int j = 0; j < J; ++j) for (int k = 0; k < G; ++k) col_upper[col_a(j,k)] = static_cast<double>(Wj[j]);
    for (int m = 0; m < M; ++m) for (int j = 0; j < J; ++j) for (int k = 0; k < G; ++k)
        col_upper[col_q(m,j,k)] = static_cast<double>(Wj[j]);
    col_upper[col_z] = static_cast<double>(W);

    // R1: M, R2: J, R3a/b/c: 3*MJG, R4: M, R5: G
    int num_row = M + J + 3 * MJG + M + G;
    std::vector<double> row_lower(num_row, -1e30);
    std::vector<double> row_upper(num_row,  1e30);

    int row = 0;
    for (int m = 0; m < M; ++m, ++row) { row_lower[row] = 1.0; row_upper[row] = 1.0; }
    for (int j = 0; j < J; ++j, ++row) {
        row_lower[row] = static_cast<double>(Wj[j]);
        row_upper[row] = static_cast<double>(Wj[j]);
    }
    for (int m = 0; m < M; ++m) for (int j = 0; j < J; ++j) for (int k = 0; k < G; ++k, ++row)
        { row_lower[row] = -1e30; row_upper[row] = 0.0; }  // R3a
    for (int m = 0; m < M; ++m) for (int j = 0; j < J; ++j) for (int k = 0; k < G; ++k, ++row)
        { row_lower[row] = -1e30; row_upper[row] = 0.0; }  // R3b
    for (int m = 0; m < M; ++m) for (int j = 0; j < J; ++j) for (int k = 0; k < G; ++k, ++row)
        { row_lower[row] = static_cast<double>(-Wj[j]); row_upper[row] = 1e30; }  // R3c
    for (int m = 0; m < M; ++m, ++row)
        { row_lower[row] = servable[m] ? 0.0 : -1e30; row_upper[row] = 1e30; }  // R4
    // R5: 每组至少含 1 个模型；当 G > M（GInf 场景）时允许空组（放宽为 >= 0）
    double r5_lb = (G > M) ? 0.0 : 1.0;
    for (int k = 0; k < G; ++k, ++row)
        { row_lower[row] = r5_lb; row_upper[row] = 1e30; }  // R5

    std::vector<HighsInt> a_start;
    std::vector<HighsInt> a_index;
    std::vector<double>   a_value;
    a_start.reserve(num_row + 1);

    // R1
    for (int m = 0; m < M; ++m) {
        a_start.push_back(static_cast<HighsInt>(a_index.size()));
        for (int k = 0; k < G; ++k) { a_index.push_back(col_x(m,k)); a_value.push_back(1.0); }
    }
    // R2
    for (int j = 0; j < J; ++j) {
        a_start.push_back(static_cast<HighsInt>(a_index.size()));
        for (int k = 0; k < G; ++k) { a_index.push_back(col_a(j,k)); a_value.push_back(1.0); }
    }
    // R3a: q - Wj*x <= 0
    for (int m = 0; m < M; ++m) for (int j = 0; j < J; ++j) for (int k = 0; k < G; ++k) {
        a_start.push_back(static_cast<HighsInt>(a_index.size()));
        a_index.push_back(col_q(m,j,k)); a_value.push_back(1.0);
        a_index.push_back(col_x(m,k));   a_value.push_back(-static_cast<double>(Wj[j]));
    }
    // R3b: q - a <= 0
    for (int m = 0; m < M; ++m) for (int j = 0; j < J; ++j) for (int k = 0; k < G; ++k) {
        a_start.push_back(static_cast<HighsInt>(a_index.size()));
        a_index.push_back(col_q(m,j,k)); a_value.push_back(1.0);
        a_index.push_back(col_a(j,k));   a_value.push_back(-1.0);
    }
    // R3c: q - a - Wj*x >= -Wj
    for (int m = 0; m < M; ++m) for (int j = 0; j < J; ++j) for (int k = 0; k < G; ++k) {
        a_start.push_back(static_cast<HighsInt>(a_index.size()));
        a_index.push_back(col_q(m,j,k)); a_value.push_back(1.0);
        a_index.push_back(col_a(j,k));   a_value.push_back(-1.0);
        a_index.push_back(col_x(m,k));   a_value.push_back(-static_cast<double>(Wj[j]));
    }
    // R4: Σ q/need - z >= 0
    for (int m = 0; m < M; ++m) {
        a_start.push_back(static_cast<HighsInt>(a_index.size()));
        for (int j = 0; j < J; ++j) {
            if (need[m][j] <= 0.0) continue;
            double coeff = 1.0 / need[m][j];
            for (int k = 0; k < G; ++k) { a_index.push_back(col_q(m,j,k)); a_value.push_back(coeff); }
        }
        a_index.push_back(col_z); a_value.push_back(-1.0);
    }
    // R5: Σ_m x[m][k] >= 1
    for (int k = 0; k < G; ++k) {
        a_start.push_back(static_cast<HighsInt>(a_index.size()));
        for (int m = 0; m < M; ++m) { a_index.push_back(col_x(m,k)); a_value.push_back(1.0); }
    }
    a_start.push_back(static_cast<HighsInt>(a_index.size()));

    void* highs = Highs_create();
    Highs_setBoolOptionValue(highs, "output_flag", 0);

    Highs_passLp(highs,
                 static_cast<HighsInt>(num_col),
                 static_cast<HighsInt>(num_row),
                 static_cast<HighsInt>(a_index.size()),
                 kHighsMatrixFormatRowwise,
                 kHighsObjSenseMinimize,
                 0.0,
                 col_cost.data(), col_lower.data(), col_upper.data(),
                 row_lower.data(), row_upper.data(),
                 a_start.data(), a_index.data(), a_value.data());

    std::vector<HighsInt> integrality(num_col, kHighsVarTypeContinuous);
    for (int m = 0; m < M; ++m) for (int k = 0; k < G; ++k)
        integrality[col_x(m,k)] = kHighsVarTypeInteger;
    for (int j = 0; j < J; ++j) for (int k = 0; k < G; ++k)
        integrality[col_a(j,k)] = kHighsVarTypeInteger;
    for (int m = 0; m < M; ++m) for (int j = 0; j < J; ++j) for (int k = 0; k < G; ++k)
        integrality[col_q(m,j,k)] = kHighsVarTypeInteger;
    Highs_changeColsIntegralityByRange(highs, 0,
                                       static_cast<HighsInt>(num_col - 2),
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

    std::lock_guard<std::mutex> lk(herd_mu_);
    herd_group_.clear();
    worker_group_.clear();

    if (status == kHighsModelStatusOptimal ||
        status == kHighsModelStatusObjectiveBound ||
        status == kHighsModelStatusObjectiveTarget) {
        for (int m = 0; m < M; ++m) {
            int best_k = 0; double best_v = col_val[col_x(m,0)];
            for (int k = 1; k < G; ++k)
                if (col_val[col_x(m,k)] > best_v) { best_v = col_val[col_x(m,k)]; best_k = k; }
            herd_group_[models[m]] = best_k;
        }
        for (int j = 0; j < J; ++j) {
            auto& wids = workers_of_type[j];
            std::sort(wids.begin(), wids.end());
            int offset = 0;
            for (int k = 0; k < G; ++k) {
                int cnt = static_cast<int>(std::round(col_val[col_a(j,k)]));
                cnt = std::max(0, std::min(cnt, static_cast<int>(wids.size()) - offset));
                for (int i = offset; i < offset + cnt; ++i)
                    worker_group_[wids[i]] = k;
                offset += cnt;
            }
            for (int i = offset; i < static_cast<int>(wids.size()); ++i)
                worker_group_[wids[i]] = 0;
        }
    } else {
        for (int m = 0; m < M; ++m) herd_group_[models[m]] = 0;
        for (const auto& w : workers) worker_group_[w.worker_id] = 0;
    }

    herd_solved_.store(true);
    overhead.finish(
        (status == kHighsModelStatusOptimal ||
         status == kHighsModelStatusObjectiveBound ||
         status == kHighsModelStatusObjectiveTarget)
            ? "ok"
            : "fallback");
}

} // namespace controller
} // namespace cocoserve
