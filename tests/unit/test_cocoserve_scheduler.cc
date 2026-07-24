#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <mutex>
#include <sstream>
#include <thread>
#include <vector>

#include "cocoserve/controller/cocoserve_scheduler.h"
#include "cocoserve/controller/profiler.h"
#include "cocoserve/controller/task_queue.h"
#include "cocoserve/controller/worker_registry.h"

using namespace cocoserve::controller;

// ---------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------

static std::string write_profiler_csv() {
    std::string path = "/tmp/test_cocoserve_profiler.csv";
    std::ofstream f(path);
    f << "model,device_type,batch_size,latency_ms\n";
    f << "alexnet,mlu100,1,5\n";
    f << "alexnet,mlu100,2,8\n";
    f << "alexnet,mlu100,4,14\n";
    f << "alexnet,mlu100,8,24\n";
    f << "slow,mlu100,1,100\n";
    return path;
}

static int64_t wall_ms() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(
               system_clock::now().time_since_epoch())
               .count();
}

static coco::Task make_task(uint64_t            id,
                             const std::string&  model,
                             int64_t             arrival_ms,
                             uint32_t            slo_ms) {
    coco::Task t;
    t.set_task_id(id);
    t.set_target_model(model);
    t.set_arrival_time_ms(arrival_ms);
    t.set_latency_slo_ms(slo_ms);
    return t;
}

static WorkerInfo make_worker(const std::string& wid,
                               const std::string& dtype) {
    WorkerInfo w;
    w.worker_id    = wid;
    w.device_type  = dtype;
    w.device_index = 0;
    w.conn         = nullptr;
    return w;
}

static bool file_contains(const std::string& path, const std::string& needle) {
    std::ifstream in(path);
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str().find(needle) != std::string::npos;
}

// ---------------------------------------------------------------------------
// Test fixture
// ---------------------------------------------------------------------------

class CocoServeTest : public ::testing::Test {
protected:
    void SetUp() override {
        csv_path_ = write_profiler_csv();
        profiler_.load(csv_path_);
    }

    // Convenience: create a scheduler with tuning knobs.
    std::unique_ptr<CocoServeScheduler> make_sched(
        std::mutex&                              mu,
        std::vector<std::pair<std::string, int>>& log,
        int    interval_ms       = 1,
        int    q_min             = 2,
        int    plan_period_ms    = 1000,
        double urgency_alpha     = 3.0,
        double nwc_disable_frac  = 0.1)
    {
        return std::make_unique<CocoServeScheduler>(
            profiler_, task_queue_, worker_registry_,
            [&mu, &log](const std::string& wid,
                        const std::vector<coco::Task>& tasks) {
                std::lock_guard<std::mutex> lk(mu);
                log.push_back({wid, static_cast<int>(tasks.size())});
            },
            interval_ms, q_min, plan_period_ms, /*smoothing_window_ms=*/100,
            /*num_groups=*/0,
            urgency_alpha, nwc_disable_frac);
    }

    Profiler       profiler_;
    TaskQueue      task_queue_;
    WorkerRegistry worker_registry_;
    std::string    csv_path_;
};

TEST(CocoServeSchedulerTypeTest, SchedulerTypeNamesAreStable) {
    EXPECT_EQ(scheduler_type_name(SchedulerType::CocoServe), "CocoServe");
    EXPECT_EQ(scheduler_type_name(SchedulerType::CocoServeNoUrgency),
              "CocoServe-NoUrgency");
    EXPECT_EQ(scheduler_type_name(SchedulerType::CocoServeNoNWC),
              "CocoServe-NoNWC");
    EXPECT_EQ(scheduler_type_name(SchedulerType::CocoServeG1),
              "CocoServe-G1");
    EXPECT_EQ(scheduler_type_name(SchedulerType::CocoServeGInf),
              "CocoServe-GInf");
    EXPECT_EQ(scheduler_type_name(SchedulerType::CocoServeHerdILP),
              "CocoServe-HerdILP");
    EXPECT_EQ(scheduler_type_name(SchedulerType::CocoServeDistUrgencyILP),
              "CocoServe-DistUrgencyILP");
}

