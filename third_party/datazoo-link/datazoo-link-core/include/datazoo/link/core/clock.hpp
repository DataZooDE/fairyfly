#pragma once

#include <cstdint>
#include <memory>

namespace datazoo::link::core {

class IClock {
public:
    virtual ~IClock() = default;
    virtual int64_t now_ms() const = 0;
    virtual int64_t now_s() const { return now_ms() / 1000; }
};

class SystemClock final : public IClock {
public:
    int64_t now_ms() const override;
};

std::shared_ptr<IClock> make_system_clock();

}  // namespace datazoo::link::core
