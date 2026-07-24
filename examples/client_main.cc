#include <iostream>
#include <cstdlib>
#include <string>

#include "cocoserve/apps/client_app.h"

int main(int argc, char* argv[]) {
    if (argc < 7) {
        std::cerr << "Usage: client_main <server_ip> <port> <pic_address> "
                     "<latency_slo_ms> <task_num> <send_method> [workload_csv]\n"
                  << "  send_method=1 : burst (task_num tasks sent at t=0)\n"
                  << "  send_method=2 : exact replay from Poisson trace CSV "
                     "(task_num=seconds)\n"
                  << "  send_method=3 : exact replay from MMPP trace CSV "
                     "(task_num=seconds)\n"
                  << "  send_method=4 : Poisson trace + retry "
                     "(failed tasks retried until all succeed; task_num=seconds)\n"
                  << "  send_method=5 : MMPP trace + retry "
                     "(failed tasks retried until all succeed; task_num=seconds)\n";
        return 1;
    }
    std::string server_ip       = argv[1];
    uint16_t    port            = static_cast<uint16_t>(std::atoi(argv[2]));
    std::string pic_address     = argv[3];
    uint32_t    latency_slo_ms  = static_cast<uint32_t>(std::atoi(argv[4]));
    int         task_num        = std::atoi(argv[5]);
    int         send_method     = std::atoi(argv[6]);
    std::string workload_csv    = (argc >= 8) ? argv[7] : "inputs/workload_sample.csv";

    try {
        cocoserve::apps::ClientApp client(
            server_ip, port, pic_address,
            latency_slo_ms, task_num, send_method, workload_csv);
        client.run();
    } catch (const std::exception& e) {
        std::cerr << "[client_main] " << e.what() << std::endl;
        return 1;
    }
    return 0;
}