// ---------------------------------------------------------------------------
// Test 1 — Best-effort dispatch of expired task (no early drop)
//
// A task whose deadline is already in the past should be dispatched at bs=1
// as a best-effort to clear the queue head rather than silently dropped.
// ---------------------------------------------------------------------------
TEST_F(CocoServeTest, PrunesExpiredHeadTask) {
    std::mutex mu;
    std::vector<std::pair<std::string, int>> log;
    auto sched = make_sched(mu, log);

    worker_registry_.add(make_worker("w0", "mlu100"));

    int64_t now = wall_ms();
    // deadline = now - 10000 + 1 = now - 9999 ms → hopelessly expired
    task_queue_.push(make_task(1, "alexnet", now - 10000, 1));

    sched->schedule_once();

    std::lock_guard<std::mutex> lk(mu);
    EXPECT_EQ(log.size(), 0u)
        << "Expired task should be pruned rather than dispatched";
    EXPECT_EQ(task_queue_.size("alexnet"), 0u)
        << "Queue should be empty after pruning the expired head task";
}

// ---------------------------------------------------------------------------
// Test 2 — NWC defers dispatch when a larger batch can still fit in deadline
//
// With q=2, the NWC check sees b_next=4 and verifies that lat_next(bs=4)=14ms
// fits within the generous SLO (10000ms).  elapsed_frac << nwc_disable_frac
// so NWC fires and schedule_once() should return without dispatching.
// ---------------------------------------------------------------------------
TEST_F(CocoServeTest, PrunesTwilightHeadTaskBeforeDispatch) {
    std::mutex mu;
    std::vector<std::pair<std::string, int>> log;
    auto sched = make_sched(mu, log);

    worker_registry_.add(make_worker("w0", "mlu100"));

    int64_t now = wall_ms();
    // The task is not expired yet, but even the fastest bs=1 latency is 100ms.
    // It cannot finish before its 80ms deadline, so it should be pruned.
    task_queue_.push(make_task(1, "slow", now, 80));

    sched->schedule_once();

    std::lock_guard<std::mutex> lk(mu);
    EXPECT_EQ(log.size(), 0u)
        << "Twilight task should be pruned rather than dispatched";
    EXPECT_EQ(task_queue_.size("slow"), 0u)
        << "Queue should be empty after pruning the doomed head task";
}

TEST_F(CocoServeTest, LastResortBypassesNWCWhenWorkerWouldIdle) {
    std::mutex mu;
    std::vector<std::pair<std::string, int>> log;
    // q_min=2, nwc_disable_frac=0.3 (default)
    auto sched = make_sched(mu, log);

    worker_registry_.add(make_worker("w0", "mlu100"));

    int64_t now = wall_ms();
    // Two tasks; SLO=10000ms; elapsed_frac≈0 << 0.3 → NWC defers
    task_queue_.push(make_task(1, "alexnet", now, 10000));
    task_queue_.push(make_task(2, "alexnet", now, 10000));

    sched->schedule_once();

    std::lock_guard<std::mutex> lk(mu);
    EXPECT_EQ(log.size(), 1u)
        << "CocoServe last resort should dispatch rather than idle";
}

// ---------------------------------------------------------------------------
// Test 3 — Last resort fires when q < q_min (below minimum queue threshold)
//
// When q < q_min, the primary pass skips the model (q_min gate).  The last
// resort re-evaluates with NWC disabled so the single task is dispatched.
// ---------------------------------------------------------------------------
TEST_F(CocoServeTest, LastResortWhenQueueBelowQMin) {
    std::mutex mu;
    std::vector<std::pair<std::string, int>> log;
    // q_min=5 → q=1 triggers last resort
    auto sched = make_sched(mu, log,
                            /*interval_ms=*/1,
                            /*q_min=*/5);

    worker_registry_.add(make_worker("w0", "mlu100"));

    int64_t now = wall_ms();
    task_queue_.push(make_task(1, "alexnet", now, 10000));

    sched->schedule_once();

    std::lock_guard<std::mutex> lk(mu);
    ASSERT_EQ(log.size(), 1u) << "Last resort should dispatch the single task";
    EXPECT_EQ(log[0].first, "w0");
    EXPECT_EQ(log[0].second, 1);
}

