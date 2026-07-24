#include "cocoserve/apps/server_app.h"
#include "cocoserve/controller/scheduler.h"

#include <iostream>
#include <stdexcept>
#include <chrono>
#include <limits>

namespace {
inline int64_t wall_now_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
               .count();
}
} // anonymous namespace

namespace cocoserve {
namespace apps {

ServerApp::ServerApp(uint16_t port, const std::string& profiler_csv,
                     controller::SchedulerType sched_type)
    : acceptor_(ioc_, asio::ip::tcp::endpoint(asio::ip::tcp::v4(), port))
{
    profiler_.load(profiler_csv);
    scheduler_ = controller::make_scheduler(
        sched_type,
        profiler_, task_queue_, worker_registry_,
        [this](const std::string& wid, const std::vector<coco::Task>& tasks) {
            dispatch_to_worker(wid, tasks);
        });
}

ServerApp::~ServerApp() {
    stop();
}

void ServerApp::run() {
    scheduler_->start();
    do_accept();
    std::cout << "[Server] Listening on port "
              << acceptor_.local_endpoint().port()
              << "  scheduler=" << scheduler_->name() << std::endl;
    ioc_.run();
}

void ServerApp::stop() {
    scheduler_->stop();
    ioc_.stop();
}

void ServerApp::do_accept() {
    acceptor_.async_accept([this](std::error_code ec, asio::ip::tcp::socket socket) {
        if (!ec) {
            on_new_connection(std::move(socket));
        }
        do_accept();
    });
}

void ServerApp::on_new_connection(asio::ip::tcp::socket socket) {
    auto conn = std::make_shared<network::Connection>(std::move(socket));
    std::string remote = conn->remote_endpoint();
    std::cout << "[Server] New connection from " << remote << std::endl;

    // The first message determines the role (CLIENT_REGISTER or WORKER_REGISTER).
    // We use set_handlers() inside the first callback so the read loop isn't restarted.
    conn->start(
        [this, conn, remote](const coco::Envelope& env) {
            if (env.type() == coco::WORKER_REGISTER) {
                coco::WorkerRegister reg;
                reg.ParseFromString(env.payload());

                std::string ip = remote.substr(0, remote.find(':'));
                std::string node =
                    reg.worker_name().empty() ? ip : reg.worker_name();
                std::string wid = node + ":" + reg.device_type() + ":"
                                + std::to_string(reg.device_index());

                controller::WorkerInfo info;
                info.worker_id    = wid;
                info.device_type  = reg.device_type();
                info.device_index = reg.device_index();
                info.conn         = conn;
                worker_registry_.add(info);
                std::cout << "[Server] Worker registered: " << wid << std::endl;

                // Switch handlers without restarting the read loop
                conn->set_handlers(
                    [this, conn, wid](const coco::Envelope& env2) {
                        on_worker_message(conn, env2, wid);
                    },
                    [this, wid](const std::error_code& ec) {
                        std::cout << "[Server] Worker " << wid
                                  << " disconnected: " << ec.message() << std::endl;
                        worker_registry_.remove(wid);
                    });
            } else {
                // CLIENT_REGISTER or first TASK_REQUEST
                on_client_message(conn, env);

                conn->set_handlers(
                    [this, conn](const coco::Envelope& env2) {
                        on_client_message(conn, env2);
                    },
                    [remote](const std::error_code& ec) {
                        std::cout << "[Server] Client " << remote
                                  << " disconnected: " << ec.message() << std::endl;
                    });
            }
        },
        [remote](const std::error_code& ec) {
            std::cout << "[Server] Connection from " << remote
                      << " error: " << ec.message() << std::endl;
        });
}

void ServerApp::on_client_message(network::Connection::Ptr conn,
                                   const coco::Envelope& env) {
    if (env.type() != coco::TASK_REQUEST) return;

    coco::Request req;
    req.ParseFromString(env.payload());

    // Clockwork admission control (Gujarati OSDI'20 §4.2):
    // predict whether the task can complete within its SLO given the earliest
    // available worker.  Tasks that cannot meet SLO are rejected immediately
    // with success=false rather than queued (which would waste worker cycles
    // and block fresh tasks with remaining SLO budget).
    const bool use_clockwork_ac = (scheduler_->name() == "Clockwork");

    // Proteus admission control: reject at arrival if estimated queue wait
    // plus the throughput-optimal batch latency exceeds the remaining SLO.
    // Prevents the doom-loop where tasks accumulate past their deadline while
    // workers stay 100% busy executing already-expired batches.
    const bool use_proteus_ac = (scheduler_->name() == "Proteus");

    for (const auto& task : req.tasks()) {
        int64_t now       = wall_now_ms();
        int64_t deadline  = task.arrival_time_ms()
                          + static_cast<int64_t>(task.latency_slo_ms());
        int64_t remaining = deadline - now;

        if (use_clockwork_ac) {
            // Already expired at arrival.
            if (remaining <= 0) {
                reject_task(conn, task);
                continue;
            }

            // Find the earliest-free worker across all device types.
            auto all_workers = worker_registry_.all();
            if (!all_workers.empty()) {
                using SC = std::chrono::steady_clock;
                auto   now_sc      = SC::now();
                int64_t min_wait   = std::numeric_limits<int64_t>::max();
                std::string best_dev;

                for (const auto& w : all_workers) {
                    // Guard against estimated_free_time == time_point::min()
                    // (newly-registered worker): subtracting now_sc from it
                    // wraps the duration to a huge positive value.
                    int64_t wait_ms = 0;
                    if (w.estimated_free_time > now_sc) {
                        auto d = w.estimated_free_time - now_sc;
                        wait_ms = std::chrono::duration_cast<
                            std::chrono::milliseconds>(d).count();
                    }
                    if (wait_ms < min_wait) {
                        min_wait = wait_ms;
                        best_dev = w.device_type;
                    }
                }

                // Best-case latency: bs=1 on the earliest-free worker.
                double lat1 = 0.0;
                bool   lat_ok = false;
                try {
                    lat1   = profiler_.get_latency(task.target_model(), best_dev, 1);
                    lat_ok = true;
                } catch (...) {}

                if (lat_ok &&
                    min_wait + static_cast<int64_t>(lat1) > remaining) {
                    reject_task(conn, task);
                    continue;
                }
            }
        }

        if (use_proteus_ac) {
            if (remaining <= 0) {
                reject_task(conn, task);
                continue;
            }

            // Estimate wait = queue_depth / total_system_throughput (req/ms).
            // total_cap sums throughput across ALL workers that can serve this model
            // (optimistic: assumes all workers are available), so we only reject tasks
            // that are clearly infeasible even under the best possible assignment.
            // Using max (single-worker) instead of sum underestimates drain rate by N×,
            // causing N× over-rejection. lat_b_opt is taken from the highest-rate worker.
            double total_cap  = 0.0;
            double best_single = 0.0;
            double lat_b_opt  = 0.0;
            double slo_ms_d   = static_cast<double>(task.latency_slo_ms());
            for (const auto& w : worker_registry_.all()) {
                try {
                    double w_best_rate = 0.0, w_lat = 0.0;
                    for (int bs : profiler_.supported_batch_sizes(
                                     task.target_model(), w.device_type)) {
                        if (bs & (bs - 1)) continue;   // power-of-2 only
                        double lat = profiler_.get_latency(
                            task.target_model(), w.device_type, bs);
                        if (lat > 0.0 && lat <= slo_ms_d) {
                            double rate = bs / lat;
                            if (rate > w_best_rate) { w_best_rate = rate; w_lat = lat; }
                        }
                    }
                    total_cap += w_best_rate;
                    if (w_best_rate > best_single) { best_single = w_best_rate; lat_b_opt = w_lat; }
                } catch (...) {}
            }

            if (total_cap > 0.0) {
                double wait_est = static_cast<double>(
                    task_queue_.size(task.target_model())) / total_cap;
                if (wait_est + lat_b_opt > static_cast<double>(remaining)) {
                    reject_task(conn, task);
                    continue;
                }
            }
        }

        // Admitted: store task_id -> client conn for result routing.
        {
            std::lock_guard<std::mutex> lk(clients_mu_);
            pending_tasks_[task.task_id()] = conn;
        }
        task_queue_.push(task);
    }
    scheduler_->notify();
}

void ServerApp::reject_task(network::Connection::Ptr conn,
                             const coco::Task& task) {
    coco::Response resp;
    auto* r = resp.add_results();
    r->set_task_id(task.task_id());
    r->set_success(false);
    r->set_end_time_ms(wall_now_ms());

    coco::Envelope env_out;
    env_out.set_type(coco::TASK_RESPONSE);
    env_out.set_payload(resp.SerializeAsString());
    conn->send(env_out);
}

void ServerApp::on_worker_message(network::Connection::Ptr /*conn*/,
                                   const coco::Envelope& env,
                                   const std::string&    /*worker_id*/) {
    if (env.type() != coco::WORKER_RESULT) return;

    coco::Response resp;
    resp.ParseFromString(env.payload());

    for (const auto& result : resp.results()) {
        network::Connection::Ptr client_conn;
        {
            std::lock_guard<std::mutex> lk(clients_mu_);
            auto it = pending_tasks_.find(result.task_id());
            if (it == pending_tasks_.end()) continue;
            client_conn = it->second;
            pending_tasks_.erase(it);
        }
        if (!client_conn || !client_conn->is_open()) continue;

        // Evaluate the deadline on the server. In a two-node deployment this
        // avoids relying on synchronized worker clocks.
        coco::TaskResult normalized = result;
        const int64_t server_end_ms = wall_now_ms();
        normalized.set_end_time_ms(server_end_ms);
        normalized.set_success(
            result.success()
            && server_end_ms <= result.arrival_time_ms()
                                + static_cast<int64_t>(
                                      result.latency_slo_ms()));

        // Forward single TaskResult back to client
        coco::Response single;
        *single.add_results() = normalized;

        coco::Envelope env_out;
        env_out.set_type(coco::TASK_RESPONSE);
        env_out.set_payload(single.SerializeAsString());
        client_conn->send(env_out);
    }
}

void ServerApp::dispatch_to_worker(const std::string& worker_id,
                                    const std::vector<coco::Task>& tasks) {
    controller::WorkerInfo info;
    if (!worker_registry_.get(worker_id, info)) {
        std::cerr << "[Server] Worker not found: " << worker_id << std::endl;
        return;
    }

    coco::Request req;
    for (const auto& t : tasks) *req.add_tasks() = t;

    coco::Envelope env;
    env.set_type(coco::WORKER_TASK);
    env.set_payload(req.SerializeAsString());
    info.conn->send(env);
}

} // namespace apps
} // namespace cocoserve
