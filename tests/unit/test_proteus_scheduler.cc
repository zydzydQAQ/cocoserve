#include <gtest/gtest.h>
#include <fstream>
#include <chrono>
#include <atomic>
#include <mutex>
#include <vector>

#include "cocoserve/controller/profiler.h"
#include "cocoserve/controller/task_queue.h"
#include "cocoserve/controller/worker_registry.h"
#include "cocoserve/controller/proteus_scheduler.h"

using namespace cocoserve::controller;

static std::string write_profiler_csv() {
    std::string path = "/tmp/test_proteus_profiler.csv";
    std::ofstream f(path);
    f << "model,device_type,batch_size,latency_ms\n";
    // bs=1,2,4,8 — latency increases sub-linearly (batch efficiency)
    for (int bs : {1, 2, 4, 8}) {
        f << "alexnet,mlu100," << bs << "," << (5.0 * bs * 0.6) << "\n";
        f << "vgg16,mlu100,"   << bs << "," << (20.0 * bs * 0.6) << "\n";
    }
    return path;
}

static coco::Task make_task(uint64_t id, const std::string& model,
                             int64_t arrival_ms, uint32_t slo_ms) {
    coco::Task t;
    t.set_task_id(id);
    t.set_target_model(model);
    t.set_arrival_time_ms(arrival_ms);
    t.set_latency_slo_ms(slo_ms);
    return t;
}

static WorkerInfo make_worker(const std::string& wid, const std::string& dtype) {
    WorkerInfo w;
    w.worker_id   = wid;
    w.device_type = dtype;
    w.device_index = 0;
    w.conn = nullptr;
    return w;
}

class ProteusTest : public ::testing::Test {
protected:
    void SetUp() override {
        csv_path_ = write_profiler_csv();
        profiler_.load(csv_path_);
    }

    Profiler        profiler_;
    TaskQueue       task_queue_;
    WorkerRegistry  worker_registry_;
    std::string     csv_path_;
};

// A task with a very generous SLO should be dispatched (enough time elapsed).
// schedule_once() bootstraps LP inline when LP thread is not started.
TEST_F(ProteusTest, DispatchesSingleTask) {
    std::mutex mu;
    std::vector<std::pair<std::string, int>> dispatched;

    ProteusScheduler sched(profiler_, task_queue_, worker_registry_,
        [&](const std::string& wid, const std::vector<coco::Task>& tasks) {
            std::lock_guard<std::mutex> lk(mu);
            dispatched.push_back({wid, static_cast<int>(tasks.size())});
        },
        /*interval_ms=*/1, /*lp_period_ms=*/200);

    worker_registry_.add(make_worker("w0", "mlu100"));

    int64_t now = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    // Arrived 200ms ago: urgent (200*4=800 >= SLO=250) and not expired (50ms remaining).
    task_queue_.push(make_task(1, "alexnet", now - 200, 250));

    sched.schedule_once();

    std::lock_guard<std::mutex> lk(mu);
    ASSERT_EQ(dispatched.size(), 1u);
    EXPECT_EQ(dispatched[0].first, "w0");
    EXPECT_GE(dispatched[0].second, 1);
}

// Non-work-conserving: a fresh task should NOT be dispatched when the arrival
// rate predicts that enough tasks will arrive to fill b_opt before the deadline.
// With q=1, b_opt=8 (largest pow2 in test profiler), SLO=10000ms, and a cold-
// start EMA of ~1 req/ms, the scheduler expects 7 more tasks in ~9976ms → wait.
TEST_F(ProteusTest, NonWorkConservingWaitsForLargerBatch) {
    std::atomic<int> count{0};

    ProteusScheduler sched(profiler_, task_queue_, worker_registry_,
        [&](const std::string&, const std::vector<coco::Task>&) { ++count; },
        /*interval_ms=*/1, /*lp_period_ms=*/200);

    worker_registry_.add(make_worker("w0", "mlu100"));

    int64_t now = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    // Fresh task (just arrived) with a huge SLO.
    // Cold-start EMA ≈ 1 req/ms → expected arrivals in 9976ms window ≫ still_needed=7
    // → scheduler should wait for b_opt=8.
    task_queue_.push(make_task(1, "alexnet", now, 10000));

    sched.schedule_once();

    EXPECT_EQ(count.load(), 0) << "Proteus should wait for b_opt (non-work-conserving)";
}