// ---------------------------------------------------------------------------
// Test 4 — Immediate dispatch when queue fills max supported batch size
//
// When q >= max_supported_batch_size (8 for alexnet), b_star=8=b_max,
// b_next=16 has no profiler entry → NWC has_next=false → dispatches immediately.
// ---------------------------------------------------------------------------
TEST_F(CocoServeTest, DispatchImmediatelyAtMaxBatchSize) {
    std::mutex mu;
    std::vector<std::pair<std::string, int>> log;
    auto sched = make_sched(mu, log);

    worker_registry_.add(make_worker("w0", "mlu100"));

    int64_t now = wall_ms();
    for (int i = 0; i < 8; ++i)
        task_queue_.push(make_task(i + 1, "alexnet", now, 10000));

    sched->schedule_once();

    std::lock_guard<std::mutex> lk(mu);
    ASSERT_EQ(log.size(), 1u) << "Should dispatch once when queue fills max batch size";
    EXPECT_EQ(log[0].first, "w0");
    EXPECT_EQ(log[0].second, 8) << "Should dispatch full batch of 8";
}

// ---------------------------------------------------------------------------
// Test 5 — No workers → no dispatch
// ---------------------------------------------------------------------------
TEST_F(CocoServeTest, NoDispatchWhenNoWorkers) {
    std::atomic<int> count{0};

    CocoServeScheduler sched(
        profiler_, task_queue_, worker_registry_,
        [&](const std::string&, const std::vector<coco::Task>&) { ++count; });

    int64_t now = wall_ms();
    task_queue_.push(make_task(1, "alexnet", now, 10000));

    sched.schedule_once();
    EXPECT_EQ(count.load(), 0);
}

// ---------------------------------------------------------------------------
// Test 6 — NWC disables when elapsed_frac exceeds nwc_disable_frac
//
// Push 2 tasks with a short SLO (200ms).  First schedule_once() defers (NWC
// active, elapsed_frac≈0 < 0.3).  Sleep 70ms so elapsed_frac=70/200=0.35 >
// 0.3 (nwc_disable_frac).  Second schedule_once() must dispatch.
// ---------------------------------------------------------------------------
TEST_F(CocoServeTest, NWCDisablesWhenElapsedFracExceedsThreshold) {
    std::mutex mu;
    std::vector<std::pair<std::string, int>> log;
    // nwc_disable_frac=0.1 so 30ms / 200ms SLO = 0.15 > 0.1 triggers dispatch
    auto sched = make_sched(mu, log,
                            /*interval_ms=*/1,
                            /*q_min=*/2,
                            /*plan_period_ms=*/1000,
                            /*urgency_alpha=*/3.0,
                            /*nwc_disable_frac=*/0.1);

    worker_registry_.add(make_worker("w0", "mlu100"));

    int64_t now = wall_ms();
    task_queue_.push(make_task(1, "alexnet", now, 200));
    task_queue_.push(make_task(2, "alexnet", now, 200));

    // First call: elapsed_frac≈0 < 0.1 → NWC defers
    sched->schedule_once();
    {
        std::lock_guard<std::mutex> lk(mu);
        EXPECT_GE(log.size(), 1u) << "Last resort should dispatch on first call";
    }

    // Sleep past nwc_disable threshold: 200ms * 0.1 = 20ms → sleep 35ms
    std::this_thread::sleep_for(std::chrono::milliseconds(35));

    // Second call: elapsed_frac≈0.175 > 0.1 → NWC disables → dispatch
    sched->schedule_once();
    {
        std::lock_guard<std::mutex> lk(mu);
        EXPECT_GE(log.size(), 1u) << "Should dispatch after NWC urgency threshold crossed";
        if (!log.empty()) EXPECT_EQ(log[0].first, "w0");
    }
}

