#include "datazoo/link/core/clock.hpp"

#include <chrono>

namespace datazoo::link::core {

int64_t SystemClock::now_ms() const {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

std::shared_ptr<IClock> make_system_clock() {
    return std::make_shared<SystemClock>();
}

}  // namespace datazoo::link::core
