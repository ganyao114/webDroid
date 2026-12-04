#pragma once

#include <chrono>
#include <cstdint>
#include <utility>

namespace wa::dbt {

// A resumable guest trap can leave the host stack and retry at the same PC.
// Only its foreground owner may run the host continuation.
struct ResumableHostCall {
    using TimePoint = std::chrono::steady_clock::time_point;

    struct Wakeup {
        void* owner;
        uint64_t thread;
        void (*signal)(void*, uint64_t);

        void Signal() const { signal(owner, thread); }
    };

    struct Parked {};

    Wakeup wakeup;
    void (*arm)(void*, TimePoint);
    TimePoint turn_end;
    bool can_park = true;

    [[noreturn]] void ParkUntil(TimePoint deadline) const {
        arm(wakeup.owner, deadline);
        throw Parked{};
    }

    static const ResumableHostCall* Current() { return current_; }

    class Scope {
      public:
        explicit Scope(const ResumableHostCall* call) : previous_(std::exchange(current_, call)) {}
        ~Scope() { current_ = previous_; }
        Scope(const Scope&) = delete;
        Scope& operator=(const Scope&) = delete;

      private:
        const ResumableHostCall* previous_;
    };

  private:
    static inline thread_local const ResumableHostCall* current_ = nullptr;
};

} // namespace wa::dbt
