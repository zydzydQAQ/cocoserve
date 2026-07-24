#include <gtest/gtest.h>
#include <fstream>
#include <chrono>
#include <atomic>
#include <mutex>
#include <vector>

#include "cocoserve/controller/profiler.h"
#include "cocoserve/controller/task_queue.h"
#include "cocoserve/controller/worker_registry.h"
#include "cocoserve/controller/shepherd_scheduler.h"

using namespace cocoserve::controller;

static std::string write_profiler_csv() {
    std::string path = "/tmp/test_shepherd_profiler.csv";
    std::ofstream f(path);
    f << "model,device_type,batch_size,latency_ms\n";
    // alexnet: fast — batch latency = 3 * bs ms
    // vgg16:   slow — batch latency = 20 * bs ms
    for (int bs : {1, 2, 4, 8}) {
        f << "alexnet,mlu100," << bs << "," << (3.0 * bs) << "\n";
        f << "vgg16,mlu100,"   << bs << "," << (20.0 * bs) << "\n";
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
    w.worker_id    = wid;
    w.device_type  = dtype;
    w.device_index = 0;
    w.conn         = nullptr;
    return w;
}

class ShepherdTest : public ::testing::Test {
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

// Basic dispatch: a single task on an idle worker must be dispatched.
TEST_F(ShepherdTest, DispatchesSingleTask) {
    std::mutex mu;
    std::vector<std::pair<std::string, int>> dispatched;

    ShepherdScheduler sched(profiler_, task_queue_, worker_registry_,
        [&](const std::string& wid, const std::vector<coco::Task>& tasks) {
            std::lock_guard<std::mutex> lk(mu);
            dispatched.push_back({wid, static_cast<int>(tasks.size())});
        });

    worker_registry_.add(make_worker("w0", "mlu100"));

    int64_t now = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    task_queue_.push(make_task(1, "alexnet", now - 1000, 5000));

    sched.schedule_once();

    std::lock_guard<std::mutex> lk(mu);
    ASSERT_EQ(dispatched.size(), 1u);
    EXPECT_EQ(dispatched[0].first, "w0");
    EXPECT_GE(dispatched[0].second, 1);
}

// FLEX prefers the model with the largest feasible batch, not the earliest deadline.
// alexnet queue: 4 tasks  → b* = 4
// vgg16 queue:   1 task   → b* = 1
// FLEX should pick alexnet (b*=4 > b*=1).
TEST_F(ShepherdTest, PrefersLargerBatch) {
    std::mutex mu;
    std::vector<std::string> dispatched_models;

    ShepherdScheduler sched(profiler_, task_queue_, worker_registry_,
        [&](const std::string&, const std::vector<coco::Task>& tasks) {
            std::lock_guard<std::mutex> lk(mu);
            if (!tasks.empty()) dispatched_models.push_back(tasks[0].target_model());
        });

    worker_registry_.add(make_worker("w0", "mlu100"));

    int64_t now = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();

    // vgg16: 1 task, earlier (tighter) deadline — but only b*=1 feasible.
    task_queue_.push(make_task(10, "vgg16", now - 100, 5000));

    // alexnet: 4 tasks, later (looser) deadline — b*=4 feasible.
    for (int i = 0; i < 4; ++i)
        task_queue_.push(make_task(i + 1, "alexnet", now - 50, 5000));

    sched.schedule_once();

    std::lock_guard<std::mutex> lk(mu);
    ASSERT_FALSE(dispatched_models.empty());
    EXPECT_EQ(dispatched_models[0], "alexnet")
        << "FLEX should prefer alexnet (b*=4) over vgg16 (b*=1)";
}

// No workers → no dispatch.
TEST_F(ShepherdTest, NoDispatchWhenNoWorkers) {
    std::atomic<int> count{0};

    ShepherdScheduler sched(profiler_, task_queue_, worker_registry_,
        [&](const std::string&, const std::vector<coco::Task>&) { ++count; });

    int64_t now = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    task_queue_.push(make_task(1, "alexnet", now - 1000, 5000));

    sched.schedule_once();
    EXPECT_EQ(count.load(), 0);
}

// Preemption: start a small batch on a worker (bs=1), then push enough tasks
// so the new candidate is >= lambda * current batch size (lambda=3.03 → need >=4).
// Use a custom lambda=3.0 to make the threshold exact (|B_new|=4 >= 3.0*1=3).
TEST_F(ShepherdTest, PreemptionTriggersAboveThreshold) {
    std::mutex mu;
    std::vector<int> batch_sizes;

    // Use lambda=3.0 so threshold is exact: need new_bs >= 3 * old_bs.
    ShepherdScheduler sched(profiler_, task_queue_, worker_registry_,
        [&](const std::string&, const std::vector<coco::Task>& tasks) {
            std::lock_guard<std::mutex> lk(mu);
            batch_sizes.push_back(static_cast<int>(tasks.size()));
        },
        /*interval_ms=*/1, /*lambda=*/3.0);

    worker_registry_.add(make_worker("w0", "mlu100"));

    int64_t now = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();

    // Step 1: dispatch a small batch (bs=1) to keep the worker busy.
    task_queue_.push(make_task(1, "alexnet", now - 500, 5000));
    sched.schedule_once();  // dispatches bs=1, worker now busy for ~3ms

    {
        std::lock_guard<std::mutex> lk(mu);
        ASSERT_EQ(batch_sizes.size(), 1u) << "initial dispatch should have happened";
        ASSERT_EQ(batch_sizes[0], 1);
    }

    // Step 2: push 4 more alexnet tasks (total queue=4 after re-queue) so the
    // new candidate would be bs=4, which satisfies 4 >= 3.0 * 1 = 3.
    for (int i = 0; i < 4; ++i)
        task_queue_.push(make_task(10 + i, "alexnet", now - 500, 5000));

    sched.schedule_once();  // check_preemptions() should fire, then dispatch bs=4

    std::lock_guard<std::mutex> lk(mu);
    EXPECT_GE(static_cast<int>(batch_sizes.size()), 2)
        << "preemption should trigger a second dispatch";
    if (batch_sizes.size() >= 2) {
        EXPECT_GE(batch_sizes.back(), 3)
            << "preempted dispatch should have a larger batch";
    }
}

// HERD group isolation: with 2 models and 2 workers (G=2), each worker should
// only dispatch its HERD-assigned model (not the other).
TEST_F(ShepherdTest, HerdGroupsIsolateModels) {
    std::mutex mu;
    // Track which models were dispatched by each worker.
    std::unordered_map<std::string, std::string> worker_to_model;

    ShepherdScheduler sched(profiler_, task_queue_, worker_registry_,
        [&](const std::string& wid, const std::vector<coco::Task>& tasks) {
            std::lock_guard<std::mutex> lk(mu);
            if (!tasks.empty()) {
                // Record first dispatch per worker.
                worker_to_model.emplace(wid, tasks[0].target_model());
            }
        },
        /*interval_ms=*/1, /*lambda=*/3.03,
        /*num_groups=*/2,  /*herd_period_ms=*/5000);

    worker_registry_.add(make_worker("w0", "mlu100"));
    worker_registry_.add(make_worker("w1", "mlu100"));

    int64_t now = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();

    // Push tasks for both models so both groups have work to do.
    for (int i = 0; i < 4; ++i)
        task_queue_.push(make_task(i + 1,    "alexnet", now - 1000, 5000));
    for (int i = 0; i < 4; ++i)
        task_queue_.push(make_task(i + 100,  "vgg16",   now - 1000, 5000));

    // schedule_once() bootstraps HERD then runs FLEX on both workers.
    sched.schedule_once();

    std::lock_guard<std::mutex> lk(mu);
    // Both workers should have dispatched (each to their assigned model).
    ASSERT_EQ(worker_to_model.size(), 2u)
        << "both workers should dispatch after HERD assignment";

    // The two workers must have dispatched different models (isolation).
    std::string m0 = worker_to_model["w0"];
    std::string m1 = worker_to_model["w1"];
    EXPECT_NE(m0, m1)
        << "HERD should assign each model to a separate group/worker; "
        << "w0 dispatched '" << m0 << "', w1 dispatched '" << m1 << "'";
}

// Background execution: start/stop with tasks present → at least one dispatch.
TEST_F(ShepherdTest, RunsInBackground) {
    std::atomic<int> count{0};
    worker_registry_.add(make_worker("w0", "mlu100"));

    ShepherdScheduler sched(profiler_, task_queue_, worker_registry_,
        [&](const std::string&, const std::vector<coco::Task>&) { ++count; },
        /*interval_ms=*/5);

    int64_t now = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    task_queue_.push(make_task(1, "alexnet", now - 1000, 5000));

    sched.start();
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    sched.stop();

    EXPECT_GE(count.load(), 1);
}
