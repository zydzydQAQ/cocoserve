#include <gtest/gtest.h>
#include <fstream>
#include <chrono>
#include <atomic>
#include <mutex>
#include <vector>

#include "cocoserve/controller/profiler.h"
#include "cocoserve/controller/task_queue.h"
#include "cocoserve/controller/worker_registry.h"
#include "cocoserve/controller/scheduler.h"

using namespace cocoserve::controller;

// Helper: write a small profiler CSV
static std::string write_profiler_csv() {
    std::string path = "/tmp/test_sched_profiler.csv";
    std::ofstream f(path);
    f << "model,device_type,batch_size,latency_ms\n";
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

// Fake worker registry entry (no real connection)
static WorkerInfo make_worker_info(const std::string& wid,
                                   const std::string& dtype) {
    WorkerInfo w;
    w.worker_id   = wid;
    w.device_type = dtype;
    w.device_index = 0;
    w.conn = nullptr;
    return w;
}

class SchedulerTest : public ::testing::Test {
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

TEST_F(SchedulerTest, DispatchesSingleTask) {
    std::mutex mu;
    std::vector<std::pair<std::string, int>> dispatched; // worker_id, batch_size

    Scheduler sched(profiler_, task_queue_, worker_registry_,
        [&](const std::string& wid, const std::vector<coco::Task>& tasks) {
            std::lock_guard<std::mutex> lk(mu);
            dispatched.push_back({wid, static_cast<int>(tasks.size())});
        });

    worker_registry_.add(make_worker_info("w0", "mlu100"));

    int64_t now = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    task_queue_.push(make_task(1, "alexnet", now, 5000));

    sched.schedule_once();

    std::lock_guard<std::mutex> lk(mu);
    ASSERT_EQ(dispatched.size(), 1u);
    EXPECT_EQ(dispatched[0].first, "w0");
    EXPECT_GE(dispatched[0].second, 1);
}

TEST_F(SchedulerTest, BatchesMulipleTasks) {
    std::mutex mu;
    std::vector<int> batch_sizes;

    Scheduler sched(profiler_, task_queue_, worker_registry_,
        [&](const std::string& /*wid*/, const std::vector<coco::Task>& tasks) {
            std::lock_guard<std::mutex> lk(mu);
            batch_sizes.push_back(static_cast<int>(tasks.size()));
        });

    worker_registry_.add(make_worker_info("w0", "mlu100"));

    int64_t now = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();

    // Push 4 tasks with a generous SLO (5 seconds) to allow batch=4
    for (int i = 0; i < 4; ++i) {
        task_queue_.push(make_task(i + 1, "alexnet", now, 5000));
    }

    sched.schedule_once();

    std::lock_guard<std::mutex> lk(mu);
    ASSERT_FALSE(batch_sizes.empty());
    // At least 2 tasks batched together (profiler latency for bs=4 is 4*5.0*0.6=12ms << 5000ms)
    EXPECT_GE(batch_sizes[0], 2);
}

TEST_F(SchedulerTest, NoDispatchWhenNoWorkers) {
    std::atomic<int> count{0};
    Scheduler sched(profiler_, task_queue_, worker_registry_,
        [&](const std::string&, const std::vector<coco::Task>&) { ++count; });

    int64_t now = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    task_queue_.push(make_task(1, "alexnet", now, 5000));

    sched.schedule_once();
    EXPECT_EQ(count.load(), 0);
}

TEST_F(SchedulerTest, SchedulerRunsInBackground) {
    std::atomic<int> count{0};
    worker_registry_.add(make_worker_info("w0", "mlu100"));

    Scheduler sched(profiler_, task_queue_, worker_registry_,
        [&](const std::string&, const std::vector<coco::Task>&) { ++count; },
        5 /*interval_ms*/);

    int64_t now = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    task_queue_.push(make_task(1, "alexnet", now, 5000));

    sched.start();
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    sched.stop();

    EXPECT_GE(count.load(), 1);
}
