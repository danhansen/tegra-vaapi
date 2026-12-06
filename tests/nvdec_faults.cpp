#include "nvdec_h264.hpp"
#include "nvdec_hevc.hpp"
#include "nvdec_vp9.hpp"

#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <map>
#include <stdexcept>

#include <sys/mman.h>
#include <unistd.h>

#define CHECK(expression) do { if (!(expression)) std::abort(); } while (false)

namespace {

enum class Outcome { success, failed_submit, timeout, no_status, macroblock_error, statistics_only };

class FakeDrm {
public:
    FakeDrm() : fd_(memfd_create("tegra-nvdec-test", MFD_CLOEXEC)) { CHECK(fd_ >= 0); }
    ~FakeDrm() { close(fd_); }

    std::shared_ptr<tegra::DrmDevice> device()
    {
        return std::make_shared<tegra::DrmDevice>(fd_, [this](auto request, auto *args) {
            return ioctl(request, args);
        });
    }

    bool last_job_mapped() const
    {
        for (const auto mapping : submitted_mappings_)
            if (!mappings_.count(mapping))
                return false;
        return !submitted_mappings_.empty();
    }

    bool empty() const { return mappings_.empty() && buffers_.empty() && !channel_ && !syncpoint_; }

    Outcome outcome = Outcome::success;
    unsigned submits = 0, waits = 0;

private:
    int ioctl(unsigned long request, void *data)
    {
        switch (request) {
        case DRM_IOCTL_VERSION:
            std::memcpy(static_cast<drm_version *>(data)->name, "tegra", sizeof("tegra"));
            return 0;
        case DRM_IOCTL_TEGRA_CHANNEL_OPEN: {
            auto &value = *static_cast<drm_tegra_channel_open *>(data);
            CHECK(value.host1x_class == 0xf0 && !channel_);
            channel_ = true;
            value.context = 1;
            value.version = 0x19;
            value.capabilities = DRM_TEGRA_CHANNEL_CAP_CACHE_COHERENT;
            return 0;
        }
        case DRM_IOCTL_TEGRA_CHANNEL_CLOSE:
            CHECK(static_cast<drm_tegra_channel_close *>(data)->context == 1 && channel_ && mappings_.empty());
            channel_ = false;
            return 0;
        case DRM_IOCTL_TEGRA_SYNCPOINT_ALLOCATE:
            CHECK(!syncpoint_);
            syncpoint_ = true;
            static_cast<drm_tegra_syncpoint_allocate *>(data)->id = 7;
            return 0;
        case DRM_IOCTL_TEGRA_SYNCPOINT_FREE:
            CHECK(static_cast<drm_tegra_syncpoint_free *>(data)->id == 7 && syncpoint_);
            syncpoint_ = false;
            return 0;
        case DRM_IOCTL_TEGRA_GEM_CREATE: {
            // memfd supplies actual shared CPU mappings. Only the DRM
            // commands and firmware report are simulated.
            constexpr std::size_t granule = 65536;
            auto &value = *static_cast<drm_tegra_gem_create *>(data);
            value.handle = ++next_handle_;
            buffers_[value.handle] = next_offset_;
            next_offset_ += (value.size + granule - 1) & ~(granule - 1);
            CHECK(ftruncate(fd_, next_offset_) == 0);
            return 0;
        }
        case DRM_IOCTL_TEGRA_GEM_MMAP: {
            auto &value = *static_cast<drm_tegra_gem_mmap *>(data);
            value.offset = buffers_.at(value.handle);
            return 0;
        }
        case DRM_IOCTL_GEM_CLOSE:
            CHECK(buffers_.erase(static_cast<drm_gem_close *>(data)->handle) == 1);
            return 0;
        case DRM_IOCTL_TEGRA_CHANNEL_MAP: {
            auto &value = *static_cast<drm_tegra_channel_map *>(data);
            CHECK(value.context == 1 && channel_);
            value.mapping = ++next_mapping_;
            mappings_[value.mapping] = buffers_.at(value.handle);
            return 0;
        }
        case DRM_IOCTL_TEGRA_CHANNEL_UNMAP:
            CHECK(mappings_.erase(static_cast<drm_tegra_channel_unmap *>(data)->mapping) == 1);
            return 0;
        case DRM_IOCTL_TEGRA_CHANNEL_SUBMIT:
            return submit(*static_cast<drm_tegra_channel_submit *>(data));
        case DRM_IOCTL_TEGRA_SYNCPOINT_WAIT: {
            auto &value = *static_cast<drm_tegra_syncpoint_wait *>(data);
            CHECK(value.id == 7 && value.threshold == submits);
            ++waits;
            if (outcome == Outcome::timeout) {
                errno = ETIMEDOUT;
                return -1;
            }
            value.value = value.threshold;
            return 0;
        }
        }
        std::abort();
    }