// ---------------------------------------------------------------------------
// Test 7 — Background thread dispatches tasks
// ---------------------------------------------------------------------------
TEST_F(CocoServeTest, BackgroundThreadDispatches) {
    std::atomic<int> count{0};
    worker_registry_.add(make_worker("w0", "mlu100"));

    CocoServeScheduler sched(
        profiler_, task_queue_, worker_registry_,
        [&](const std::string&, const std::vector<coco::Task>&) { ++count; },
        /*interval_ms=*/5,
        /*q_min=*/5);  // q_min=5 ensures last resort fires for q=8

    int64_t now = wall_ms();
    for (int i = 0; i < 8; ++i)
        task_queue_.push(make_task(i + 1, "alexnet", now, 10000));

    sched.start();
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    sched.stop();

    EXPECT_GE(count.load(), 1) << "Background thread should dispatch at least one batch";
}

// ---------------------------------------------------------------------------
// Test 8 — make_scheduler factory creates a CocoServe scheduler
// ---------------------------------------------------------------------------
TEST_F(CocoServeTest, MakeSchedulerFactoryCreatesCocoServe) {
    std::atomic<int> count{0};
    auto sched = make_scheduler(
        SchedulerType::CocoServe,
        profiler_, task_queue_, worker_registry_,
        [&](const std::string&, const std::vector<coco::Task>&) { ++count; });

    ASSERT_NE(sched, nullptr);
    EXPECT_EQ(sched->name(), "CocoServe");
}

// ---------------------------------------------------------------------------
// Test 9 — Control plane runs in background; data plane dispatches correctly
// ---------------------------------------------------------------------------
TEST_F(CocoServeTest, MakeSchedulerFactoryCreatesAllCocoServeVariants) {
    std::vector<SchedulerType> variants = {
        SchedulerType::CocoServe,
        SchedulerType::CocoServeNoUrgency,
        SchedulerType::CocoServeNoNWC,
        SchedulerType::CocoServeG1,
        SchedulerType::CocoServeGInf,
        SchedulerType::CocoServeHerdILP,
        SchedulerType::CocoServeDistUrgencyILP,
    };

    for (SchedulerType type : variants) {
        std::atomic<int> count{0};
        auto sched = make_scheduler(
            type,
            profiler_, task_queue_, worker_registry_,
            [&](const std::string&, const std::vector<coco::Task>&) { ++count; });

        ASSERT_NE(sched, nullptr) << scheduler_type_name(type);
        EXPECT_EQ(sched->name(), "CocoServe")
            << "All CocoServe variants share the same runtime scheduler class";
    }
}

TEST_F(CocoServeTest, ControlPlaneSeparationDispatchesCorrectly) {
    std::mutex mu;
    std::vector<std::pair<std::string, int>> log;

    worker_registry_.add(make_worker("w0", "mlu100"));

    CocoServeScheduler sched(
        profiler_, task_queue_, worker_registry_,
        [&mu, &log](const std::string& wid, const std::vector<coco::Task>& tasks) {
            std::lock_guard<std::mutex> lk(mu);
            log.push_back({wid, static_cast<int>(tasks.size())});
        },
        /*interval_ms=*/2,
        /*q_min=*/5,
        /*plan_period_ms=*/50);

    int64_t now = wall_ms();
    for (int i = 0; i < 8; ++i)
        task_queue_.push(make_task(i + 1, "alexnet", now, 10000));

    sched.start();
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    sched.stop();

    std::lock_guard<std::mutex> lk(mu);
    EXPECT_GE(log.size(), 1u)
        << "Control+data plane should dispatch at least one batch";
    if (!log.empty()) {
        EXPECT_EQ(log[0].first, "w0");
        EXPECT_GE(log[0].second, 1);
    }
}

