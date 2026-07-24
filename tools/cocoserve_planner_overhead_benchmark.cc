#include "cocoserve/controller/cocoserve_scheduler.h"
#include "cocoserve/controller/profiler.h"
#include "cocoserve/controller/task_queue.h"
#include "cocoserve/controller/worker_registry.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <ctime>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

using cocoserve::controller::CocoServeScheduler;
using cocoserve::controller::Profiler;
using cocoserve::controller::SteadyClock;
using cocoserve::controller::TaskQueue;
using cocoserve::controller::WorkerInfo;
using cocoserve::controller::WorkerRegistry;

struct Options {
    std::string profiler_path = "config/profiler.csv";
    std::string planner = "distance";
    int model_count = 4;
    int worker_count = 5;
    int runs = 100;
    int queue_depth = 64;
    int slo_ms = 250;
    int planner_period_ms = 200;
    bool csv_header = false;
};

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

int64_t wall_ms() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(
               system_clock::now().time_since_epoch())
               .count();
}

int parse_int(const std::string& value, const std::string& name) {
    char* end = nullptr;
    long parsed = std::strtol(value.c_str(), &end, 10);
    if (!end || *end != '\0') {
        throw std::runtime_error("bad integer for " + name + ": " + value);
    }
    return static_cast<int>(parsed);
}

Options parse_args(int argc, char** argv) {
    Options opt;
    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "--csv-header") {
            opt.csv_header = true;
            continue;
        }
        if (arg == "--help" || arg == "-h") {
            std::cout
                << "Usage: cocoserve_planner_overhead_benchmark [options]\n"
                << "  --profiler PATH\n"
                << "  --planner distance|herd\n"
                << "  --M N --W N --runs N --queue-depth N\n"
                << "  --slo-ms N --planner-period-ms N\n"
                << "  --csv-header\n";
            std::exit(0);
        }
        if (i + 1 >= argc) {
            throw std::runtime_error("missing value for " + arg);
        }
        std::string value = argv[++i];
        if (arg == "--profiler") opt.profiler_path = value;
        else if (arg == "--planner") opt.planner = value;
        else if (arg == "--M") opt.model_count = parse_int(value, arg);
        else if (arg == "--W") opt.worker_count = parse_int(value, arg);
        else if (arg == "--runs") opt.runs = parse_int(value, arg);
        else if (arg == "--queue-depth") opt.queue_depth = parse_int(value, arg);
        else if (arg == "--slo-ms") opt.slo_ms = parse_int(value, arg);
        else if (arg == "--planner-period-ms") opt.planner_period_ms = parse_int(value, arg);
        else throw std::runtime_error("unknown option: " + arg);
    }
    if (opt.model_count <= 0 || opt.worker_count <= 0 || opt.runs <= 0 ||
        opt.queue_depth <= 0 || opt.slo_ms <= 0 || opt.planner_period_ms <= 0) {
        throw std::runtime_error("M, W, runs, queue-depth, slo-ms, and planner-period-ms must be positive");
    }
    if (opt.planner != "distance" && opt.planner != "herd") {
        throw std::runtime_error("--planner must be distance or herd");
    }
    return opt;
}

std::vector<std::string> split_csv_line(const std::string& line) {
    std::vector<std::string> fields;
    std::string field;
    std::istringstream ss(line);
    while (std::getline(ss, field, ',')) fields.push_back(field);
    return fields;
}

std::vector<std::string> read_models(const std::string& profiler_path, int requested) {
    std::ifstream in(profiler_path);
    if (!in.is_open()) {
        throw std::runtime_error("cannot open profiler csv: " + profiler_path);
    }

    std::vector<std::string> models;
    std::set<std::string> seen;
    std::string line;
    bool first = true;
    while (std::getline(in, line)) {
        if (first) {
            first = false;
            continue;
        }
        if (line.empty() || line[0] == '#') continue;
        auto fields = split_csv_line(line);
        if (fields.empty()) continue;
        if (!seen.count(fields[0])) {
            seen.insert(fields[0]);
            models.push_back(fields[0]);
            if (static_cast<int>(models.size()) >= requested) break;
        }
    }
    if (static_cast<int>(models.size()) < requested) {
        throw std::runtime_error("profiler has fewer models than requested M");
    }
    return models;
}