    int submit(drm_tegra_channel_submit &job)
    {
        CHECK(channel_ && syncpoint_ && job.context == 1 && job.num_cmds == 1 &&
              job.syncpt.id == 7 && job.syncpt.increments == 1);
        const auto *words = reinterpret_cast<const std::uint32_t *>(job.gather_data_ptr);
        const auto *relocs = reinterpret_cast<const drm_tegra_submit_buf *>(job.bufs_ptr);
        submitted_mappings_.clear();
        off_t status = -1;
        for (unsigned i = 0; i < job.num_bufs; ++i) {
            const auto &reloc = relocs[i];
            submitted_mappings_.push_back(reloc.mapping);
            const auto index = reloc.reloc.gather_offset_words;
            CHECK(index > 0 && index < job.gather_data_words);
            if (words[index - 1] == 0x424 / 4)
                status = mappings_.at(reloc.mapping) + reloc.reloc.target_offset;
        }
        CHECK(status >= 0);
        ++submits;
        if (outcome == Outcome::failed_submit) {
            // The kernel may already have accepted the job when copying
            // the returned threshold back to userspace fails.
            errno = EFAULT;
            return -1;
        }
        job.syncpt.value = submits;
        if (outcome == Outcome::success || outcome == Outcome::macroblock_error ||
            outcome == Outcome::statistics_only) {
            std::array<unsigned char, 64> report{};
            if (outcome == Outcome::statistics_only) {
                report[24] = 1;
            } else {
                report[0] = 300 & 255;
                report[1] = 300 >> 8;
                report[4] = outcome == Outcome::macroblock_error ? 1 : 0;
                report[8] = 1;
                report[16] = 1200 & 255;
                report[17] = 1200 >> 8;
            }
            CHECK(pwrite(fd_, report.data(), report.size(), status) == static_cast<ssize_t>(report.size()));
        }
        return 0;
    }

    int fd_;
    off_t next_offset_ = 0;
    bool channel_ = false, syncpoint_ = false;
    std::uint32_t next_handle_ = 0, next_mapping_ = 0;
    std::map<std::uint32_t, off_t> buffers_, mappings_;
    std::vector<std::uint32_t> submitted_mappings_;
};

class BitWriter {
public:
    void push(unsigned value, unsigned bits)
    {
        while (bits--) {
            if (!position_)
                bytes.push_back(std::byte{0});
            bytes.back() |= static_cast<std::byte>(((value >> bits) & 1) << (7 - position_));
            position_ = (position_ + 1) % 8;
        }
    }

