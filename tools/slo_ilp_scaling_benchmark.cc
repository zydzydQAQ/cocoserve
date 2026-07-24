#include "cocoserve/controller/profiler.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <limits>
#include <map>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "interfaces/highs_c_api.h"
#include "util/HighsInt.h"

namespace {

using cocoserve::controller::Profiler;

constexpr double kInf = 1e30;

struct Options {
    std::string formulation = "slo";
    std::string profiler_path = "config/profiler_het.csv";
    std::string sweep = "request";
    int scale_value = 0;
    int model_count = 4;
    int worker_count = 8;
    int request_count = 200;
    int window_ms = 200;
    int slot_ms = 10;
    int group_count = 0;
    int repetition = 0;
    double time_limit_sec = 10.0;
    bool csv_header = false;
};

struct Worker {
    int index = 0;
    std::string device_type;
};

struct Request {
    int model = 0;
    int arrival_ms = 0;
    int slo_ms = 0;
};

struct Scenario {
    std::vector<std::string> models;
    std::vector<Worker> workers;
    std::vector<Request> requests;
    std::vector<double> model_rates;
};

struct LpModel {
    int num_col = 0;
    int num_row = 0;
    std::vector<double> col_cost;
    std::vector<double> col_lower;
    std::vector<double> col_upper;
    std::vector<HighsInt> integrality;
    std::vector<double> row_lower;
    std::vector<double> row_upper;
    std::vector<HighsInt> a_start;
    std::vector<HighsInt> a_index;
    std::vector<double> a_value;
};

struct BenchmarkResult {
    int variables = 0;
    int constraints = 0;
    int nonzeros = 0;
    double build_ms = 0.0;
    double solve_ms = 0.0;
    std::string status = "NotRun";
    double objective = 0.0;
};

struct ProfilerKeys {
    std::vector<std::string> models;
    std::vector<std::string> devices;
};

double elapsed_ms(std::chrono::steady_clock::time_point start,
                  std::chrono::steady_clock::time_point end) {
    return std::chrono::duration<double, std::milli>(end - start).count();
}

std::vector<std::string> split_csv_line(const std::string& line) {
    std::vector<std::string> fields;
    std::string field;
    std::istringstream ss(line);
    while (std::getline(ss, field, ',')) fields.push_back(field);
    return fields;
}

ProfilerKeys read_profiler_keys(const std::string& path) {
    std::ifstream in(path);
    if (!in.is_open()) {
        throw std::runtime_error("cannot open profiler csv: " + path);
    }

    ProfilerKeys keys;
    std::set<std::string> seen_models;
    std::set<std::string> seen_devices;
    std::string line;
    bool first = true;
    while (std::getline(in, line)) {
        if (first) {
            first = false;
            continue;
        }
        if (line.empty() || line[0] == '#') continue;
        auto fields = split_csv_line(line);
        if (fields.size() < 4) continue;
        const std::string& model = fields[0];
        const std::string& device = fields[1];
        if (!seen_models.count(model)) {
            seen_models.insert(model);
            keys.models.push_back(model);
        }
        if (!seen_devices.count(device)) {
            seen_devices.insert(device);
            keys.devices.push_back(device);
        }
    }
    if (keys.models.empty() || keys.devices.empty()) {
        throw std::runtime_error("profiler csv has no model/device rows: " + path);
    }
    return keys;
}

int parse_int(const std::string& value, const std::string& name) {
    char* end = nullptr;
    long parsed = std::strtol(value.c_str(), &end, 10);
    if (!end || *end != '\0') {
        throw std::runtime_error("bad integer for " + name + ": " + value);
    }
    return static_cast<int>(parsed);
}

double parse_double(const std::string& value, const std::string& name) {
    char* end = nullptr;
    double parsed = std::strtod(value.c_str(), &end);
    if (!end || *end != '\0') {
        throw std::runtime_error("bad double for " + name + ": " + value);
    }
    return parsed;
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
                << "Usage: slo_ilp_scaling_benchmark [options]\n"
                << "  --formulation slo|planner\n"
                << "  --profiler PATH\n"
                << "  --sweep NAME --scale-value N\n"
                << "  --M N --W N --R N --window-ms N --slot-ms N --G N\n"
                << "  --repetition N --time-limit-sec N\n"
                << "  --csv-header\n";
            std::exit(0);
        }
        if (i + 1 >= argc) {
            throw std::runtime_error("missing value for " + arg);
        }
        std::string value = argv[++i];
        if (arg == "--formulation") opt.formulation = value;
        else if (arg == "--profiler") opt.profiler_path = value;
        else if (arg == "--sweep") opt.sweep = value;
        else if (arg == "--scale-value") opt.scale_value = parse_int(value, arg);
        else if (arg == "--M") opt.model_count = parse_int(value, arg);
        else if (arg == "--W") opt.worker_count = parse_int(value, arg);
        else if (arg == "--R") opt.request_count = parse_int(value, arg);
        else if (arg == "--window-ms") opt.window_ms = parse_int(value, arg);
        else if (arg == "--slot-ms") opt.slot_ms = parse_int(value, arg);
        else if (arg == "--G") opt.group_count = parse_int(value, arg);
        else if (arg == "--repetition") opt.repetition = parse_int(value, arg);
        else if (arg == "--time-limit-sec") opt.time_limit_sec = parse_double(value, arg);
        else throw std::runtime_error("unknown option: " + arg);
    }
    return opt;
}

