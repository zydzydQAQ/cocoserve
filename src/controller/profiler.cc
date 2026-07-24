#include "cocoserve/controller/profiler.h"

#include <fstream>
#include <sstream>
#include <algorithm>
#include <set>

namespace cocoserve {
namespace controller {

void Profiler::load(const std::string& csv_path) {
    std::ifstream f(csv_path);
    if (!f.is_open()) {
        throw std::runtime_error("Profiler: cannot open " + csv_path);
    }

    std::string line;
    bool first = true;
    int lineno = 0;
    while (std::getline(f, line)) {
        ++lineno;
        if (first) { first = false; continue; } // skip header
        if (line.empty() || line[0] == '#') continue;

        std::istringstream ss(line);
        std::string model, device_type, bs_str, lat_str;
        if (!std::getline(ss, model, ',')       ||
            !std::getline(ss, device_type, ',') ||
            !std::getline(ss, bs_str, ',')      ||
            !std::getline(ss, lat_str, ',')) {
            throw std::runtime_error(
                "Profiler: bad CSV at line " + std::to_string(lineno));
        }
        int    batch_size = std::stoi(bs_str);
        double latency_ms = std::stod(lat_str);
        table_[{model, device_type, batch_size}] = latency_ms;
    }
}

double Profiler::get_latency(const std::string& model,
                              const std::string& device_type,
                              int batch_size) const {
    auto it = table_.find({model, device_type, batch_size});
    if (it == table_.end()) {
        throw std::out_of_range(
            "Profiler: no entry for " + model + "/" + device_type +
            "/" + std::to_string(batch_size));
    }
    return it->second;
}

std::vector<int> Profiler::supported_batch_sizes(const std::string& model,
                                                  const std::string& device_type) const {
    std::set<int> sizes;
    for (auto& kv : table_) {
        if (kv.first.model == model && kv.first.device_type == device_type) {
            sizes.insert(kv.first.batch_size);
        }
    }
    return {sizes.begin(), sizes.end()};
}

} // namespace controller
} // namespace cocoserve
