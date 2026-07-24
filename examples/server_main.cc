#include <iostream>
#include <cstdlib>
#include <csignal>

#include "cocoserve/apps/server_app.h"
#include "cocoserve/controller/scheduler_base.h"

static cocoserve::apps::ServerApp* g_server = nullptr;

static void signal_handler(int /*sig*/) {
    if (g_server) g_server->stop();
}

int main(int argc, char* argv[]) {
    if (argc < 2) {
        std::cerr << "Usage: server_main <port> [scheduler_type] [profiler_csv]\n"
                  << "  scheduler_type:\n"
                  << "    1 = Clockwork           (EDF-batching, OSDI'20)   [default]\n"
                  << "    2 = Proteus             (non-work-conserving, ASPLOS'24)\n"
                  << "    3 = Shepherd            (group scheduling, NSDI'23)\n"
                  << "    4 = CocoServe           (final version)\n"
                  << "  -- Ablation variants --\n"
                  << "    5 = CocoServe-NoUrgency (urgency_alpha=0, pure throughput scoring)\n"
                  << "    6 = CocoServe-NoNWC     (NWC disabled, always dispatch immediately)\n"
                  << "    7 = CocoServe-G1        (num_groups=1, no affinity grouping)\n"
                  << "    8 = CocoServe-GInf      (num_groups=999, maximum group isolation)\n"
                  << "    9 = CocoServe-HerdILP   (HERD ILP, heterogeneity-unaware)\n"
                  << "   10 = CocoServe-DistUrgencyILP (urgency-weighted Distance ILP)\n";
        return 1;
    }

    uint16_t    port = static_cast<uint16_t>(std::atoi(argv[1]));

    int sched_int = (argc >= 3) ? std::atoi(argv[2]) : 1;
    cocoserve::controller::SchedulerType sched_type;
    switch (sched_int) {
        case 1:  sched_type = cocoserve::controller::SchedulerType::Clockwork;          break;
        case 2:  sched_type = cocoserve::controller::SchedulerType::Proteus;            break;
        case 3:  sched_type = cocoserve::controller::SchedulerType::Shepherd;           break;
        case 4:  sched_type = cocoserve::controller::SchedulerType::CocoServe;          break;
        case 5:  sched_type = cocoserve::controller::SchedulerType::CocoServeNoUrgency; break;
        case 6:  sched_type = cocoserve::controller::SchedulerType::CocoServeNoNWC;     break;
        case 7:  sched_type = cocoserve::controller::SchedulerType::CocoServeG1;        break;
        case 8:  sched_type = cocoserve::controller::SchedulerType::CocoServeGInf;      break;
        case 9:  sched_type = cocoserve::controller::SchedulerType::CocoServeHerdILP; break;
        case 10: sched_type = cocoserve::controller::SchedulerType::CocoServeDistUrgencyILP; break;
        default:
            std::cerr << "[server_main] Unknown scheduler_type: " << sched_int
                      << "  (valid: 1-10)\n";
            return 1;
    }

    std::string profiler_csv = (argc >= 4) ? argv[3] : "config/profiler.csv";

    std::signal(SIGINT,  signal_handler);
    std::signal(SIGTERM, signal_handler);

    try {
        cocoserve::apps::ServerApp server(port, profiler_csv, sched_type);
        g_server = &server;
        server.run();
    } catch (const std::exception& e) {
        std::cerr << "[server_main] " << e.what() << std::endl;
        return 1;
    }
    return 0;
}
