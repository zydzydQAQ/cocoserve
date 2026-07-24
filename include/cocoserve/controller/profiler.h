#pragma once

#include <string>
#include <vector>
#include <unordered_map>
#include <stdexcept>
#include <cstdint>

namespace cocoserve {
namespace controller {

/**
 * Profiler 加载 <model, device_type, batch_size> -> latency_ms 映射表。
 * CSV 格式（含表头）：
 *   model,device_type,batch_size,latency_ms
 *   alexnet,mlu100,1,5.2
 */
class Profiler {
public:
    Profiler() = default;

    /** 从 CSV 文件加载；文件不存在或格式错误则抛出 std::runtime_error */
    void load(const std::string& csv_path);

    /**
     * 查询延迟(ms)。
     * 若 key 不存在则抛出 std::out_of_range。
     */
    double get_latency(const std::string& model,
                       const std::string& device_type,
                       int batch_size) const;

    /** 返回给定 model+device_type 下所有支持的 batch size（升序） */
    std::vector<int> supported_batch_sizes(const std::string& model,
                                           const std::string& device_type) const;

    bool empty() const { return table_.empty(); }
    std::size_t size() const { return table_.size(); }

private:
    struct Key {
        std::string model;
        std::string device_type;
        int         batch_size;
        bool operator==(const Key& o) const {
            return model == o.model
                && device_type == o.device_type
                && batch_size  == o.batch_size;
        }
    };
    struct KeyHash {
        std::size_t operator()(const Key& k) const {
            std::size_t h = std::hash<std::string>{}(k.model);
            h ^= std::hash<std::string>{}(k.device_type) + 0x9e3779b9 + (h << 6) + (h >> 2);
            h ^= std::hash<int>{}(k.batch_size)          + 0x9e3779b9 + (h << 6) + (h >> 2);
            return h;
        }
    };

    std::unordered_map<Key, double, KeyHash> table_;
};

} // namespace controller
} // namespace cocoserve