// No workers → no dispatch.
TEST_F(ProteusTest, NoDispatchWhenNoWorkers) {
    std::atomic<int> count{0};

    ProteusScheduler sched(profiler_, task_queue_, worker_registry_,
        [&](const std::string&, const std::vector<coco::Task>&) { ++count; },
        /*interval_ms=*/1, /*lp_period_ms=*/200);

    int64_t now = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    task_queue_.push(make_task(1, "alexnet", now - 10000, 5000));

    sched.schedule_once();
    EXPECT_EQ(count.load(), 0);
}

// With q=4 tasks and deadline critical, should dispatch a batch.
TEST_F(ProteusTest, DispatchesMaxBatchWhenDeadlineForced) {
    std::mutex mu;
    std::vector<int> batch_sizes;

    ProteusScheduler sched(profiler_, task_queue_, worker_registry_,
        [&](const std::string&, const std::vector<coco::Task>& tasks) {
            std::lock_guard<std::mutex> lk(mu);
            batch_sizes.push_back(static_cast<int>(tasks.size()));
        },
        /*interval_ms=*/1, /*lp_period_ms=*/200);

    worker_registry_.add(make_worker("w0", "mlu100"));

    // Push 4 tasks: arrived 200ms ago with SLO=250ms -> urgent (200*4>=250),
    // not expired (50ms remaining), deadline critical.
    int64_t old_time = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count() - 200;
    for (int i = 0; i < 4; ++i)
        task_queue_.push(make_task(i + 1, "alexnet", old_time, 250));

    sched.schedule_once();

    std::lock_guard<std::mutex> lk(mu);
    ASSERT_FALSE(batch_sizes.empty());
    EXPECT_GE(batch_sizes[0], 1);
}

// Fix 1 regression: when arrival rate is too low to fill b_opt within the
// remaining wait window, Proteus should dispatch immediately with the current
// batch (b) rather than idling workers and burning SLO budget.
//
// Setup: 1 task arrived 200ms ago with SLO=500ms.
//   λ = 1 task / 200ms = 0.005 req/ms  (cold-start EMA)
//   b = 1 (q=1),  b_opt = 8 (largest pow2 in profiler)
//   lat_opt = 24ms  →  t_max_wait_opt = arrival+500−24 = now+276ms
//   still_needed = 7
//   expected = 0.005 × 276 ≈ 1.38  <  7  →  dispatch immediately
TEST_F(ProteusTest, LowArrivalRateDispatchesImmediately) {
    std::atomic<int> count{0};

    ProteusScheduler sched(profiler_, task_queue_, worker_registry_,
        [&](const std::string&, const std::vector<coco::Task>&) { ++count; },
        /*interval_ms=*/1, /*lp_period_ms=*/200);

    worker_registry_.add(make_worker("w0", "mlu100"));

    int64_t now = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    // Arrived 200ms ago: low implied arrival rate (0.005 req/ms), not yet urgent
    // (waited_ms=200 < SLO/2=250ms).
    task_queue_.push(make_task(1, "alexnet", now - 200, 500));

    sched.schedule_once();

    EXPECT_GE(count.load(), 1)
        << "Low arrival rate: cannot expect b_opt tasks in remaining window, "
           "should dispatch immediately with current b";
}

