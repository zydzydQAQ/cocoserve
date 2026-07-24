#include <gtest/gtest.h>
#include <thread>
#include <chrono>
#include <atomic>
#include <memory>
#include <fstream>
#include <initializer_list>
#include <cstdio>

#include "cocoserve/apps/server_app.h"
#include "cocoserve/apps/worker_app.h"
#include "cocoserve/apps/client_app.h"

// NOTE: This integration test starts server, worker, and client in threads.
// It uses a loopback connection on a fixed port (change if port is in use).

static const uint16_t    TEST_PORT         = 19999;
static const std::string IMAGE_PATH        = "/data/sample.jpg";
static const uint32_t    LATENCY_SLO_MS   = 5000;  // generous SLO for CI
static const int         TASK_NUM          = 10;

static std::string existing_path(std::initializer_list<const char*> paths) {
    for (const char* path : paths) {
        std::ifstream f(path);
        if (f.good()) return path;
    }
    return *paths.begin();
}

static std::string profiler_csv_path() {
    return existing_path({"config/profiler.csv", "../config/profiler.csv"});
}

static std::string write_tmp_trace_csv(const std::string& content) {
    static int counter = 0;
    std::string path = "/tmp/test_trace_counts_" + std::to_string(counter++) + ".csv";
    std::ofstream f(path);
    f << content;
    return path;
}

// Wait up to max_ms for condition; return true if condition met
template<typename Fn>
static bool wait_for(Fn fn, int max_ms = 5000, int poll_ms = 10) {
    for (int elapsed = 0; elapsed < max_ms; elapsed += poll_ms) {
        if (fn()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(poll_ms));
    }
    return false;
}

class E2ETest : public ::testing::Test {
protected:
    void SetUp() override {
        profiler_csv_ = profiler_csv_path();
        server_ = std::make_unique<cocoserve::apps::ServerApp>(TEST_PORT,
                                                              profiler_csv_);
        server_thread_ = std::thread([this] { server_->run(); });
        // Give server time to start
        std::this_thread::sleep_for(std::chrono::milliseconds(100));

        worker_ = std::make_unique<cocoserve::apps::WorkerApp>(
            "127.0.0.1", TEST_PORT, "mlu100", 0, profiler_csv_);
        worker_thread_ = std::thread([this] { worker_->run(); });
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }

    void TearDown() override {
        if (worker_) worker_->stop();
        if (worker_thread_.joinable()) worker_thread_.join();
        if (server_) server_->stop();
        if (server_thread_.joinable()) server_thread_.join();
    }

    std::unique_ptr<cocoserve::apps::ServerApp> server_;
    std::unique_ptr<cocoserve::apps::WorkerApp> worker_;
    std::thread server_thread_;
    std::thread worker_thread_;
    std::string profiler_csv_;
};

TEST_F(E2ETest, BurstSendAndReceiveAllResults) {
    cocoserve::apps::ClientApp client(
        "127.0.0.1", TEST_PORT,
        IMAGE_PATH, LATENCY_SLO_MS, TASK_NUM, 1 /*burst*/);

    client.run();  // blocks until all results received

    auto m = client.compute_metrics();
    EXPECT_EQ(m.total_tasks, TASK_NUM);
    EXPECT_GT(m.success_count, 0);
    EXPECT_GT(m.effective_throughput, 0.0);
    // With 5s SLO and small simulated latency, all should succeed
    EXPECT_EQ(m.success_count, TASK_NUM);
}

TEST_F(E2ETest, MetricsHaveReasonableLatency) {
    cocoserve::apps::ClientApp client(
        "127.0.0.1", TEST_PORT,
        IMAGE_PATH, LATENCY_SLO_MS, TASK_NUM, 1 /*burst*/);

    client.run();

    auto m = client.compute_metrics();
    if (m.success_count > 0) {
        // Latency should be positive and well under SLO
        EXPECT_GT(m.avg_latency_ms, 0.0);
        EXPECT_LT(m.avg_latency_ms, static_cast<double>(LATENCY_SLO_MS));
        EXPECT_LE(m.p50_ms, m.p95_ms);
        EXPECT_LE(m.p95_ms, m.p99_ms);
    }
}

TEST_F(E2ETest, TracePoissonReplaysExactSecondCounts) {
    const std::string trace_csv = write_tmp_trace_csv("3\n0\n5\n");

    cocoserve::apps::ClientApp client(
        "127.0.0.1", TEST_PORT,
        IMAGE_PATH, LATENCY_SLO_MS, 3, 4 /*trace poisson*/, trace_csv);

    client.run();

    auto m = client.compute_metrics();
    EXPECT_EQ(m.total_tasks, 8);
    EXPECT_EQ(m.success_count, 8);

    std::remove(trace_csv.c_str());
}

TEST_F(E2ETest, TraceMmppUsesTaskNumAsReplaySecondLimit) {
    const std::string trace_csv = write_tmp_trace_csv("3\n0\n5\n7\n");

    cocoserve::apps::ClientApp client(
        "127.0.0.1", TEST_PORT,
        IMAGE_PATH, LATENCY_SLO_MS, 2, 5 /*trace mmpp*/, trace_csv);

    client.run();

    auto m = client.compute_metrics();
    EXPECT_EQ(m.total_tasks, 3);
    EXPECT_EQ(m.success_count, 3);

    std::remove(trace_csv.c_str());
}
