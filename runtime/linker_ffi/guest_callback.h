#pragma once

#include "guest_abi.h"

#include <coroutine>
#include <exception>
#include <utility>

namespace wa::dbt {

// Host routines can suspend at a guest callback while the scheduler runs its
// guest stack. The coroutine retains only the state of the host routine.
class GuestCallback {
  public:
    struct promise_type;
    using Handle = std::coroutine_handle<promise_type>;

    struct Call {
        uint64_t entry;
        std::span<const uint64_t> args{};
        uint64_t result = 0;
        int32_t status = WA_OK;

        bool await_ready() const noexcept { return false; }
        void await_suspend(Handle handle) noexcept;
        uint64_t await_resume() const {
            CheckGuest(status);
            return result;
        }
    };

    struct promise_type {
        Call* call = nullptr;
        uint64_t result = 0;
        std::exception_ptr error;

        GuestCallback get_return_object() { return GuestCallback(Handle::from_promise(*this)); }
        std::suspend_always initial_suspend() const noexcept { return {}; }
        std::suspend_always final_suspend() const noexcept { return {}; }
        void return_value(uint64_t value) noexcept { result = value; }
        void unhandled_exception() noexcept { error = std::current_exception(); }
    };

    GuestCallback() = default;
    GuestCallback(GuestCallback&& other) noexcept : handle_(std::exchange(other.handle_, {})) {}
    GuestCallback& operator=(GuestCallback&& other) noexcept {
        std::swap(handle_, other.handle_);
        return *this;
    }
    ~GuestCallback() { if (handle_) handle_.destroy(); }

    Call* Resume() {
        auto& promise = handle_.promise();
        promise.call = nullptr;
        handle_.resume();
        if (promise.error) std::rethrow_exception(promise.error);
        return promise.call;
    }
    uint64_t Result() const { return handle_.promise().result; }

  private:
    explicit GuestCallback(Handle handle) : handle_(handle) {}
    Handle handle_{};
};

inline void GuestCallback::Call::await_suspend(Handle handle) noexcept { handle.promise().call = this; }

void InvokeGuestCallback(wa_host_call_ctx_t& ctx, GuestCallback (*routine)(wa_host_call_ctx_t));

} // namespace wa::dbt