coco::Task make_task(uint64_t id,
                     const std::string& model,
                     int64_t arrival_ms,
                     int slo_ms) {
    coco::Task task;
    task.set_task_id(id);
    task.set_target_model(model);
    task.set_arrival_time_ms(arrival_ms);
    task.set_latency_slo_ms(static_cast<uint32_t>(slo_ms));
    return task;
}

WorkerInfo make_worker(int index, const std::string& device_type) {
    WorkerInfo worker;
    worker.worker_id = "bench:" + device_type + ":" + std::to_string(index);
    worker.device_type = device_type;
    worker.device_index = static_cast<uint32_t>(index);
    worker.conn = nullptr;
    return worker;
}

void populate_workers(WorkerRegistry& registry, int worker_count) {
    int mlu100_count = 1;
    if (worker_count == 1) {
        mlu100_count = 1;
    } else if (worker_count == 2) {
        mlu100_count = 1;
    } else {
        mlu100_count = static_cast<int>(std::ceil(worker_count * 0.6));
        mlu100_count = std::max(1, std::min(worker_count - 1, mlu100_count));
    }

    for (int i = 0; i < worker_count; ++i) {
        std::string dtype = (i < mlu100_count) ? "mlu100" : "mlu270";
        registry.add(make_worker(i, dtype));
    }
}

void populate_tasks(TaskQueue& queue,
                    const std::vector<std::string>& models,
                    int queue_depth,
                    int slo_ms) {
    int64_t now = wall_ms();
    uint64_t task_id = 1;
    for (const auto& model : models) {
        for (int i = 0; i < queue_depth; ++i) {
            queue.push(make_task(task_id++, model, now - (i % 50), slo_ms));
        }
    }
}

void print_header() {
    std::cout
        << "planner,M,W,run_idx,queue_depth,slo_ms,planner_period_ms,"
        << "solve_wall_ms,solve_cpu_ms,duty_cycle_pct,status\n";
}

}  // namespace

int main(int argc, char** argv) {
    try {
        Options opt = parse_args(argc, argv);

        Profiler profiler;
        profiler.load(opt.profiler_path);
        TaskQueue queue;
        WorkerRegistry registry;
        auto models = read_models(opt.profiler_path, opt.model_count);
        populate_workers(registry, opt.worker_count);
        populate_tasks(queue, models, opt.queue_depth, opt.slo_ms);

        CocoServeScheduler scheduler(
            profiler, queue, registry,
            [](const std::string&, const std::vector<coco::Task>&) {},
            /*interval_ms=*/1,
            /*q_min=*/1,
            /*plan_period_ms=*/opt.planner_period_ms,
            /*smoothing_window_ms=*/100,
            /*num_groups=*/0,
            /*urgency_alpha=*/3.0,
            /*nwc_disable_frac=*/0.02,
            /*use_distance_ilp=*/opt.planner == "distance");

        if (opt.csv_header) print_header();

        for (int run = 1; run <= opt.runs; ++run) {
            auto start = SteadyClock::now();
            double cpu_start = current_thread_cpu_ms();
            scheduler.plan_once_for_benchmark();
            double cpu_ms = current_thread_cpu_ms() - cpu_start;
            double wall = elapsed_ms(start, SteadyClock::now());
            double duty = (wall / static_cast<double>(opt.planner_period_ms)) * 100.0;

            std::cout << opt.planner << ','
                      << opt.model_count << ','
                      << opt.worker_count << ','
                      << run << ','
                      << opt.queue_depth << ','
                      << opt.slo_ms << ','
                      << opt.planner_period_ms << ','
                      << std::fixed << std::setprecision(3)
                      << wall << ','
                      << cpu_ms << ','
                      << duty << ','
                      << "ok\n";
        }
        return 0;
    } catch (const std::exception& ex) {
        std::cerr << "cocoserve_planner_overhead_benchmark: "
                  << ex.what() << "\n";
        return 1;
    }
}