    std::vector<std::byte> bytes;

private:
    unsigned position_ = 0;
};

std::vector<std::byte> vp9_packet(bool key)
{
    BitWriter out;
    out.push(key ? 0x82 : 0x86, 8); // Profile 0, visible picture.
    if (key) {
        out.push(0x498342, 24);
        out.push(0, 4);
        out.push(319, 16);
        out.push(239, 16);
    } else {
        out.push(0, 2); // No context reset.
        out.push(1, 8); // Refresh slot zero.
        out.push(0, 12); // LAST, GOLDEN and ALTREF all alias slot zero.
        out.push(1, 1); // Use LAST dimensions.
    }
    out.push(0, 1); // Default render size.
    if (!key)
        out.push(1, 2); // No high precision, switchable filter.
    out.push(3, 2); // Refresh, frame-parallel.
    out.push(0, 2 + 6 + 3 + 1); // Context zero and filter disabled.
    out.push(40, 8);
    out.push(0, 3 + 1 + 1); // Quantizer deltas, segmentation, tile rows.
    out.push(16, 16);
    out.bytes.resize(out.bytes.size() + 16);
    out.bytes.push_back(std::byte{0x80}); // Tile payload is opaque to the test transport.
    return out.bytes;
}

template<class Error, class Run>
void reject(Run run)
{
    try {
        run();
        std::abort();
    } catch (const Error &) {}
}

void check_vp9(Outcome failure)
{
    FakeDrm fake;
    {
        auto device = fake.device();
        tegra::NvdecVp9 decoder(device);
        const auto key = vp9_packet(true);
        const auto inter = vp9_packet(false);
        const auto first = decoder.decode(key);
        CHECK(first.size() == 1 && !first.front().poisoned());

        fake.outcome = failure;
        reject<std::runtime_error>([&] { decoder.decode(inter); });
        CHECK(fake.submits == 2);
        fake.outcome = Outcome::success;
        if (failure == Outcome::macroblock_error || failure == Outcome::statistics_only) {
            CHECK(!first.front().poisoned());
            reject<std::invalid_argument>([&] { decoder.decode(inter); });
            CHECK(decoder.decode(key).size() == 1 && fake.submits == 3);
        } else {
            CHECK(fake.last_job_mapped());
            CHECK(first.front().poisoned());
            reject<std::logic_error>([&] { decoder.decode(key); });
            CHECK(fake.submits == 2);
            CHECK(fake.waits == (failure == Outcome::failed_submit ? 1 : 2));
        }
    }
    CHECK(fake.empty());
}

void check_h264()
{
    const auto stream = [](std::byte nal) {
        const std::array header{nal, std::byte{0x80}};
        tegra::H264Slices slices(64, 2);
        slices.append(tegra::SlicePiece::complete, header.data(), header.size(), 0, header.size());
        return slices.finish();
    };
    FakeDrm fake;
    {
        tegra::NvdecH264 decoder(fake.device(), 2, 320, 240);
        const auto first = decoder.decode(stream(std::byte{0x65}), {});
        CHECK(first.macroblocks == 300 && !first.pixels->poisoned());
        tegra::H264Picture predictive;
        predictive.id = 2;
        predictive.idr = false;
        predictive.frame_number = 1;
        predictive.refs.push_back({1, first.pixels, 0, 0, 0, false});
        fake.outcome = Outcome::no_status;
        reject<std::runtime_error>([&] { decoder.decode(stream(std::byte{0x41}), predictive); });
        CHECK(first.pixels->poisoned() && fake.last_job_mapped() && decoder.requires_reset());
        CHECK(fake.submits == 2 && fake.waits == 2);
    }
    CHECK(fake.empty());
}

void check_hevc(Outcome failure)
{
    const std::vector<std::byte> idr{
        std::byte{0}, std::byte{0}, std::byte{0}, std::byte{1},
        std::byte{0x26}, std::byte{1}, std::byte{0xac}, std::byte{0x80}};
    BitWriter inter;
    inter.bytes = {std::byte{0}, std::byte{0}, std::byte{0}, std::byte{1}, std::byte{2}, std::byte{1}};
    inter.push(0b11010, 5); // First slice, PPS zero and P slice.
    inter.push(1, 8); // POC 1.
    inter.push(0, 1); // Explicit short-term RPS.
    inter.push(0b010111, 6); // One used negative ref at POC - 1, no positive ref.
    inter.bytes.push_back(std::byte{0x80});

    FakeDrm fake;
    {
        tegra::HevcSequence sequence;
        sequence.width = 320;
        sequence.height = 240;
        tegra::NvdecHevc decoder(fake.device(), 8, sequence.width, sequence.height);
        const auto first = decoder.decode_idr(sequence, idr);
        CHECK(first.intra_blocks == 1200 && !first.pixels->poisoned() && !decoder.requires_reset());
        fake.outcome = failure;
        const tegra::HevcPicture predictive{2, 1, false, true, {1}};
        reject<std::runtime_error>([&] { decoder.decode(sequence, predictive, inter.bytes); });
        CHECK(first.pixels->poisoned() == (failure == Outcome::no_status));
        CHECK(fake.last_job_mapped() && decoder.requires_reset());
        reject<std::logic_error>([&] { decoder.decode_idr(sequence, idr); });
        CHECK(fake.submits == 2 && fake.waits == 2);
    }
    CHECK(fake.empty());
}

}  // namespace

int main()
{
    check_vp9(Outcome::failed_submit);
    check_vp9(Outcome::timeout);
    check_vp9(Outcome::no_status);
    check_vp9(Outcome::macroblock_error);
    check_vp9(Outcome::statistics_only);
    check_h264();
    check_hevc(Outcome::macroblock_error);
    check_hevc(Outcome::no_status);
}