std::vector<int> supported_power2_batches(const Profiler& profiler,
                                          const std::string& model,
                                          const std::string& device) {
    std::vector<int> batches;
    try {
        for (int bs : profiler.supported_batch_sizes(model, device)) {
            if (bs > 0 && (bs & (bs - 1)) == 0) batches.push_back(bs);
        }
    } catch (...) {
    }
    std::sort(batches.begin(), batches.end());
    return batches;
}

double latency_or_zero(const Profiler& profiler,
                       const std::string& model,
                       const std::string& device,
                       int batch_size) {
    try {
        double lat = profiler.get_latency(model, device, batch_size);
        return lat > 0.0 ? lat : 0.0;
    } catch (...) {
        return 0.0;
    }
}

Scenario make_scenario(const Options& opt, const ProfilerKeys& keys) {
    if (opt.model_count <= 0 || opt.worker_count <= 0 ||
        opt.request_count <= 0 || opt.window_ms <= 0 || opt.slot_ms <= 0) {
        throw std::runtime_error("M, W, R, window-ms, and slot-ms must be positive");
    }

    Scenario sc;
    int M = std::min(opt.model_count, static_cast<int>(keys.models.size()));
    for (int i = 0; i < M; ++i) sc.models.push_back(keys.models[i]);

    std::string primary = keys.devices[0];
    std::string secondary = keys.devices.size() >= 2 ? keys.devices[1] : keys.devices[0];
    int primary_count = static_cast<int>(std::ceil(opt.worker_count * 0.6));
    primary_count = std::max(1, std::min(primary_count, opt.worker_count));
    for (int w = 0; w < opt.worker_count; ++w) {
        Worker worker;
        worker.index = w;
        worker.device_type = (w < primary_count) ? primary : secondary;
        sc.workers.push_back(worker);
    }

    int burst_count = static_cast<int>(std::ceil(opt.request_count * 0.7));
    int burst_span = std::max(1, opt.window_ms / 5);
    int tail_span = std::max(1, opt.window_ms - burst_span);
    const int slo_values[3] = {100, 250, 500};

    sc.requests.reserve(opt.request_count);
    for (int r = 0; r < opt.request_count; ++r) {
        Request req;
        req.model = (r * 7 + opt.repetition * 3) % M;
        if (r < burst_count) {
            req.arrival_ms = (r * 37 + opt.repetition * 11) % burst_span;
        } else {
            req.arrival_ms = burst_span +
                ((r - burst_count) * 53 + opt.repetition * 17) % tail_span;
        }
        req.slo_ms = slo_values[(r + opt.repetition) % 3];
        sc.requests.push_back(req);
    }

    sc.model_rates.assign(M, 1e-6);
    for (const auto& req : sc.requests) {
        sc.model_rates[req.model] += 1.0 / static_cast<double>(opt.window_ms);
    }
    return sc;
}

