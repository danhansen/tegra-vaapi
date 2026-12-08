#include "fake_nvdec.hpp"
#include "vic.hpp"

#include <stdexcept>
#include <string_view>
#include <system_error>
#include <vector>

namespace {

using namespace tegra::test;

constexpr tegra::Nv12Layout layout{64, 32, 256};

void check_poisoned(const std::shared_ptr<tegra::GemBuffer> &buffer)
{
    CHECK(buffer->poisoned());
    try {
        buffer->map_cpu(tegra::GemBuffer::CpuAccess::read);
        std::abort();
    } catch (const std::system_error &error) {
        CHECK(error.code() == std::errc::state_not_recoverable);
    }
}

void check_unresolved_copy(Outcome failure, bool split)
{
    FakeDrm fake;
    const auto device = fake.device();
    std::vector<std::shared_ptr<tegra::GemBuffer>> backings;
    for (unsigned plane = 0; plane < (split ? 4U : 2U); ++plane)
        backings.push_back(std::make_shared<tegra::GemBuffer>(device, layout.size()));
    std::vector<std::weak_ptr<tegra::GemBuffer>> lifetimes(backings.begin(), backings.end());
    const auto copy = [&](tegra::Vic42 &vic) {
        if (split)
            vic.blit_linear_420({layout, backings[0], backings[2], layout.stride},
                                {layout, backings[1], backings[3], layout.stride},
                                tegra::Pixel420::nv12, tegra::Pixel420::nv12);
        else
            vic.blit_nv12(backings[0], layout, backings[1], layout);
    };

    std::shared_ptr<tegra::GemBuffer> retained_source;
    {
        tegra::Vic42 vic(device);
        fake.outcome = failure;
        try {
            copy(vic);
            std::abort();
        } catch (const std::system_error &error) {
            CHECK(failure == Outcome::failed_submit && error.code() == std::errc::bad_address);
        } catch (const std::runtime_error &error) {
            CHECK(failure == Outcome::timeout && std::string_view(error.what()) == "VIC completion timed out");
        }

        CHECK(fake.vic_submits == 1 && fake.waits == unsigned(failure == Outcome::timeout));
        CHECK(fake.last_job_mapped());
        for (const auto &buffer : backings)
            check_poisoned(buffer);
        backings.clear();
        for (const auto &lifetime : lifetimes)
            CHECK(!lifetime.expired());
        retained_source = lifetimes.front().lock();

        fake.outcome = Outcome::success;
        auto next_source = std::make_shared<tegra::GemBuffer>(device, layout.size());
        auto next_destination = std::make_shared<tegra::GemBuffer>(device, layout.size());
        try {
            vic.blit_nv12(next_source, layout, next_destination, layout);
            std::abort();
        } catch (const std::logic_error &error) {
            CHECK(std::string_view(error.what()) == "VIC session has an unresolved job");
        }
        CHECK(fake.vic_submits == 1 && fake.last_job_mapped());
        CHECK(!next_source->poisoned() && !next_destination->poisoned());

        tegra::Vic42 replacement(device);
        replacement.blit_nv12(next_source, layout, next_destination, layout);
        CHECK(fake.vic_submits == 2 && fake.waits == 1 + unsigned(failure == Outcome::timeout));
    }

    check_poisoned(retained_source);
    {
        tegra::Vic42 replacement(device);
        auto destination = std::make_shared<tegra::GemBuffer>(device, layout.size());
        try {
            replacement.blit_nv12(retained_source, layout, destination, layout);
            std::abort();
        } catch (const std::system_error &error) {
            CHECK(error.code() == std::errc::state_not_recoverable);
        }
        CHECK(fake.vic_submits == 2 && !destination->poisoned());
    }
    retained_source.reset();
    for (const auto &lifetime : lifetimes)
        CHECK(lifetime.expired());
    CHECK(fake.empty());
}

void check_presubmit_retry()
{
    FakeDrm fake;
    const auto device = fake.device();
    {
        tegra::Vic42 vic(device);
        auto source = std::make_shared<tegra::GemBuffer>(device, layout.size());
        auto destination = std::make_shared<tegra::GemBuffer>(device, layout.size());
        fake.fail_acquisition(DRM_IOCTL_TEGRA_CHANNEL_MAP, 2);
        try {
            vic.blit_nv12(source, layout, destination, layout);
            std::abort();
        } catch (const std::system_error &error) {
            CHECK(error.code() == std::errc::not_enough_memory);
        }
        CHECK(!source->poisoned() && !destination->poisoned());
        CHECK(fake.submits == 0 && fake.waits == 0);
        vic.blit_nv12(source, layout, destination, layout);
        CHECK(fake.vic_submits == 1 && fake.waits == 1);
    }
    CHECK(fake.empty());
}

}  // namespace

int main()
{
    check_unresolved_copy(Outcome::timeout, true);
    check_unresolved_copy(Outcome::failed_submit, false);
    check_presubmit_retry();
}
