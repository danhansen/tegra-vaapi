#pragma once

#include "vic.hpp"

#include <exception>
#include <functional>
#include <system_error>

namespace tegra {

// The serial worker retains the following encode job during speculative tiling.
struct NvencInputPreparation {
    bool ready = false;
    std::exception_ptr failure;
};

struct NvencNextInput {
    std::shared_ptr<GemBuffer> linear;
    NvencInputPreparation *result = nullptr;
    Nv12Layout layout{};
};

struct NvencInputPipeline {
    bool prepared;
    std::function<NvencNextInput()> next;
};

// Only preparation of the next input overlaps the current encode. The
// codec supplies its padded allocation and tile operation. Prediction and
// reconstruction remain serialized on the session worker.
template<class Slot>
class NvencInputSlots {
    std::unique_ptr<Slot> spare_;
    Slot *ready_ = nullptr;
    std::shared_ptr<GemBuffer> source_;

public:
    Slot *take(const NvencInputPipeline *pipeline, const std::shared_ptr<GemBuffer> &source)
    {
        auto *slot = pipeline && pipeline->prepared && source_ == source ? ready_ : nullptr;
        ready_ = nullptr;
        source_.reset();
        return slot;
    }

    void invalidate(Slot &slot)
    {
        if (ready_ == &slot) {
            ready_ = nullptr;
            source_.reset();
        }
    }

    template<class Allocate, class Tile>
    void prepare(const NvencNextInput &next, Slot &primary, Slot &current,
                 Allocate allocate, Tile tile) noexcept
    {
        if (!next.linear)
            return;
        try {
            if (!spare_) {
                try {
                    spare_ = allocate();
                } catch (const std::bad_alloc &) {
                    return;
                } catch (const std::system_error &error) {
                    if (error.code() == std::errc::not_enough_memory)
                        return;
                    throw;
                }
            }
            auto &dest = &current == &primary ? *spare_ : primary;
            tile(dest);
            source_ = next.linear;
            ready_ = &dest;
            next.result->ready = true;
        } catch (...) {
            // The producer must still reach its fence and report its own status.
            next.result->failure = std::current_exception();
        }
    }
};

inline NvencNextInput select_nvenc_input(const NvencInputPipeline *pipeline)
{
    auto next = pipeline ? pipeline->next() : NvencNextInput{};
    if (next.linear && !next.result)
        throw std::invalid_argument("missing NVENC input preparation state");
    return next;
}

} // namespace tegra