std::string status_name(HighsInt status) {
    switch (status) {
        case kHighsModelStatusNotset: return "NotSet";
        case kHighsModelStatusLoadError: return "LoadError";
        case kHighsModelStatusModelError: return "ModelError";
        case kHighsModelStatusPresolveError: return "PresolveError";
        case kHighsModelStatusSolveError: return "SolveError";
        case kHighsModelStatusPostsolveError: return "PostsolveError";
        case kHighsModelStatusModelEmpty: return "ModelEmpty";
        case kHighsModelStatusOptimal: return "Optimal";
        case kHighsModelStatusInfeasible: return "Infeasible";
        case kHighsModelStatusUnboundedOrInfeasible: return "UnboundedOrInfeasible";
        case kHighsModelStatusUnbounded: return "Unbounded";
        case kHighsModelStatusObjectiveBound: return "ObjectiveBound";
        case kHighsModelStatusObjectiveTarget: return "ObjectiveTarget";
        case kHighsModelStatusTimeLimit: return "TimeLimit";
        case kHighsModelStatusIterationLimit: return "IterationLimit";
        case kHighsModelStatusUnknown: return "Unknown";
        case kHighsModelStatusSolutionLimit: return "SolutionLimit";
        case kHighsModelStatusInterrupt: return "Interrupt";
        default: return "Status" + std::to_string(static_cast<long long>(status));
    }
}

void append_row(LpModel& lp,
                const std::vector<std::pair<int, double>>& entries,
                double lower,
                double upper) {
    lp.a_start.push_back(static_cast<HighsInt>(lp.a_index.size()));
    lp.row_lower.push_back(lower);
    lp.row_upper.push_back(upper);
    for (const auto& entry : entries) {
        if (entry.first < 0 || entry.first >= lp.num_col || entry.second == 0.0) {
            continue;
        }
        lp.a_index.push_back(static_cast<HighsInt>(entry.first));
        lp.a_value.push_back(entry.second);
    }
}

void append_matrix_row(LpModel& lp,
                       const std::vector<std::pair<int, double>>& entries) {
    lp.a_start.push_back(static_cast<HighsInt>(lp.a_index.size()));
    for (const auto& entry : entries) {
        if (entry.first < 0 || entry.first >= lp.num_col || entry.second == 0.0) {
            continue;
        }
        lp.a_index.push_back(static_cast<HighsInt>(entry.first));
        lp.a_value.push_back(entry.second);
    }
}