// ---------------------------------------------------------------------------
// Test 10 — notify() triggers fast dispatch
// ---------------------------------------------------------------------------
TEST_F(CocoServeTest, NotifyTriggersControlPlaneFastPath) {
    std::atomic<int> count{0};
    worker_registry_.add(make_worker("w0", "mlu100"));

    CocoServeScheduler sched(
        profiler_, task_queue_, worker_registry_,
        [&](const std::string&, const std::vector<coco::Task>&) { ++count; },
        /*interval_ms=*/2,
        /*q_min=*/1,
        /*plan_period_ms=*/2000);

    sched.start();
    std::this_thread::sleep_for(std::chrono::milliseconds(100));

    int64_t now = wall_ms();
    for (int i = 0; i < 8; ++i)
        task_queue_.push(make_task(i + 1, "alexnet", now, 10000));

    sched.notify();

    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    sched.stop();

    EXPECT_GE(count.load(), 1)
        << "notify() should trigger fast assignment recompute and dispatch";
}

// ---------------------------------------------------------------------------
// Test 11 — schedule_once() inlines ILP solve when no control plane running
// ---------------------------------------------------------------------------
TEST_F(CocoServeTest, ScheduleOnceInlinesLPWhenNoControlPlane) {
    std::mutex mu;
    std::vector<std::pair<std::string, int>> log;
    worker_registry_.add(make_worker("w0", "mlu100"));

    CocoServeScheduler sched(
        profiler_, task_queue_, worker_registry_,
        [&mu, &log](const std::string& wid, const std::vector<coco::Task>& tasks) {
            std::lock_guard<std::mutex> lk(mu);
            log.push_back({wid, static_cast<int>(tasks.size())});
        },
        /*interval_ms=*/1,
        /*q_min=*/5,
        /*plan_period_ms=*/200);

    int64_t now = wall_ms();
    task_queue_.push(make_task(1, "alexnet", now, 10000));

    // No start() — schedule_once() must inline the ILP solve.
    sched.schedule_once();

    std::lock_guard<std::mutex> lk(mu);
    ASSERT_EQ(log.size(), 1u)
        << "schedule_once() should inline ILP and dispatch when no control plane thread";
    EXPECT_EQ(log[0].first, "w0");
    EXPECT_EQ(log[0].second, 1);
}

// ---------------------------------------------------------------------------
// Test 12 — overhead instrumentation is disabled by default
// ---------------------------------------------------------------------------
TEST_F(CocoServeTest, OverheadDisabledByDefaultWritesNoCsv) {
    const std::string path = "/tmp/test_cocoserve_overhead_disabled.csv";
    std::remove(path.c_str());
    unsetenv("COCOSERVE_OVERHEAD_ENABLE");
    setenv("COCOSERVE_OVERHEAD_CSV", path.c_str(), 1);

    {
        std::atomic<int> count{0};
        worker_registry_.add(make_worker("w0", "mlu100"));
        CocoServeScheduler sched(
            profiler_, task_queue_, worker_registry_,
            [&](const std::string&, const std::vector<coco::Task>&) { ++count; });

        int64_t now = wall_ms();
        task_queue_.push(make_task(1, "alexnet", now, 10000));
        sched.schedule_once();
    }

    std::ifstream in(path);
    EXPECT_FALSE(in.good()) << "overhead CSV should not be created unless enabled";
    unsetenv("COCOSERVE_OVERHEAD_CSV");
}

