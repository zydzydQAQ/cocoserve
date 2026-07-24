#include <gtest/gtest.h>

#include <chrono>
#include <vector>

#include "cocoserve/controller/worker_registry.h"

using namespace cocoserve::controller;

namespace {

WorkerInfo make_worker(const std::string& worker_id,
                       const std::string& device_type,
                       uint32_t device_index = 0) {
    WorkerInfo worker;
    worker.worker_id = worker_id;
    worker.device_type = device_type;
    worker.device_index = device_index;
    worker.conn = nullptr;
    return worker;
}

} // namespace

TEST(WorkerInfoTest, DefaultsAreImmediatelyAvailableAndIdle) {
    WorkerInfo worker = make_worker("w0", "mlu100");

    EXPECT_EQ(worker.worker_id, "w0");
    EXPECT_EQ(worker.device_type, "mlu100");
    EXPECT_EQ(worker.device_index, 0u);
    EXPECT_EQ(worker.estimated_free_time, SteadyClock::time_point::min());
    EXPECT_DOUBLE_EQ(worker.busy_ms, 0.0);
}

TEST(WorkerRegistryTest, AddGetRemoveAndCount) {
    WorkerRegistry registry;
    WorkerInfo worker = make_worker("w0", "mlu100", 3);

    EXPECT_TRUE(registry.empty());
    registry.add(worker);
    EXPECT_EQ(registry.count(), 1u);

    WorkerInfo out;
    ASSERT_TRUE(registry.get("w0", out));
    EXPECT_EQ(out.worker_id, "w0");
    EXPECT_EQ(out.device_type, "mlu100");
    EXPECT_EQ(out.device_index, 3u);

    registry.remove("w0");
    EXPECT_EQ(registry.count(), 0u);
    EXPECT_FALSE(registry.get("w0", out));
}

TEST(WorkerRegistryTest, DuplicateAddReplacesExistingWorker) {
    WorkerRegistry registry;
    registry.add(make_worker("w0", "mlu100", 0));
    registry.add(make_worker("w0", "mlu270", 7));

    WorkerInfo out;
    ASSERT_TRUE(registry.get("w0", out));
    EXPECT_EQ(out.device_type, "mlu270");
    EXPECT_EQ(out.device_index, 7u);
    EXPECT_EQ(registry.count(), 1u);
}

TEST(WorkerRegistryTest, BestWorkerChoosesEarliestFreeTimeForDeviceType) {
    WorkerRegistry registry;
    auto now = SteadyClock::now();

    WorkerInfo slow = make_worker("slow", "mlu100");
    slow.estimated_free_time = now + std::chrono::milliseconds(50);
    WorkerInfo fast = make_worker("fast", "mlu100");
    fast.estimated_free_time = now + std::chrono::milliseconds(10);
    WorkerInfo other = make_worker("other", "mlu270");
    other.estimated_free_time = SteadyClock::time_point::min();

    registry.add(slow);
    registry.add(fast);
    registry.add(other);

    WorkerInfo out;
    ASSERT_TRUE(registry.best_worker("mlu100", out));
    EXPECT_EQ(out.worker_id, "fast");

    ASSERT_TRUE(registry.best_worker("mlu270", out));
    EXPECT_EQ(out.worker_id, "other");

    EXPECT_FALSE(registry.best_worker("unknown", out));
}

TEST(WorkerRegistryTest, UpdateFreeTimeAccumulatesBusyTime) {
    WorkerRegistry registry;
    registry.add(make_worker("w0", "mlu100"));

    auto t1 = SteadyClock::now() + std::chrono::milliseconds(20);
    auto t2 = t1 + std::chrono::milliseconds(40);
    registry.update_free_time("w0", t1, 7.5);
    registry.update_free_time("w0", t2, 2.5);
    registry.update_free_time("missing", t2, 100.0);

    WorkerInfo out;
    ASSERT_TRUE(registry.get("w0", out));
    EXPECT_EQ(out.estimated_free_time, t2);
    EXPECT_DOUBLE_EQ(out.busy_ms, 10.0);
}

TEST(WorkerRegistryTest, AllReturnsSnapshotOfWorkers) {
    WorkerRegistry registry;
    registry.add(make_worker("w0", "mlu100"));
    registry.add(make_worker("w1", "mlu270"));

    std::vector<WorkerInfo> all = registry.all();
    EXPECT_EQ(all.size(), 2u);

    registry.remove("w0");
    EXPECT_EQ(all.size(), 2u) << "all() returns a snapshot, not a live view";
    EXPECT_EQ(registry.count(), 1u);
}
