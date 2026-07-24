#include "cocoserve/apps/worker_app.h"

#include <iostream>
#include <iomanip>
#include <thread>
#include <chrono>
#include <cerrno>
#include <stdexcept>

#if defined(__linux__)
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace {

int run_external_batch(const std::string& runner_path,
                       const std::string& device_type,
                       uint32_t           device_index,
                       const std::string& model,
                       int                batch_size,
                       const std::string& image_path) {
#if defined(__linux__)
    std::vector<std::string> args;
    if (runner_path.size() >= 3
        && runner_path.compare(runner_path.size() - 3, 3, ".py") == 0) {
        args.push_back("python3");
        args.push_back(runner_path);
    } else {
        args.push_back(runner_path);
    }
    const std::vector<std::string> runner_args{
        "--device-type", device_type,
        "--device-index", std::to_string(device_index),
        "--model", model,
        "--batch-size", std::to_string(batch_size),
        "--input-path", image_path,
    };
    args.insert(args.end(), runner_args.begin(), runner_args.end());
    std::vector<char*> argv;
    argv.reserve(args.size() + 1);
    for (auto& arg : args) argv.push_back(&arg[0]);
    argv.push_back(nullptr);

    pid_t pid = fork();
    if (pid < 0) throw std::runtime_error("failed to fork external MLU runner");
    if (pid == 0) {
        execvp(argv[0], argv.data());
        _exit(127);
    }

    int status = 0;
    while (waitpid(pid, &status, 0) < 0) {
        if (errno != EINTR) {
            throw std::runtime_error("failed to wait for external MLU runner");
        }
    }
    if (WIFEXITED(status)) return WEXITSTATUS(status);
    return 128;
#else
    (void)runner_path;
    (void)device_type;
    (void)device_index;
    (void)model;
    (void)batch_size;
    (void)image_path;
    throw std::runtime_error("external MLU runner requires Linux");
#endif
}

} // anonymous namespace

