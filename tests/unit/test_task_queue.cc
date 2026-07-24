#include <gtest/gtest.h>
#include <thread>
#include <vector>
#include "cocoserve/controller/task_queue.h"

using cocoserve::controller::TaskQueue;

static coco::Task make_task(uint64_t id, const std::string& model,
                             int64_t arrival = 0, uint32_t slo = 1000) {
    coco::Task t;
    t.set_task_id(id);
    t.set_target_model(model);
    t.set_arrival_time_ms(arrival);
    t.set_latency_slo_ms(slo);
    return t;
}

TEST(TaskQueueTest, PushAndSize) {
    TaskQueue q;
    q.push(make_task(1, "alexnet"));
    q.push(make_task(2, "alexnet"));
    q.push(make_task(3, "vgg16"));
    EXPECT_EQ(q.size("alexnet"), 2u);
    EXPECT_EQ(q.size("vgg16"),   1u);
    EXPECT_EQ(q.total_size(),    3u);
}

TEST(TaskQueueTest, PopPreservesOrder) {
    TaskQueue q;
    q.push(make_task(1, "alexnet"));
    q.push(make_task(2, "alexnet"));
    q.push(make_task(3, "alexnet"));

    auto tasks = q.pop("alexnet", 2);
    ASSERT_EQ(tasks.size(), 2u);
    EXPECT_EQ(tasks[0].task_id(), 1u);
    EXPECT_EQ(tasks[1].task_id(), 2u);
    EXPECT_EQ(q.size("alexnet"), 1u);
}

TEST(TaskQueueTest, PopMoreThanAvailable) {
    TaskQueue q;
    q.push(make_task(1, "alexnet"));
    auto tasks = q.pop("alexnet", 5);
    EXPECT_EQ(tasks.size(), 1u);
    EXPECT_EQ(q.size("alexnet"), 0u);
}

TEST(TaskQueueTest, PopFromEmpty) {
    TaskQueue q;
    auto tasks = q.pop("alexnet", 1);
    EXPECT_TRUE(tasks.empty());
}

TEST(TaskQueueTest, Peek) {
    TaskQueue q;
    q.push(make_task(42, "alexnet"));
    coco::Task out;
    EXPECT_TRUE(q.peek("alexnet", out));
    EXPECT_EQ(out.task_id(), 42u);
    EXPECT_EQ(q.size("alexnet"), 1u);  // peek does not remove
}

TEST(TaskQueueTest, PeekEmpty) {
    TaskQueue q;
    coco::Task out;
    EXPECT_FALSE(q.peek("alexnet", out));
}

TEST(TaskQueueTest, NonEmptyModels) {
    TaskQueue q;
    EXPECT_TRUE(q.non_empty_models().empty());
    q.push(make_task(1, "alexnet"));
    q.push(make_task(2, "vgg16"));
    auto models = q.non_empty_models();
    EXPECT_EQ(models.size(), 2u);
}

TEST(TaskQueueTest, QueueCleanedAfterAllPopped) {
    TaskQueue q;
    q.push(make_task(1, "alexnet"));
    q.pop("alexnet", 1);
    EXPECT_TRUE(q.non_empty_models().empty());
    EXPECT_EQ(q.total_size(), 0u);
}

TEST(TaskQueueTest, CountRecentFiltersByArrivalTimeAndModel) {
    TaskQueue q;
    q.push(make_task(1, "alexnet", 100));
    q.push(make_task(2, "alexnet", 150));
    q.push(make_task(3, "alexnet", 250));
    q.push(make_task(4, "vgg16", 300));

    EXPECT_EQ(q.count_recent("alexnet", 0), 3);
    EXPECT_EQ(q.count_recent("alexnet", 150), 2);
    EXPECT_EQ(q.count_recent("alexnet", 251), 0);
    EXPECT_EQ(q.count_recent("vgg16", 250), 1);
    EXPECT_EQ(q.count_recent("unknown", 0), 0);
}

TEST(TaskQueueTest, ThreadSafetyBasic) {
    // Push from multiple threads and verify count
    TaskQueue q;
    std::vector<std::thread> threads;
    for (int i = 0; i < 10; ++i) {
        threads.emplace_back([&q, i] {
            for (int j = 0; j < 100; ++j) {
                q.push(make_task(static_cast<uint64_t>(i * 100 + j), "alexnet"));
            }
        });
    }
    for (auto& t : threads) t.join();
    EXPECT_EQ(q.size("alexnet"), 1000u);
}
