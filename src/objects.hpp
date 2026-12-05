#pragma once

#include <cstdint>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <unordered_map>
#include <utility>

namespace tegra {

enum class ObjectKind : std::uint32_t {
    config = 1,
    context,
    surface,
    buffer,
    image,
};

// Each display owns independent typed registries. The high nibble separates
// kinds in the libva integer namespace. IDs are never recycled on a display.
template<class T, ObjectKind kind>
class ObjectRegistry {
public:
    using Id = std::uint32_t;

    ~ObjectRegistry() { close(); }

    Id insert(std::shared_ptr<T> object)
    {
        if (!object)
            throw std::invalid_argument("cannot register an absent VA object");
        std::lock_guard lock(mutex_);
        if (closed_)
            throw std::logic_error("VA registry is closed");
        if (serial_ == serial_mask)
            throw std::overflow_error("VA object ID namespace exhausted");
        const Id id = prefix | (serial_ + 1);
        // Keep the original reference through unlocking even if allocation fails.
        objects_.emplace(id, object);
        ++serial_;
        return id;
    }

    std::shared_ptr<T> lookup(Id id) const
    {
        if ((id & ~serial_mask) != prefix)
            return {};
        std::lock_guard lock(mutex_);
        const auto entry = objects_.find(id);
        return entry != objects_.end() ? entry->second : nullptr;
    }

    std::shared_ptr<T> remove(Id id)
    {
        if ((id & ~serial_mask) != prefix)
            return {};
        typename decltype(objects_)::node_type entry;
        {
            std::lock_guard lock(mutex_);
            entry = objects_.extract(id);
        }
        return entry ? std::move(entry.mapped()) : nullptr;
    }

    void close()
    {
        decltype(objects_) retired;
        {
            std::lock_guard lock(mutex_);
            closed_ = true;
            retired.swap(objects_);
        }
        // Destructors can block or notify another object. Run outside the lock.
    }

private:
    static constexpr Id serial_mask = 0x0fffffff;
    static constexpr Id prefix = static_cast<Id>(kind) << 28;
    static_assert(prefix > 0 && prefix < 0xf0000000);
    mutable std::mutex mutex_;
    std::unordered_map<Id, std::shared_ptr<T>> objects_;
    Id serial_ = 0;
    bool closed_ = false;
};

}  // namespace tegra