namespace cocoserve {
namespace apps {

WorkerApp::WorkerApp(const std::string& server_ip,
                     uint16_t           server_port,
                     const std::string& device_type,
                     uint32_t           device_index,
                     const std::string& profiler_csv,
                     const std::string& backend,
                     const std::string& runner_path,
                     const std::string& worker_name)
    : server_ip_(server_ip)
    , server_port_(server_port)
    , device_type_(device_type)
    , device_index_(device_index)
    , worker_id_((worker_name.empty() ? server_ip : worker_name) + ":"
                 + device_type + ":" + std::to_string(device_index))
    , worker_name_(worker_name)
    , backend_(backend)
    , runner_path_(runner_path)
{
    if (backend_ != "simulator" && backend_ != "external") {
        throw std::invalid_argument(
            "worker backend must be 'simulator' or 'external'");
    }
    if (backend_ == "external" && runner_path_.empty()) {
        throw std::invalid_argument(
            "external worker backend requires a runner executable");
    }
    profiler_.load(profiler_csv);
}

WorkerApp::~WorkerApp() {
    stop();
}

void WorkerApp::run() {
    running_ = true;
    run_start_time_ = std::chrono::steady_clock::now();
    connect_and_register();
    ioc_.run();
}

void WorkerApp::stop() {
    running_ = false;
    if (conn_) conn_->close();
    ioc_.stop();
}

void WorkerApp::connect_and_register() {
    asio::ip::tcp::resolver resolver(ioc_);
    auto endpoints = resolver.resolve(server_ip_, std::to_string(server_port_));

    auto socket = std::make_shared<asio::ip::tcp::socket>(ioc_);
    asio::async_connect(*socket, endpoints,
        [this, socket](std::error_code ec, asio::ip::tcp::endpoint /*ep*/) {
            if (ec) {
                std::cerr << "[Worker " << worker_id_ << "] Connect failed: "
                          << ec.message() << std::endl;
                return;
            }

            conn_ = std::make_shared<network::Connection>(std::move(*socket));

            // Send registration
            coco::WorkerRegister reg;
            reg.set_device_type(device_type_);
            reg.set_device_index(device_index_);
            reg.set_worker_name(worker_name_);

            coco::Envelope env;
            env.set_type(coco::WORKER_REGISTER);
            env.set_payload(reg.SerializeAsString());
            conn_->send(env);

            std::cout << "[Worker " << worker_id_ << "] Registered" << std::endl;

            // Start reading loop
            conn_->start(
                [this](const coco::Envelope& e) { on_message(e); },
                [this](const std::error_code& err) {
                    using namespace std::chrono;
                    int64_t elapsed_us = duration_cast<microseconds>(
                        steady_clock::now() - run_start_time_).count();
                    double util = elapsed_us > 0
                        ? 100.0 * total_busy_us_.load() / elapsed_us : 0.0;
                    std::cout << "[Worker " << worker_id_
                              << "] Disconnected: " << err.message() << "\n"
                              << "[Worker " << worker_id_ << "] Utilization: "
                              << std::fixed << std::setprecision(1) << util << "%"
                              << "  (busy=" << total_busy_us_.load() / 1000 << "ms"
                              << " / total=" << elapsed_us / 1000 << "ms)"
                              << std::endl;
                    running_ = false;
                });
        });
}

void WorkerApp::on_message(const coco::Envelope& env) {
    if (env.type() != coco::WORKER_TASK) return;

    coco::Request req;
    req.ParseFromString(env.payload());

    std::vector<coco::Task> tasks(req.tasks().begin(), req.tasks().end());
    process_batch(tasks);
}

void WorkerApp::process_batch(const std::vector<coco::Task>& tasks) {
    if (tasks.empty()) return;

    int batch_size = static_cast<int>(tasks.size());
    const std::string& model = tasks[0].target_model();

    bool execution_ok = true;
    double expected_latency_ms = 0.0;
    auto busy_start = std::chrono::steady_clock::now();

    if (backend_ == "simulator") {
        try {
            expected_latency_ms =
                profiler_.get_latency(model, device_type_, batch_size);
        } catch (const std::out_of_range&) {
            // Fallback: use batch=1 latency × batch_size (very rough)
            try {
                expected_latency_ms =
                    profiler_.get_latency(model, device_type_, 1) * batch_size;
            } catch (...) {
                expected_latency_ms = 10.0 * batch_size;
            }
        }

        std::this_thread::sleep_for(std::chrono::microseconds(
            static_cast<int64_t>(expected_latency_ms * 1000)));
    } else {
        const std::string image_path =
            tasks[0].image_path().empty() ? "/dev/null" : tasks[0].image_path();
        int exit_code = run_external_batch(
            runner_path_, device_type_, device_index_, model, batch_size,
            image_path);
        execution_ok = (exit_code == 0);
        if (!execution_ok) {
            std::cerr << "[Worker " << worker_id_
                      << "] External runner failed with exit code "
                      << exit_code << std::endl;
        }
    }

    int64_t actual_us = std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now() - busy_start).count();
    total_busy_us_ += actual_us;

    std::cout << "[Worker " << worker_id_ << "] Execute backend=" << backend_
              << " model=" << model
              << " batch=" << batch_size
              << " latency=" << actual_us / 1000.0 << "ms";
    if (backend_ == "simulator") {
        std::cout << " expected=" << expected_latency_ms << "ms";
    }
    std::cout << std::endl;

    // Build result
    int64_t end_time = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();

    coco::Response resp;
    for (const auto& task : tasks) {
        auto* r = resp.add_results();
        r->set_task_id(task.task_id());
        r->set_image_path(task.image_path());
        r->set_target_model(task.target_model());
        r->set_arrival_time_ms(task.arrival_time_ms());
        r->set_end_time_ms(end_time);
        r->set_latency_slo_ms(task.latency_slo_ms());
        r->set_worker_id(worker_id_);
        r->set_worker_busy_ms(total_busy_us_.load() / 1000);

        // The server owns deadline evaluation so worker/server clock skew does
        // not corrupt distributed results. Here success means execution only.
        r->set_success(execution_ok);
    }

    coco::Envelope env_out;
    env_out.set_type(coco::WORKER_RESULT);
    env_out.set_payload(resp.SerializeAsString());
    conn_->send(env_out);
}

} // namespace apps
} // namespace cocoserve
