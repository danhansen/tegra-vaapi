#pragma once

#include <memory>
#include <mutex>
#include <system_error>

namespace tegra {

// A backing is exclusively reserved for one CPU caller or one engine job.
// Reserve without blocking so acquiring a second buffer cannot deadlock.
class BackingAccess {
    struct State {
        std::mutex mutex;
        bool poisoned = false;
    };

public:
    class Reservation {
    public:
        Reservation(Reservation &&) noexcept = default;
        Reservation &operator=(Reservation &&) = delete;

        void poison() { state_->poisoned = true; }

    private:
        friend class BackingAccess;

        explicit Reservation(std::shared_ptr<State> state)
            : state_(std::move(state)), lock_(state_->mutex, std::try_to_lock)
        {
            if (!lock_.owns_lock())
                throw std::system_error(std::make_error_code(std::errc::device_or_resource_busy));
            if (state_->poisoned)
                throw std::system_error(std::make_error_code(std::errc::state_not_recoverable));
        }

        std::shared_ptr<State> state_;
        std::unique_lock<std::mutex> lock_;
    };

    Reservation reserve() const { return Reservation(state_); }

private:
    std::shared_ptr<State> state_ = std::make_shared<State>();
};

}  // namespace tegra
