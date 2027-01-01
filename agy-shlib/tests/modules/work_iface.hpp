#pragma once
#include <cstdint>
#include <exception>

namespace work {
// The library owns this class: the app derives from it.
class Job {
public:
    virtual ~Job();
    virtual int32_t compute(int32_t x) = 0;
};
// The library throws this, the app catches it.
class TooBig : public std::exception {
public:
    explicit TooBig(int32_t v) noexcept;
    ~TooBig() noexcept override;
    const char* what() const noexcept override;
    int32_t value() const noexcept { return value_; }
private:
    int32_t value_;
};
int32_t run_all(Job& job, const int32_t* in, uint32_t n);  // in the library
int32_t app_limit();                                       // in the APP
uint32_t calls();                                          // in the library
}