LpModel build_planner_ilp(const Options& opt,
                          const Profiler& profiler,
                          const Scenario& sc) {
    int M = static_cast<int>(sc.models.size());
    int W = static_cast<int>(sc.workers.size());

    std::vector<std::string> dev_types;
    std::unordered_map<std::string, int> dev_index;
    for (const auto& worker : sc.workers) {
        if (!dev_index.count(worker.device_type)) {
            dev_index[worker.device_type] = static_cast<int>(dev_types.size());
            dev_types.push_back(worker.device_type);
        }
    }
    int J = static_cast<int>(dev_types.size());

    std::vector<int> Wj(J, 0);
    for (const auto& worker : sc.workers) {
        Wj[dev_index[worker.device_type]]++;
    }

    // G is the affinity-group count. Its feasible upper bound is the worker
    // count W; when G > M, empty groups are allowed below.
    int G = opt.group_count > 0 ? opt.group_count : W;
    G = std::max(1, std::min(G, W));
    int MG = M * G;
    int JG = J * G;
    int MJG = M * J * G;
    int col_z = MG + JG + MJG;

    auto col_x = [G](int m, int k) { return m * G + k; };
    auto col_a = [MG, G](int j, int k) { return MG + j * G + k; };
    auto col_q = [MG, JG, J, G](int m, int j, int k) {
        return MG + JG + (m * J + j) * G + k;
    };

    LpModel lp;
    lp.num_col = col_z + 1;
    lp.col_cost.assign(lp.num_col, 0.0);
    lp.col_lower.assign(lp.num_col, 0.0);
    lp.col_upper.assign(lp.num_col, 0.0);
    lp.integrality.assign(lp.num_col, kHighsVarTypeContinuous);
    lp.col_cost[col_z] = -1.0;
    lp.col_upper[col_z] = static_cast<double>(W);

    for (int m = 0; m < M; ++m) {
        for (int k = 0; k < G; ++k) {
            lp.col_upper[col_x(m, k)] = 1.0;
            lp.integrality[col_x(m, k)] = kHighsVarTypeInteger;
        }
    }
    for (int j = 0; j < J; ++j) {
        for (int k = 0; k < G; ++k) {
            lp.col_upper[col_a(j, k)] = static_cast<double>(Wj[j]);
            lp.integrality[col_a(j, k)] = kHighsVarTypeInteger;
        }
    }
    for (int m = 0; m < M; ++m) {
        for (int j = 0; j < J; ++j) {
            for (int k = 0; k < G; ++k) {
                lp.col_upper[col_q(m, j, k)] = static_cast<double>(Wj[j]);
                lp.integrality[col_q(m, j, k)] = kHighsVarTypeInteger;
            }
        }
    }

    std::vector<std::vector<double>> tp(M, std::vector<double>(J, 0.0));
    for (int m = 0; m < M; ++m) {
        for (int j = 0; j < J; ++j) {
            for (int bs : supported_power2_batches(profiler, sc.models[m], dev_types[j])) {
                double lat = latency_or_zero(profiler, sc.models[m], dev_types[j], bs);
                if (lat > 0.0) tp[m][j] = std::max(tp[m][j], bs / lat);
            }
        }
    }

    std::vector<std::vector<double>> need(M, std::vector<double>(J, 0.0));
    for (int m = 0; m < M; ++m) {
        for (int j = 0; j < J; ++j) {
            if (tp[m][j] > 0.0) {
                need[m][j] = std::max(sc.model_rates[m] / tp[m][j], 1.0 / tp[m][j]);
            }
        }
    }

    for (int m = 0; m < M; ++m) {
        std::vector<std::pair<int, double>> row;
        for (int k = 0; k < G; ++k) row.push_back({col_x(m, k), 1.0});
        append_row(lp, row, 1.0, 1.0);
    }
    for (int j = 0; j < J; ++j) {
        std::vector<std::pair<int, double>> row;
        for (int k = 0; k < G; ++k) row.push_back({col_a(j, k), 1.0});
        append_row(lp, row, static_cast<double>(Wj[j]), static_cast<double>(Wj[j]));
    }
    for (int m = 0; m < M; ++m) {
        for (int j = 0; j < J; ++j) {
            for (int k = 0; k < G; ++k) {
                append_row(lp, {{col_q(m, j, k), 1.0},
                                {col_x(m, k), -static_cast<double>(Wj[j])}},
                           -kInf, 0.0);
            }
        }
    }
    for (int m = 0; m < M; ++m) {
        for (int j = 0; j < J; ++j) {
            for (int k = 0; k < G; ++k) {
                append_row(lp, {{col_q(m, j, k), 1.0},
                                {col_a(j, k), -1.0}},
                           -kInf, 0.0);
            }
        }
    }
    for (int m = 0; m < M; ++m) {
        for (int j = 0; j < J; ++j) {
            for (int k = 0; k < G; ++k) {
                append_row(lp, {{col_q(m, j, k), 1.0},
                                {col_a(j, k), -1.0},
                                {col_x(m, k), -static_cast<double>(Wj[j])}},
                           -static_cast<double>(Wj[j]), kInf);
            }
        }
    }
    for (int m = 0; m < M; ++m) {
        std::vector<std::pair<int, double>> row;
        for (int j = 0; j < J; ++j) {
            if (need[m][j] <= 0.0) continue;
            double coeff = 1.0 / need[m][j];
            for (int k = 0; k < G; ++k) row.push_back({col_q(m, j, k), coeff});
        }
        row.push_back({col_z, -1.0});
        append_row(lp, row, 0.0, kInf);
    }
    double group_lower = (G > M) ? 0.0 : 1.0;
    for (int k = 0; k < G; ++k) {
        std::vector<std::pair<int, double>> row;
        for (int m = 0; m < M; ++m) row.push_back({col_x(m, k), 1.0});
        append_row(lp, row, group_lower, kInf);
    }

    lp.num_row = static_cast<int>(lp.row_lower.size());
    lp.a_start.push_back(static_cast<HighsInt>(lp.a_index.size()));
    return lp;
}

struct Candidate {
    int model = 0;
    int worker = 0;
    int start_ms = 0;
    int finish_ms = 0;
    int batch_size = 0;
    int occ_start = 0;
    int occ_end = 0;
    std::vector<int> feasible_requests;
};