// Fix 1 regression: when arrival rate IS high enough to fill b_opt in time,
// Proteus should still wait (non-work-conserving) for the optimal batch.
//
// Setup: 7 tasks arrived 5ms ago with SLO=500ms.
//   count_recent (200ms window) = 7  →  λ = 7/200 = 0.035 req/ms
//   b = 4 (largest pow2 ≤ 7),  b_opt = 8
//   lat_opt = 24ms  →  t_max_wait_opt ≈ now+471ms
//   still_needed = 8−7 = 1
//   expected = 0.035 × 471 ≈ 16.5  ≫  1  →  wait for b_opt
//
// The head-age gate does NOT fire: head_age=5ms < fresh_window=max(50,100)=100ms.
TEST_F(ProteusTest, HighArrivalRateWaitsForOptimalBatch) {
    std::atomic<int> count{0};

    ProteusScheduler sched(profiler_, task_queue_, worker_registry_,
        [&](const std::string&, const std::vector<coco::Task>&) { ++count; },
        /*interval_ms=*/1, /*lp_period_ms=*/200);

    worker_registry_.add(make_worker("w0", "mlu100"));

    int64_t now = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    // Push 7 tasks (< b_opt=8) arrived 5ms ago: high sliding-window arrival rate
    // (7 tasks in 200ms window = 0.035 req/ms), not yet urgent (head_age=5ms).
    for (int i = 0; i < 7; ++i)
        task_queue_.push(make_task(10 + i, "alexnet", now - 5, 500));

    sched.schedule_once();

    EXPECT_EQ(count.load(), 0)
        << "High arrival rate: expect b_opt tasks in remaining window, "
           "should wait (non-work-conserving)";
}

// Bug A fix: when q > b_opt, dispatch batch must be capped at b_opt rather
// than b (the largest power-of-2 ≤ q).  Uses a profiler where alexnet has
// b_opt=8 (0.533 req/ms) and the profiler maximum is 16 (0.262 req/ms —
// super-linear, lower throughput).  With q=16 the old code dispatches b=16;
// the fixed code dispatches dispatch_bs = min(b, b_opt) = 8.
TEST(ProteusTestBugA, LargeQueueDispatchesAtBopt) {
    const std::string path = "/tmp/test_proteus_profiler_bopt_lt_maxbs.csv";
    {
        std::ofstream f(path);
        f << "model,device_type,batch_size,latency_ms\n";
        // bs 1–8: linear latency → constant rate 0.533 req/ms
        for (int bs : {1, 2, 4, 8})
            f << "alexnet,mlu100," << bs << "," << (bs * 1.875) << "\n";
        // bs=16: super-linear → rate drops to 0.262 req/ms (b_opt = 8, not 16)
        f << "alexnet,mlu100,16,61.0\n";
    }

    Profiler        profiler;
    TaskQueue       task_queue;
    WorkerRegistry  worker_registry;
    profiler.load(path);

    std::mutex       mu;
    std::vector<int> batch_sizes;
    ProteusScheduler sched(profiler, task_queue, worker_registry,
        [&](const std::string&, const std::vector<coco::Task>& tasks) {
            std::lock_guard<std::mutex> lk(mu);
            batch_sizes.push_back(static_cast<int>(tasks.size()));
        },
        /*interval_ms=*/1, /*lp_period_ms=*/200);

    worker_registry.add(make_worker("w0", "mlu100"));

    // 16 tasks arrived 200ms ago with SLO=250ms: urgent (200*4=800>=250), not
    // expired (50ms remaining). b=16 (largest pow2 <= 16), b_opt=8.
    // dispatch_bs must be min(b, b_opt) = 8, not b=16.
    int64_t old_time = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count() - 200;
    for (int i = 0; i < 16; ++i)
        task_queue.push(make_task(300 + i, "alexnet", old_time, 250));

    sched.schedule_once();

    std::lock_guard<std::mutex> lk(mu);
    ASSERT_FALSE(batch_sizes.empty())
        << "Scheduler should dispatch when tasks are urgent";
    EXPECT_EQ(batch_sizes[0], 8)
        << "Bug A fix: large-queue dispatch must be capped at b_opt=8, not b=16";
}