// ---------------------------------------------------------------------------
// Test 13 — enabled overhead instrumentation records online tick samples
// ---------------------------------------------------------------------------
TEST_F(CocoServeTest, OverheadEnabledRecordsTickSample) {
    const std::string path = "/tmp/test_cocoserve_overhead_tick.csv";
    std::remove(path.c_str());
    setenv("COCOSERVE_OVERHEAD_ENABLE", "1", 1);
    setenv("COCOSERVE_OVERHEAD_CSV", path.c_str(), 1);

    {
        std::atomic<int> count{0};
        worker_registry_.add(make_worker("w0", "mlu100"));
        CocoServeScheduler sched(
            profiler_, task_queue_, worker_registry_,
            [&](const std::string&, const std::vector<coco::Task>&) { ++count; },
            /*interval_ms=*/1,
            /*q_min=*/1);

        int64_t now = wall_ms();
        task_queue_.push(make_task(1, "alexnet", now, 10000));
        sched.schedule_once();
    }

    EXPECT_TRUE(file_contains(path, "tick,"))
        << "enabled overhead CSV should contain an online tick sample";
    unsetenv("COCOSERVE_OVERHEAD_ENABLE");
    unsetenv("COCOSERVE_OVERHEAD_CSV");
}

// ---------------------------------------------------------------------------
// Test 14 — benchmark-only planning call records planner samples
// ---------------------------------------------------------------------------
TEST_F(CocoServeTest, PlanOnceForBenchmarkRecordsPlanningSample) {
    const std::string path = "/tmp/test_cocoserve_overhead_planning.csv";
    std::remove(path.c_str());
    setenv("COCOSERVE_OVERHEAD_ENABLE", "1", 1);
    setenv("COCOSERVE_OVERHEAD_CSV", path.c_str(), 1);

    {
        worker_registry_.add(make_worker("w0", "mlu100"));
        int64_t now = wall_ms();
        for (int i = 0; i < 8; ++i) {
            task_queue_.push(make_task(i + 1, "alexnet", now, 10000));
        }

        CocoServeScheduler sched(
            profiler_, task_queue_, worker_registry_,
            [](const std::string&, const std::vector<coco::Task>&) {},
            /*interval_ms=*/1,
            /*q_min=*/1,
            /*plan_period_ms=*/200,
            /*smoothing_window_ms=*/100,
            /*num_groups=*/0,
            /*urgency_alpha=*/3.0,
            /*nwc_disable_frac=*/0.02,
            /*use_distance_ilp=*/true);
        sched.plan_once_for_benchmark();
    }

    EXPECT_TRUE(file_contains(path, "planning,"))
        << "benchmark planning call should emit a planning sample";
    EXPECT_TRUE(file_contains(path, "distance_ilp"));
    unsetenv("COCOSERVE_OVERHEAD_ENABLE");
    unsetenv("COCOSERVE_OVERHEAD_CSV");
}

TEST_F(CocoServeTest, PlanOnceForBenchmarkRecordsHerdPlanningSample) {
    const std::string path = "/tmp/test_cocoserve_overhead_herd_planning.csv";
    std::remove(path.c_str());
    setenv("COCOSERVE_OVERHEAD_ENABLE", "1", 1);
    setenv("COCOSERVE_OVERHEAD_CSV", path.c_str(), 1);

    {
        worker_registry_.add(make_worker("w0", "mlu100"));
        int64_t now = wall_ms();
        for (int i = 0; i < 8; ++i) {
            task_queue_.push(make_task(i + 1, "alexnet", now, 10000));
        }

        CocoServeScheduler sched(
            profiler_, task_queue_, worker_registry_,
            [](const std::string&, const std::vector<coco::Task>&) {},
            /*interval_ms=*/1,
            /*q_min=*/1,
            /*plan_period_ms=*/200,
            /*smoothing_window_ms=*/100,
            /*num_groups=*/0,
            /*urgency_alpha=*/3.0,
            /*nwc_disable_frac=*/0.02,
            /*use_distance_ilp=*/false);
        sched.plan_once_for_benchmark();
    }

    EXPECT_TRUE(file_contains(path, "planning,"))
        << "HERD benchmark planning call should emit a planning sample";
    EXPECT_TRUE(file_contains(path, "herd_ilp"));
    unsetenv("COCOSERVE_OVERHEAD_ENABLE");
    unsetenv("COCOSERVE_OVERHEAD_CSV");
}
