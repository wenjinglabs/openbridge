#pragma once
#include "process.hpp"

namespace ob::art {
// Each ART library owns one report. A missing OS facility must never prevent
// loading or running the guest. The report is not an input to the runtime.
class Metrics final {
public:
    Metrics() = default;
    Metrics(const Metrics&) = delete;
    Metrics& operator=(const Metrics&) = delete;
    ~Metrics();
    void start(GuestProcess& process, const GuestProcess::Stats& stats,
               std::string_view file, bool apk);
private:
    struct Page;
    Page* page_{};
    int fd_ = -1;
    std::atomic<U64>* command_{};
    int command_fd_ = -1;
};
} // namespace ob::art
