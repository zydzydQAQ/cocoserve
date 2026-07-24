#include <iostream>
#include <cstdlib>
#include <vector>
#include <thread>
#include <csignal>

#include "cocoserve/apps/worker_app.h"

static std::vector<cocoserve::apps::WorkerApp*> g_workers;

static void signal_handler(int /*sig*/) {
    for (auto* w : g_workers) w->stop();
}

int main(int argc, char* argv[]) {
    if (argc < 5) {
        std::cerr << "Usage: worker_main <server_ip> <port> <device_type> <device_number> "
                     "[profiler_csv] [simulator|external] [runner_path] "
                     "[worker_name]\n"
                  << "  external runner arguments: --device-type TYPE "
                     "--device-index N --model NAME --batch-size N "
                     "--input-path PATH\n";
        return 1;
    }
    std::string server_ip    = argv[1];
    uint16_t    port         = static_cast<uint16_t>(std::atoi(argv[2]));
    std::string device_type  = argv[3];
    int         device_num   = std::atoi(argv[4]);
    std::string profiler_csv = (argc >= 6) ? argv[5] : "config/profiler.csv";
    std::string backend      = (argc >= 7) ? argv[6] : "simulator";
    std::string runner_path  = (argc >= 8) ? argv[7] : "";
    std::string worker_name  = (argc >= 9) ? argv[8] : "";

    std::signal(SIGINT,  signal_handler);
    std::signal(SIGTERM, signal_handler);

    // Launch one WorkerApp per device in its own thread
    std::vector<std::unique_ptr<cocoserve::apps::WorkerApp>> workers;
    std::vector<std::thread> threads;

    for (int i = 0; i < device_num; ++i) {
        workers.push_back(std::make_unique<cocoserve::apps::WorkerApp>(
            server_ip, port, device_type, static_cast<uint32_t>(i),
            profiler_csv, backend, runner_path, worker_name));
        g_workers.push_back(workers.back().get());
        threads.emplace_back([&w = *workers.back()] { w.run(); });
    }

    for (auto& t : threads) t.join();
    return 0;
}
