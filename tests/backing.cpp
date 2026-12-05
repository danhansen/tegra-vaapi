#include "backing.hpp"

#include <cstdlib>
#include <thread>

#define CHECK(expr) do { if (!(expr)) std::abort(); } while (false)

int main()
{
    tegra::BackingAccess backing;
    const auto alias = backing;
    {
        auto reservation = backing.reserve();
        try {
            backing.reserve();
            std::abort();
        } catch (const std::system_error &error) {
            CHECK(error.code() == std::errc::device_or_resource_busy);
        }
        std::thread contender([&] {
            try {
                alias.reserve();
                std::abort();
            } catch (const std::system_error &error) {
                CHECK(error.code() == std::errc::device_or_resource_busy);
            }
        });
        contender.join();
    }
    {
        auto reservation = backing.reserve();
        std::thread retire([held = std::move(reservation)] {});
        retire.join();
    }
    {
        auto reservation = alias.reserve();
        reservation.poison();
    }
    try {
        backing.reserve();
        std::abort();
    } catch (const std::system_error &error) {
        CHECK(error.code() == std::errc::state_not_recoverable);
    }
}
