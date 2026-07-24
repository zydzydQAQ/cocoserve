#pragma once

// ClockworkScheduler 已迁移至独立头文件；此文件保留为向后兼容层。
#include "cocoserve/controller/clockwork_scheduler.h"

namespace cocoserve {
namespace controller {

// 向后兼容别名（单元测试中可继续用 Scheduler）
using Scheduler = ClockworkScheduler;

} // namespace controller
} // namespace cocoserve