LpModel build_slo_oracle_ilp(const Options& opt,
                             const Profiler& profiler,
                             const Scenario& sc) {
    int M = static_cast<int>(sc.models.size());
    int W = static_cast<int>(sc.workers.size());
    int R = static_cast<int>(sc.requests.size());
    int start_slots = std::max(1, (opt.window_ms + opt.slot_ms - 1) / opt.slot_ms);
    int max_slo_ms = 500;
    int horizon_ms = opt.window_ms + max_slo_ms;
    int horizon_slots = std::max(1, (horizon_ms + opt.slot_ms - 1) / opt.slot_ms);

    std::vector<Candidate> candidates;
    candidates.reserve(static_cast<std::size_t>(M) * W * start_slots * 6);

    for (int m = 0; m < M; ++m) {
        for (int w = 0; w < W; ++w) {
            const auto& device = sc.workers[w].device_type;
            auto batches = supported_power2_batches(profiler, sc.models[m], device);
            for (int t = 0; t < start_slots; ++t) {
                int start_ms = t * opt.slot_ms;
                for (int bs : batches) {
                    double lat = latency_or_zero(profiler, sc.models[m], device, bs);
                    if (lat <= 0.0) continue;
                    int finish_ms = start_ms + static_cast<int>(std::ceil(lat));
                    if (finish_ms > horizon_ms) continue;

                    Candidate c;
                    c.model = m;
                    c.worker = w;
                    c.start_ms = start_ms;
                    c.finish_ms = finish_ms;
                    c.batch_size = bs;
                    c.occ_start = std::max(0, start_ms / opt.slot_ms);
                    c.occ_end = std::max(c.occ_start + 1,
                                         (finish_ms + opt.slot_ms - 1) / opt.slot_ms);
                    c.occ_end = std::min(c.occ_end, horizon_slots);
                    for (int r = 0; r < R; ++r) {
                        const auto& req = sc.requests[r];
                        if (req.model != m) continue;
                        if (req.arrival_ms > start_ms) continue;
                        if (finish_ms > req.arrival_ms + req.slo_ms) continue;
                        c.feasible_requests.push_back(r);
                    }
                    if (!c.feasible_requests.empty()) candidates.push_back(std::move(c));
                }
            }
        }
    }

    int num_x = static_cast<int>(candidates.size());
    int num_y = 0;
    for (const auto& c : candidates) {
        num_y += static_cast<int>(c.feasible_requests.size());
    }

    LpModel lp;
    lp.num_col = num_x + num_y;
    lp.col_cost.assign(lp.num_col, 0.0);
    lp.col_lower.assign(lp.num_col, 0.0);
    lp.col_upper.assign(lp.num_col, 1.0);
    lp.integrality.assign(lp.num_col, kHighsVarTypeInteger);

    int request_row_count = R;
    int batch_row_count = num_x;
    int occupancy_row_count = W * horizon_slots;
    lp.num_row = request_row_count + batch_row_count + occupancy_row_count;

    std::vector<std::vector<std::pair<int, double>>> rows(
        static_cast<std::size_t>(lp.num_row));
    lp.row_lower.assign(lp.num_row, -kInf);
    lp.row_upper.assign(lp.num_row, kInf);

    for (int r = 0; r < R; ++r) {
        lp.row_lower[r] = 0.0;
        lp.row_upper[r] = 1.0;
    }
    for (int c = 0; c < num_x; ++c) {
        int row = request_row_count + c;
        lp.row_lower[row] = -kInf;
        lp.row_upper[row] = 0.0;
        rows[row].push_back({c, -static_cast<double>(candidates[c].batch_size)});
    }
    for (int w = 0; w < W; ++w) {
        for (int h = 0; h < horizon_slots; ++h) {
            int row = request_row_count + batch_row_count + w * horizon_slots + h;
            lp.row_lower[row] = 0.0;
            lp.row_upper[row] = 1.0;
        }
    }

    int next_y = num_x;
    for (int c = 0; c < num_x; ++c) {
        const auto& cand = candidates[c];
        int batch_row = request_row_count + c;
        for (int occ = cand.occ_start; occ < cand.occ_end; ++occ) {
            int row = request_row_count + batch_row_count +
                cand.worker * horizon_slots + occ;
            rows[row].push_back({c, 1.0});
        }
        for (int r : cand.feasible_requests) {
            int y = next_y++;
            lp.col_cost[y] = -1.0;
            rows[r].push_back({y, 1.0});
            rows[batch_row].push_back({y, 1.0});
        }
    }

    lp.a_start.reserve(lp.num_row + 1);
    for (int row = 0; row < lp.num_row; ++row) {
        append_matrix_row(lp, rows[row]);
    }
    lp.a_start.push_back(static_cast<HighsInt>(lp.a_index.size()));
    return lp;
}

