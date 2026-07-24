#include <gtest/gtest.h>
#include <fstream>
#include <initializer_list>
#include <cstdio>

#include "cocoserve/controller/profiler.h"

using cocoserve::controller::Profiler;

// Helper: write a temp CSV and return the path
static std::string write_tmp_csv(const std::string& content) {
    static int counter = 0;
    std::string path = "/tmp/test_profiler_" + std::to_string(counter++) + ".csv";
    std::ofstream f(path);
    f << content;
    return path;
}

static std::string existing_path(std::initializer_list<const char*> paths) {
    for (const char* path : paths) {
        std::ifstream f(path);
        if (f.good()) return path;
    }
    return *paths.begin();
}

TEST(ProfilerTest, LoadAndLookup) {
    std::string path = write_tmp_csv(
        "model,device_type,batch_size,latency_ms\n"
        "alexnet,mlu100,1,5.2\n"
        "alexnet,mlu100,2,6.1\n"
        "alexnet,mlu270,1,3.0\n");

    Profiler p;
    p.load(path);
    EXPECT_EQ(p.size(), 3u);

    EXPECT_DOUBLE_EQ(p.get_latency("alexnet", "mlu100", 1), 5.2);
    EXPECT_DOUBLE_EQ(p.get_latency("alexnet", "mlu100", 2), 6.1);
    EXPECT_DOUBLE_EQ(p.get_latency("alexnet", "mlu270", 1), 3.0);
}

TEST(ProfilerTest, MissingKeyThrows) {
    std::string path = write_tmp_csv(
        "model,device_type,batch_size,latency_ms\n"
        "alexnet,mlu100,1,5.2\n");

    Profiler p;
    p.load(path);
    EXPECT_THROW(p.get_latency("vgg16", "mlu100", 1), std::out_of_range);
    EXPECT_THROW(p.get_latency("alexnet", "mlu270", 1), std::out_of_range);
}

TEST(ProfilerTest, FileNotFoundThrows) {
    Profiler p;
    EXPECT_THROW(p.load("/nonexistent/path.csv"), std::runtime_error);
}

TEST(ProfilerTest, SupportedBatchSizes) {
    std::string path = write_tmp_csv(
        "model,device_type,batch_size,latency_ms\n"
        "alexnet,mlu100,1,5.2\n"
        "alexnet,mlu100,4,7.0\n"
        "alexnet,mlu100,8,9.0\n");

    Profiler p;
    p.load(path);
    auto sizes = p.supported_batch_sizes("alexnet", "mlu100");
    ASSERT_EQ(sizes.size(), 3u);
    EXPECT_EQ(sizes[0], 1);
    EXPECT_EQ(sizes[1], 4);
    EXPECT_EQ(sizes[2], 8);
}

TEST(ProfilerTest, SupportedBatchSizesEmptyForUnknown) {
    std::string path = write_tmp_csv(
        "model,device_type,batch_size,latency_ms\n"
        "alexnet,mlu100,1,5.2\n");

    Profiler p;
    p.load(path);
    auto sizes = p.supported_batch_sizes("vgg16", "mlu100");
    EXPECT_TRUE(sizes.empty());
}

TEST(ProfilerTest, SkipsHeaderAndEmptyLines) {
    std::string path = write_tmp_csv(
        "model,device_type,batch_size,latency_ms\n"
        "\n"
        "alexnet,mlu100,1,5.2\n"
        "\n");

    Profiler p;
    p.load(path);
    EXPECT_EQ(p.size(), 1u);
}

TEST(ProfilerTest, LoadFullProfilerCsv) {
    Profiler p;
    std::string path = existing_path({"config/profiler.csv",
                                      "../config/profiler.csv"});
    ASSERT_NO_THROW(p.load(path));
    EXPECT_FALSE(p.empty());
    EXPECT_DOUBLE_EQ(p.get_latency("alexnet", "mlu100", 1), 3.0);
}
