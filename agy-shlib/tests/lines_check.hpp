#pragma once
/**
 * @file lines_check.hpp
 * @brief Checks what several app_lines print at the same time (PC, QEMU and board).
 *
 * Every line on the console must begin with "[pid app_lines] ", and each app must have
 * all its text there: as many ends of lines as it printed, and the same letters as the others.
 */
#include "modules/lines_format.hpp"

#include <cstdint>
#include <cstring>

namespace agy {

class lines_check {
public:
    void feed(const char* s, uint32_t n) noexcept {
        total_ += n;
        for (uint32_t i = 0u; i < n; ++i) {
            if (s[i] != '\n') {
                if (len_ < sizeof(line_)) line_[len_++] = s[i]; else ++bad_;
                continue;
            }
            end_line();
            len_ = 0u;
        }
    }
    uint32_t total() const noexcept { return total_; }
    /// `apps` copies of app_lines, and nothing else.
    bool good(uint32_t apps) const noexcept {
        if (bad_ != 0u || len_ != 0u || count_ != apps) return false;
        for (uint32_t i = 0u; i < count_; ++i) {
            if (a_[i].ends != static_cast<uint32_t>(lines_format::kLines) || a_[i].sum != a_[0].sum) return false;
        }
        return true;
    }

private:
    struct app { uint32_t pid, ends, sum; };
    void end_line() noexcept {
        static constexpr char kName[] = " app_lines] ";
        uint32_t at = 1u, pid = 0u;
        if (len_ == 0u || line_[0] != '[') { ++bad_; return; }
        while (at < len_ && line_[at] >= '0' && line_[at] <= '9') pid = pid * 10u + static_cast<uint32_t>(line_[at++] - '0');
        if (pid == 0u || len_ - at < sizeof(kName) - 1u || std::memcmp(line_ + at, kName, sizeof(kName) - 1u) != 0) { ++bad_; return; }
        at += sizeof(kName) - 1u;
        app* a = nullptr;
        for (uint32_t i = 0u; i < count_ && !a; ++i) if (a_[i].pid == pid) a = &a_[i];
        if (!a) {
            if (count_ == sizeof(a_) / sizeof(a_[0])) { ++bad_; return; }
            a = &a_[count_++];
            *a = app{pid, 0u, 0u};
        }
        if (len_ - at >= 4u && std::memcmp(line_ + len_ - 4u, " end", 4u) == 0) ++a->ends;
        for (; at < len_; ++at) a->sum += static_cast<uint8_t>(line_[at]);
    }
    app      a_[8]{};
    uint32_t count_{0u}, bad_{0u}, total_{0u}, len_{0u};
    char     line_[400];
};

} // namespace agy
