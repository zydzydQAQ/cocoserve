#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <mutex>

#include "cocoserve/apps/client_app.h"

namespace cocoserve {
namespace apps {

class ClientAppMetricsTestPeer {
public:
    static void seed_task(ClientApp& client,
                          uint64_t task_id,
                          int64_t arrival_time_ms,
                          uint32_t latency_slo_ms) {
        std::lock_guard<std::mutex> lk(client.records_mu_);
        client.records_.emplace(
            task_id,
            TaskRecord{task_id,
                       arrival_time_ms,
                       0,
                       latency_slo_ms,
                       "alexnet",
                       false,
                       false});
        client.first_arrival_ms_ =
            std::min(client.first_arrival_ms_, arrival_time_ms);
    }

    static void deliver_result(ClientApp& client,
                               const coco::TaskResult& result) {
        coco::Response response;
        *response.add_results() = result;

        coco::Envelope env;
        env.set_type(coco::TASK_RESPONSE);
        env.set_payload(response.SerializeAsString());
        client.on_message(env);
    }

    static void set_elapsed_window(ClientApp& client) {
        client.start_time_ = std::chrono::steady_clock::now()
                           - std::chrono::milliseconds(100);
        client.end_time_ = std::chrono::steady_clock::now();
    }
};

} // namespace apps
} // namespace cocoserve

using cocoserve::apps::ClientApp;
using cocoserve::apps::ClientAppMetricsTestPeer;

TEST(ClientMetricsTest, ExecutedSloMissContributesToLatencyTail) {
    ClientApp client("127.0.0.1", 0, "/dev/null", 10, 1, 1);

    ClientAppMetricsTestPeer::seed_task(
        client, /*task_id=*/1, /*arrival_time_ms=*/1000, /*latency_slo_ms=*/10);

    coco::TaskResult result;
    result.set_task_id(1);
    result.set_arrival_time_ms(1000);
    result.set_end_time_ms(1025);
    result.set_latency_slo_ms(10);
    result.set_success(false);
    result.set_worker_id("worker-0");

    ClientAppMetricsTestPeer::deliver_result(client, result);
    ClientAppMetricsTestPeer::set_elapsed_window(client);

    auto metrics = client.compute_metrics();
    EXPECT_EQ(metrics.total_tasks, 1);
    EXPECT_EQ(metrics.success_count, 0);
    EXPECT_EQ(metrics.executed_count, 1);
    EXPECT_EQ(metrics.executed_slo_miss_count, 1);
    EXPECT_EQ(metrics.rejected_count, 0);
    EXPECT_EQ(metrics.missing_count, 0);
    EXPECT_DOUBLE_EQ(metrics.avg_latency_ms, 25.0);
    EXPECT_DOUBLE_EQ(metrics.p99_ms, 25.0);
    EXPECT_DOUBLE_EQ(metrics.success_avg_latency_ms, 0.0);
}

TEST(ClientMetricsTest, AdmissionRejectDoesNotContributeToLatencyTail) {
    ClientApp client("127.0.0.1", 0, "/dev/null", 10, 1, 1);

    ClientAppMetricsTestPeer::seed_task(
        client, /*task_id=*/2, /*arrival_time_ms=*/2000, /*latency_slo_ms=*/10);

    coco::TaskResult result;
    result.set_task_id(2);
    result.set_end_time_ms(2001);
    result.set_success(false);

    ClientAppMetricsTestPeer::deliver_result(client, result);
    ClientAppMetricsTestPeer::set_elapsed_window(client);

    auto metrics = client.compute_metrics();
    EXPECT_EQ(metrics.total_tasks, 1);
    EXPECT_EQ(metrics.success_count, 0);
    EXPECT_EQ(metrics.executed_count, 0);
    EXPECT_EQ(metrics.executed_slo_miss_count, 0);
    EXPECT_EQ(metrics.rejected_count, 1);
    EXPECT_EQ(metrics.missing_count, 0);
    EXPECT_DOUBLE_EQ(metrics.avg_latency_ms, 0.0);
}