BenchmarkResult solve_lp(const LpModel& lp, double time_limit_sec) {
    BenchmarkResult result;
    result.variables = lp.num_col;
    result.constraints = lp.num_row;
    result.nonzeros = static_cast<int>(lp.a_value.size());

    auto solve_start = std::chrono::steady_clock::now();
    void* highs = Highs_create();
    Highs_setBoolOptionValue(highs, "output_flag", 0);
    Highs_setDoubleOptionValue(highs, "time_limit", time_limit_sec);
    Highs_setIntOptionValue(highs, "threads", 1);

    HighsInt pass_status = Highs_passLp(
        highs,
        static_cast<HighsInt>(lp.num_col),
        static_cast<HighsInt>(lp.num_row),
        static_cast<HighsInt>(lp.a_value.size()),
        kHighsMatrixFormatRowwise,
        kHighsObjSenseMinimize,
        0.0,
        lp.col_cost.data(),
        lp.col_lower.data(),
        lp.col_upper.data(),
        lp.row_lower.data(),
        lp.row_upper.data(),
        lp.a_start.data(),
        lp.a_index.data(),
        lp.a_value.data());

    if (pass_status != 0) {
        result.status = "PassError";
        Highs_destroy(highs);
        result.solve_ms = elapsed_ms(solve_start, std::chrono::steady_clock::now());
        return result;
    }

    if (lp.num_col > 0) {
        Highs_changeColsIntegralityByRange(
            highs,
            0,
            static_cast<HighsInt>(lp.num_col - 1),
            const_cast<HighsInt*>(lp.integrality.data()));
    }

    Highs_run(highs);
    HighsInt model_status = Highs_getModelStatus(highs);
    result.status = status_name(model_status);
    double raw_obj = Highs_getObjectiveValue(highs);
    if (std::isfinite(raw_obj)) result.objective = -raw_obj;

    Highs_destroy(highs);
    result.solve_ms = elapsed_ms(solve_start, std::chrono::steady_clock::now());
    return result;
}

BenchmarkResult run_benchmark(const Options& opt) {
    Profiler profiler;
    profiler.load(opt.profiler_path);
    ProfilerKeys keys = read_profiler_keys(opt.profiler_path);
    Scenario scenario = make_scenario(opt, keys);

    auto build_start = std::chrono::steady_clock::now();
    LpModel lp;
    if (opt.formulation == "slo") {
        lp = build_slo_oracle_ilp(opt, profiler, scenario);
    } else if (opt.formulation == "planner") {
        lp = build_planner_ilp(opt, profiler, scenario);
    } else {
        throw std::runtime_error("unknown formulation: " + opt.formulation);
    }
    auto build_end = std::chrono::steady_clock::now();

    BenchmarkResult result = solve_lp(lp, opt.time_limit_sec);
    result.build_ms = elapsed_ms(build_start, build_end);
    return result;
}

void print_header() {
    std::cout
        << "sweep,scale_value,formulation,M,W,R,window_ms,slot_ms,repetition,"
        << "variables,constraints,nonzeros,build_ms,solve_ms,total_ms,status,objective\n";
}

void print_result_row(const Options& opt, const BenchmarkResult& result) {
    std::cout << opt.sweep << ','
              << opt.scale_value << ','
              << (opt.formulation == "slo" ? "SloAwareOracle" : "CocoServePlanner") << ','
              << opt.model_count << ','
              << opt.worker_count << ','
              << opt.request_count << ','
              << opt.window_ms << ','
              << opt.slot_ms << ','
              << opt.repetition << ','
              << result.variables << ','
              << result.constraints << ','
              << result.nonzeros << ','
              << std::fixed << std::setprecision(3)
              << result.build_ms << ','
              << result.solve_ms << ','
              << (result.build_ms + result.solve_ms) << ','
              << result.status << ','
              << result.objective << '\n';
}

}  // namespace

int main(int argc, char** argv) {
    try {
        Options opt = parse_args(argc, argv);
        if (opt.csv_header) print_header();
        BenchmarkResult result = run_benchmark(opt);
        print_result_row(opt, result);
        return 0;
    } catch (const std::exception& ex) {
        std::cerr << "slo_ilp_scaling_benchmark: " << ex.what() << "\n";
        return 1;
    }
}
