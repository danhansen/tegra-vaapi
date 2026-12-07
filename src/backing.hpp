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
        bool reserved = false;
        bool poisoned = false;
    };

public:
    class Reservation {
    public:
        Reservation(Reservation &&) noexcept = default;
        Reservation &operator=(Reservation &&) = delete;

        ~Reservation()
        {
            if (!state_)
                return;
            std::lock_guard lock(state_->mutex);
            state_->reserved = false;
        }

        void poison()
        {
            std::lock_guard lock(state_->mutex);
            state_->poisoned = true;
        }

    private:
        friend class BackingAccess;

        explicit Reservation(std::shared_ptr<State> state) : state_(std::move(state))
        {
            std::lock_guard lock(state_->mutex);
            if (state_->poisoned)
                throw std::system_error(std::make_error_code(std::errc::state_not_recoverable));
            if (state_->reserved)
                throw std::system_error(std::make_error_code(std::errc::device_or_resource_busy));
            state_->reserved = true;
        }

        std::shared_ptr<State> state_;
    };

    bool poisoned() const
    {
        std::lock_guard lock(state_->mutex);
        return state_->poisoned;
    }

    Reservation reserve() const { return Reservation(state_); }
    bool shares_state(const BackingAccess &other) const { return state_ == other.state_; }

private:
    std::shared_ptr<State> state_ = std::make_shared<State>();
};

}  // namespace tegra