// Bug B part 1 fix (head-age gate): under MMPP burst/quiet cycles the EMA
// retains the burst arrival rate during the subsequent quiet phase.  A stale
// high EMA would cause the scheduler to wait indefinitely for more tasks that
// will never arrive.  The head-age gate detects this: if the head task is
// older than max(50ms, SLO/5) the EMA is from a past burst and lambda is
// forced to 0 so the task dispatches immediately.
//
// Setup:
//   Step 1 — burst: push 8 fresh alexnet tasks.  b=b_opt=8 → dispatched.
//             EMA seeds to ≈4 req/ms (0.5 × 8 req/ms + 0.5 × 0).
//   Step 2 — quiet: push 1 task arrived 120ms ago (SLO=250ms).
//             head_age=120ms > fresh_window=max(50,250/5)=50ms.
//             Without gate: λ=4, remaining≈106ms → 4×106=424 ≫ 7 → WAIT.
//             With gate:    lambda forced to 0 → dispatch immediately.
TEST_F(ProteusTest, HeadAgeGateDispatchesWithStaleEma) {
    std::atomic<int> count{0};
    ProteusScheduler sched(profiler_, task_queue_, worker_registry_,
        [&](const std::string&, const std::vector<coco::Task>&) { ++count; },
        /*interval_ms=*/1, /*lp_period_ms=*/200);

    worker_registry_.add(make_worker("w0", "mlu100"));

    int64_t now = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();

    // Step 1: burst — 8 very fresh tasks (b=8=b_opt in test profiler).
    // b=b_opt → wait block skipped; all 8 dispatched immediately.
    // EMA seeded: current_lambda ≈ 8/5 = 1.6 req/ms → EMA = 0.5×1.6 = 0.8 req/ms.
    for (int i = 0; i < 8; ++i)
        task_queue_.push(make_task(400 + i, "alexnet", now - 5, 500));
    sched.schedule_once();
    count.store(0);

    // w0's estimated_free_time was set to now + lat(bs=8) = now + 24ms.
    // Sleep past that so w0 is available for step 2's dispatch.
    std::this_thread::sleep_for(std::chrono::milliseconds(30));

    // Step 2: quiet phase — 1 old task (re-sample current time after sleep).
    int64_t now2 = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    // head_age = 150ms (120ms relative to now + ~30ms sleep) > fresh_window =
    // max(50, 500/5=100) = 100ms.  Stale EMA ≈ 0.4 req/ms (was 0.8 from burst).
    // Without gate: 0.4 × (356−30) ≈ 130 ≫ 7 → WAIT.
    // With gate:    head_age > fresh_window → skip lambda check → dispatch.
    task_queue_.push(make_task(500, "alexnet", now2 - 120, 500));
    sched.schedule_once();

    EXPECT_GE(count.load(), 1)
        << "Head-age gate must override stale EMA and dispatch immediately "
           "when head task is older than max(50ms, SLO/5)";
}

// LP and AB threads run in parallel; LP populates assignment, AB dispatches.
TEST_F(ProteusTest, RunsInBackground) {
    std::atomic<int> count{0};
    worker_registry_.add(make_worker("w0", "mlu100"));

    ProteusScheduler sched(profiler_, task_queue_, worker_registry_,
        [&](const std::string&, const std::vector<coco::Task>&) { ++count; },
        /*interval_ms=*/5, /*lp_period_ms=*/20);

    int64_t now = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    // Arrived 1100ms ago, SLO=5000ms: head-age(1100) > max(50,SLO/5=1000)=1000 ->
    // stale-EMA gate fires -> skips NWC wait -> dispatched once LP assigns worker.
    task_queue_.push(make_task(1, "alexnet", now - 1100, 5000));

    sched.start();
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    sched.stop();

    EXPECT_GE(count.load(), 1);
}
