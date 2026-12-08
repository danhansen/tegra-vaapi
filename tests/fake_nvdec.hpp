#pragma once

#include "gem.hpp"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <optional>
#include <utility>

#include <sys/mman.h>
#include <unistd.h>

#define CHECK(expression) do { \
    if (!(expression)) { \
        std::fprintf(stderr, "%s:%d: check failed: %s\n", __FILE__, __LINE__, #expression); \
        std::abort(); \
    } \
} while (false)

namespace tegra::test {

enum class Outcome {
    success, failed_submit, timeout, no_status, macroblock_error,
    firmware_error_only, statistics_only, short_jpeg_scan
};

class FakeDrm {
public:
    explicit FakeDrm(bool enable_nvjpg = false)
        : fd_(memfd_create("tegra-drm-test", MFD_CLOEXEC)), nvjpg_enabled_(enable_nvjpg) { CHECK(fd_ >= 0); }
    ~FakeDrm() { close(fd_); }

    std::shared_ptr<tegra::DrmDevice> device()
    {
        return std::make_shared<tegra::DrmDevice>(fd_, [this](auto request, auto *args) {
            return ioctl(request, args);
        });
    }

    void set_hevc_slices(std::vector<std::byte> idr, std::vector<std::byte> predicted)
    {
        std::lock_guard lock(mutex_);
        hevc_idr_ = std::move(idr);
        hevc_predicted_ = std::move(predicted);
    }

    struct Binding {
        std::uint32_t method, mapping, flags, shift, permissions;
        std::uint64_t offset;
        off_t backing_offset;
    };

    Binding binding(unsigned method) const
    {
        std::lock_guard lock(mutex_);
        return binding_locked(method);
    }

    std::size_t backing_size(unsigned method) const
    {
        std::lock_guard lock(mutex_);
        return mappings_.at(binding_locked(method).mapping).buffer.bytes;
    }

    unsigned method_value(unsigned method) const
    {
        std::lock_guard lock(mutex_);
        for (std::size_t i = 0; i + 2 < submitted_words_.size(); ++i)
            if (submitted_words_[i] == 0x10100002 && submitted_words_[i + 1] == method / 4)
                return submitted_words_[i + 2];
        std::abort();
    }

    std::vector<std::byte> read_binding(unsigned method, std::size_t bytes) const
    {
        std::lock_guard lock(mutex_);
        const auto binding = binding_locked(method);
        const auto offset = checked_offset(binding, 0, bytes);
        std::vector<std::byte> data(bytes);
        CHECK(pread(fd_, data.data(), data.size(), offset) == static_cast<ssize_t>(data.size()));
        return data;
    }

    void write_binding_byte(unsigned method, std::size_t relative, std::byte value)
    {
        std::lock_guard lock(mutex_);
        const auto binding = binding_locked(method);
        const auto offset = checked_offset(binding, relative, 1);
        CHECK(pwrite(fd_, &value, 1, offset) == 1);
    }

    std::array<unsigned char, 2> jpeg_quantizers() const
    {
        std::lock_guard lock(mutex_);
        return jpeg_quantizers_;
    }

    bool binding_mapped(unsigned method) const
    {
        std::lock_guard lock(mutex_);
        return mappings_.count(binding_locked(method).mapping) != 0;
    }

    bool last_job_mapped() const
    {
        std::lock_guard lock(mutex_);
        for (const auto &binding : submitted_bindings_)
            if (!mappings_.count(binding.mapping))
                return false;
        return !submitted_bindings_.empty();
    }

    bool last_job_unmapped() const
    {
        std::lock_guard lock(mutex_);
        return !submitted_bindings_.empty() &&
            std::none_of(submitted_bindings_.begin(), submitted_bindings_.end(),
                         [&](const auto &binding) { return mappings_.count(binding.mapping); });
    }

    bool empty() const
    {
        std::lock_guard lock(mutex_);
        return mappings_.empty() && buffers_.empty() && channels_.empty() && syncpoints_.empty();
    }

    void fail_acquisition(unsigned long request, unsigned occurrence)
    {
        CHECK((request == DRM_IOCTL_TEGRA_SYNCPOINT_ALLOCATE || request == DRM_IOCTL_TEGRA_CHANNEL_MAP) &&
              occurrence > 0);
        std::lock_guard lock(mutex_);
        failed_request_ = request;
        failure_countdown_ = occurrence;
    }

    void hold_wait(unsigned submission)
    {
        std::lock_guard lock(mutex_);
        held_ = submission;
        paused_ = false;
    }

    void await_held_wait()
    {
        std::unique_lock lock(mutex_);
        CHECK(condition_.wait_for(lock, std::chrono::seconds(5), [&] { return paused_; }));
    }

    void release_wait(unsigned next = 0)
    {
        std::lock_guard lock(mutex_);
        CHECK(!next || next > held_);
        held_ = next;
        paused_ = false;
        condition_.notify_all();
    }

    void fail_next_vic(Outcome failure) { vic_outcome_ = failure; }
    void fail_next_nvdec(Outcome failure) { nvdec_outcome_ = failure; }
    void fail_next_nvenc(Outcome failure) { nvenc_outcome_ = failure; }

    std::atomic<Outcome> outcome{Outcome::success};
    std::atomic<unsigned> submits{0}, waits{0}, nvdec_submits{0}, vic_submits{0}, early_vic_waits{0};

private:
    Binding binding_locked(unsigned method) const
    {
        const auto found = std::find_if(submitted_bindings_.begin(), submitted_bindings_.end(),
                                       [method](const auto &entry) { return entry.method == method; });
        CHECK(found != submitted_bindings_.end());
        return *found;
    }

    off_t checked_offset(const Binding &binding, std::size_t relative, std::size_t length) const
    {
        const auto &mapping = mappings_.at(binding.mapping);
        CHECK(binding.offset <= mapping.buffer.bytes && relative <= mapping.buffer.bytes - binding.offset &&
              length <= mapping.buffer.bytes - binding.offset - relative);
        return mapping.buffer.offset + static_cast<off_t>(binding.offset + relative);
    }

    int ioctl(unsigned long request, void *data)
    {
        std::unique_lock lock(mutex_);
        if (request == failed_request_ && --failure_countdown_ == 0) {
            failed_request_ = 0;
            errno = ENOMEM;
            return -1;
        }
        switch (request) {
        case DRM_IOCTL_VERSION:
            std::memcpy(static_cast<drm_version *>(data)->name, "tegra", sizeof("tegra"));
            return 0;
        case DRM_IOCTL_TEGRA_CHANNEL_OPEN: {
            auto &value = *static_cast<drm_tegra_channel_open *>(data);
            if (value.host1x_class == 0x22 || value.host1x_class == 0xf5 || (value.host1x_class == 0xc0 && !nvjpg_enabled_)) {
                errno = ENODEV;
                return -1;
            }
            CHECK(value.host1x_class == 0xf0 || value.host1x_class == 0x21 ||
                  value.host1x_class == 0x5d || value.host1x_class == 0xc0);
            value.context = ++next_channel_;
            channels_[value.context] = value.host1x_class;
            value.version = 0x19;
            value.capabilities = DRM_TEGRA_CHANNEL_CAP_CACHE_COHERENT;
            return 0;
        }
        case DRM_IOCTL_TEGRA_CHANNEL_CLOSE: {
            const auto context = static_cast<drm_tegra_channel_close *>(data)->context;
            for (const auto &record : mappings_)
                CHECK(record.second.context != context);
            CHECK(channels_.erase(context) == 1);
            return 0;
        }
        case DRM_IOCTL_TEGRA_SYNCPOINT_ALLOCATE: {
            const auto id = ++next_syncpoint_;
            syncpoints_.emplace(id, Submission{});
            static_cast<drm_tegra_syncpoint_allocate *>(data)->id = id;
            return 0;
        }
        case DRM_IOCTL_TEGRA_SYNCPOINT_FREE:
            CHECK(syncpoints_.erase(static_cast<drm_tegra_syncpoint_free *>(data)->id) == 1);
            return 0;
        case DRM_IOCTL_TEGRA_GEM_CREATE: {
            // memfd supplies actual shared CPU mappings. Only the DRM
            // commands and firmware report are simulated.
            constexpr std::size_t granule = 65536;
            auto &value = *static_cast<drm_tegra_gem_create *>(data);
            value.handle = ++next_handle_;
            buffers_[value.handle] = {next_offset_, value.size};
            next_offset_ += (value.size + granule - 1) & ~(granule - 1);
            CHECK(ftruncate(fd_, next_offset_) == 0);
            return 0;
        }
        case DRM_IOCTL_TEGRA_GEM_MMAP: {
            auto &value = *static_cast<drm_tegra_gem_mmap *>(data);
            value.offset = buffers_.at(value.handle).offset;
            return 0;
        }
        case DRM_IOCTL_GEM_CLOSE:
            CHECK(buffers_.erase(static_cast<drm_gem_close *>(data)->handle) == 1);
            return 0;
        case DRM_IOCTL_TEGRA_CHANNEL_MAP: {
            auto &value = *static_cast<drm_tegra_channel_map *>(data);
            CHECK(channels_.count(value.context));
            value.mapping = ++next_mapping_;
            mappings_[value.mapping] = {value.context, value.flags, buffers_.at(value.handle)};
            return 0;
        }
        case DRM_IOCTL_TEGRA_CHANNEL_UNMAP:
            CHECK(mappings_.erase(static_cast<drm_tegra_channel_unmap *>(data)->mapping) == 1);
            return 0;
        case DRM_IOCTL_TEGRA_CHANNEL_SUBMIT:
            return submit(*static_cast<drm_tegra_channel_submit *>(data));
        case DRM_IOCTL_TEGRA_SYNCPOINT_WAIT: {
            auto &value = *static_cast<drm_tegra_syncpoint_wait *>(data);
            const auto submission = syncpoints_.at(value.id);
            CHECK(submission.index && value.threshold == submission.index);
            ++waits;
            if (held_ == submission.index) {
                paused_ = true;
                condition_.notify_all();
                CHECK(condition_.wait_for(lock, std::chrono::seconds(5), [&] { return held_ != submission.index; }));
            }
            if (submission.outcome == Outcome::timeout) {
                errno = ETIMEDOUT;
                return -1;
            }
            if (submission.dependency) {
                const auto &[id, threshold] = *submission.dependency;
                const auto &producer = syncpoints_.at(id);
                CHECK(producer.index == threshold && producer.outcome != Outcome::timeout &&
                      producer.outcome != Outcome::failed_submit);
                if (!producer.wait_observed)
                    ++early_vic_waits;
            }
            CHECK(syncpoints_.at(value.id).index == submission.index);
            syncpoints_.at(value.id).wait_observed = true;
            value.value = value.threshold;
            return 0;
        }
        }
        std::abort();
    }

    int submit(drm_tegra_channel_submit &job)
    {
        const auto engine = channels_.at(job.context);
        auto override_outcome = Outcome::success;
        if (engine == 0x5d)
            override_outcome = vic_outcome_.exchange(Outcome::success);
        if (engine == 0x21)
            override_outcome = nvenc_outcome_.exchange(Outcome::success);
        if (engine == 0xf0)
            override_outcome = nvdec_outcome_.exchange(Outcome::success);
        const auto mode = override_outcome == Outcome::success ? outcome.load() : override_outcome;
        CHECK(job.syncpt.increments == 1);
        std::optional<std::pair<unsigned, unsigned>> dependency;
        const auto *commands = reinterpret_cast<const drm_tegra_submit_cmd *>(job.cmds_ptr);
#ifdef DRM_TEGRA_SUBMIT_CMD_WAIT_SYNCPT
        if (job.num_cmds == 2) {
            CHECK(engine == 0x5d && commands[0].type == DRM_TEGRA_SUBMIT_CMD_WAIT_SYNCPT);
            const auto &wait = commands[0].wait_syncpt;
            const auto &producer = syncpoints_.at(wait.id);
            CHECK(producer.engine == 0xf0 && producer.index == wait.value && wait.value &&
                  producer.outcome != Outcome::failed_submit);
            dependency = {wait.id, wait.value};
        }
#endif
        CHECK(job.num_cmds == (dependency ? 2U : 1U));
        const auto &gather = commands[job.num_cmds - 1];
        CHECK(gather.type == DRM_TEGRA_SUBMIT_CMD_GATHER_UPTR && gather.gather_uptr.words == job.gather_data_words);
        const auto index_of_job = ++submits;
        if (engine == 0x5d)
            ++vic_submits;
        else if (engine == 0xf0)
            ++nvdec_submits;
        syncpoints_.at(job.syncpt.id) = {index_of_job, mode, engine, dependency};
        const auto *words = reinterpret_cast<const std::uint32_t *>(job.gather_data_ptr);
        const auto *relocs = reinterpret_cast<const drm_tegra_submit_buf *>(job.bufs_ptr);
        submitted_words_.assign(words, words + job.gather_data_words);
        submitted_bindings_.clear();
        off_t status = -1;
        for (unsigned i = 0; i < job.num_bufs; ++i) {
            const auto &reloc = relocs[i];
            const auto index = reloc.reloc.gather_offset_words;
            CHECK(index > 0 && index < job.gather_data_words);
            const auto method = words[index - 1] * 4;
            const auto &mapping = mappings_.at(reloc.mapping);
            CHECK(mapping.context == job.context && reloc.reloc.target_offset < mapping.buffer.bytes);
            submitted_bindings_.push_back({method, reloc.mapping, reloc.flags, reloc.reloc.shift,
                                           mapping.permissions, reloc.reloc.target_offset, mapping.buffer.offset});
            if (method == 0x424)
                status = checked_offset(submitted_bindings_.back(), 0, 64);
        }
        if (mode == Outcome::failed_submit) {
            // The kernel may already have accepted the job when copying
            // the returned threshold back to userspace fails.
            errno = EFAULT;
            return -1;
        }
        job.syncpt.value = index_of_job;
        if (engine == 0x5d)
            return 0;
        if (engine == 0x21) {
            if (mode == Outcome::success)
                complete_nvenc();
            return 0;
        }
        if (engine == 0xc0) {
            CHECK(submitted_words_.size() >= 3 && submitted_words_[0] == 0x10100002 &&
                  submitted_words_[1] == 0x200 / 4);
            if (submitted_words_[2] == 1) {
                if (mode == Outcome::success || mode == Outcome::short_jpeg_scan || mode == Outcome::macroblock_error)
                    complete_nvjpg_decode(mode);
            } else {
                CHECK(submitted_words_[2] == 2);
                if (mode == Outcome::success)
                    complete_nvjpg_encode();
            }
            return 0;
        }
        CHECK(status >= 0);
        if (mode == Outcome::success || mode == Outcome::macroblock_error ||
            mode == Outcome::firmware_error_only || mode == Outcome::statistics_only) {
            std::array<unsigned char, 64> report{};
            if (mode == Outcome::firmware_error_only) {
                report[12] = 5;
            } else if (mode == Outcome::statistics_only) {
                report[24] = 1;
            } else {
                unsigned macroblocks = 300;
                for (std::size_t i = 0; i + 2 < submitted_words_.size(); ++i)
                    if (submitted_words_[i] == 0x10100002 && submitted_words_[i + 1] == 0x80 &&
                        submitted_words_[i + 2] == 1) {
                        const auto offset = checked_offset(binding_locked(0x404), 0x64, 4);
                        std::array<unsigned char, 4> geometry{};
                        CHECK(pread(fd_, geometry.data(), geometry.size(), offset) == 4);
                        macroblocks = (geometry[0] + 256 * geometry[1]) * (geometry[2] + 256 * geometry[3]);
                        break;
                    }
                for (std::size_t i = 0; i + 2 < submitted_words_.size(); ++i)
                    if (submitted_words_[i] == 0x10100002 && submitted_words_[i + 1] == 0x80 &&
                        submitted_words_[i + 2] == 3) {
                        const auto &config = binding_locked(0x404);
                        const auto offset = checked_offset(config, 100, 8);
                        std::array<unsigned char, 8> geometry{};
                        CHECK(pread(fd_, geometry.data(), geometry.size(), offset) == 8);
                        macroblocks = (geometry[0] + 256 * geometry[1]) * (geometry[4] + 256 * geometry[5]);
                        unsigned char flags = 0;
                        CHECK(pread(fd_, &flags, 1, checked_offset(config, 176, 1)) == 1);
                        if (flags & (1 << 5))
                            macroblocks /= 2;
                        break;
                    }
                report[0] = macroblocks & 255;
                report[1] = macroblocks >> 8;
                report[4] = mode == Outcome::macroblock_error ? 1 : 0;
                report[8] = 1;
                unsigned blocks = 1200;
                for (std::size_t i = 0; i + 2 < submitted_words_.size(); ++i) {
                    if (submitted_words_[i] != 0x10100002 || submitted_words_[i + 1] != 0x80 ||
                        submitted_words_[i + 2] != 7)
                        continue;
                    const auto offset = checked_offset(binding_locked(0x404), 0x58, 4);
                    std::array<unsigned char, 4> geometry{};
                    CHECK(pread(fd_, geometry.data(), geometry.size(), offset) == 4);
                    const unsigned width = geometry[0] + 256 * geometry[1];
                    const unsigned height = geometry[2] + 256 * geometry[3];
                    blocks = (width / 8) * (height / 8);
                    break;
                }
                for (unsigned i = 0; i < 4; ++i)
                    report[16 + i] = blocks >> (8 * i);
            }
            CHECK(pwrite(fd_, report.data(), report.size(), status) == static_cast<ssize_t>(report.size()));
        }
        return 0;
    }

    void complete_nvjpg_decode(Outcome mode)
    {
        const auto setup = binding_locked(0x708);
        std::array<std::uint32_t, 2> geometry{};
        CHECK(pread(fd_, geometry.data(), sizeof(geometry), checked_offset(setup, 0xac4, sizeof(geometry))) ==
              sizeof(geometry));
        CHECK(geometry[0] == 16 && geometry[1] == 16);
        std::uint32_t bytes = 0;
        CHECK(pread(fd_, &bytes, sizeof(bytes), checked_offset(setup, 0xadc, sizeof(bytes))) == sizeof(bytes));
        CHECK(bytes == 6); // Four scan bytes and EOI.
        for (unsigned i = 0; i < jpeg_quantizers_.size(); ++i)
            CHECK(pread(fd_, &jpeg_quantizers_[i], 1, checked_offset(setup, 0x9c0 + 64 * i, 1)) == 1);

        constexpr unsigned pitch = 256;
        std::array<unsigned char, pitch * 16> samples{};
        samples.fill(128);
        unsigned memory_mode;
        CHECK(pread(fd_, &memory_mode, sizeof(memory_mode), checked_offset(setup, 0xb18, 4)) == 4);
        for (const unsigned method : {0x714U, 0x718U, 0x71cU}) {
            if (method == 0x71c && !memory_mode)
                continue;
            const auto count = method == 0x714 ? samples.size() : samples.size() / 2;
            const auto plane = checked_offset(binding_locked(method), 0, count);
            CHECK(pwrite(fd_, samples.data(), count, plane) == static_cast<ssize_t>(count));
        }
        const std::array<std::uint32_t, 3> report{
            bytes - 2 - unsigned(mode == Outcome::short_jpeg_scan),
            unsigned(mode == Outcome::macroblock_error), 0,
        };
        const auto status = checked_offset(binding_locked(0x70c), 0, sizeof(report));
        CHECK(pwrite(fd_, report.data(), sizeof(report), status) == sizeof(report));
    }

    void complete_nvjpg_encode()
    {
        const auto setup = binding_locked(0x708);
        std::uint32_t geometry = 0;
        CHECK(pread(fd_, &geometry, sizeof(geometry), checked_offset(setup, 0x14, sizeof(geometry))) ==
              sizeof(geometry));
        CHECK(geometry == (16U << 16 | 16U));

        // One 4:2:0 MCU with zero coefficients in all six blocks.
        constexpr std::array<unsigned char, 4> scan{0x28, 0xa2, 0x8a, 0x00};
        constexpr std::array<std::uint32_t, 3> report{scan.size(), 0, 1};
        const auto status = checked_offset(binding_locked(0x70c), 0, sizeof(report));
        const auto payload = checked_offset(binding_locked(0x710), 0, scan.size());
        CHECK(pwrite(fd_, report.data(), sizeof(report), status) == sizeof(report));
        CHECK(pwrite(fd_, scan.data(), scan.size(), payload) == static_cast<ssize_t>(scan.size()));
    }

    void complete_nvenc()
    {
        unsigned application = 0, index = 0;
        for (std::size_t i = 0; i + 2 < submitted_words_.size(); ++i) {
            if (submitted_words_[i] != 0x10100002)
                continue;
            if (submitted_words_[i + 1] == 0x200 / 4)
                application = submitted_words_[i + 2];
            if (submitted_words_[i + 1] == 0x704 / 4)
                index = submitted_words_[i + 2];
        }
        if (application == 3) {
            complete_hevc_nvenc(index);
            return;
        }
        if (application == 4) {
            complete_vp9_nvenc(index);
            return;
        }
        unsigned char flags = 0;
        const auto config = checked_offset(binding_locked(0x710), 0x1a8, 1);
        CHECK(pread(fd_, &flags, 1, config) == 1);
        const unsigned picture_type = flags >> 2 & 3;

        const std::array<std::uint32_t, 16> report{
            index, 2, 48, 0, 0x10000 | picture_type, 25 << 16, 0, 0, 0, 6,
            picture_type == 3 ? 300U : 150U | 150U << 16
        };
        const std::array<unsigned char, 6> packet{
            0, 0, 0, 1, static_cast<unsigned char>(picture_type == 3 ? 0x65 : picture_type == 1 ? 0x01 : 0x41), 0x80
        };
        const auto status = checked_offset(binding_locked(0x718), 0, sizeof(report));
        const auto payload = checked_offset(binding_locked(0x71c), 0, packet.size());
        CHECK(pwrite(fd_, report.data(), sizeof(report), status) == sizeof(report));
        CHECK(pwrite(fd_, packet.data(), packet.size(), payload) == static_cast<ssize_t>(packet.size()));
    }

    void complete_vp9_nvenc(unsigned index)
    {
        unsigned char qindex = 0;
        const auto config = checked_offset(binding_locked(0x710), 0x2e8, 1);
        CHECK(pread(fd_, &qindex, 1, config) == 1);
        // This opaque tile only exercises the driver packet assembly path.
        constexpr std::array<unsigned char, 5> packet{0, 0, 0, 0, 0x80};
        const std::array<std::uint32_t, 16> report{
            index, 2, packet.size() - 4, 0, (unsigned(qindex) / 4 << 16) | (index ? 1U : 0U),
        };
        const auto status = checked_offset(binding_locked(0x718), 0, sizeof(report));
        const auto payload = checked_offset(binding_locked(0x71c), 0, packet.size());
        CHECK(pwrite(fd_, report.data(), sizeof(report), status) == sizeof(report));
        CHECK(pwrite(fd_, packet.data(), packet.size(), payload) == static_cast<ssize_t>(packet.size()));
    }

    void complete_hevc_nvenc(unsigned index)
    {
        const auto setup = binding_locked(0x710);
        unsigned char type = 0;
        std::uint32_t ctbs = 0;
        CHECK(pread(fd_, &type, 1, checked_offset(setup, 0x1a8, 1)) == 1);
        CHECK(pread(fd_, &ctbs, sizeof(ctbs), checked_offset(setup, 0x17c, sizeof(ctbs))) == sizeof(ctbs));
        type &= 3;
        const std::array<unsigned char, 7> payload{
            0, 0, 0, 1, static_cast<unsigned char>(type == 3 ? 38 : type == 1 ? 0 : 2), 1, 0x80
        };
        const auto &captured = type == 3 ? hevc_idr_ : hevc_predicted_;
        const bool use_capture = type != 1 && !captured.empty();
        const void *data = use_capture ? static_cast<const void *>(captured.data()) : payload.data();
        const auto bytes = use_capture ? captured.size() : payload.size();
        const std::array<std::uint32_t, 16> report{
            index, 2, static_cast<std::uint32_t>(bytes * 8), 0, 0x10000U | type, 25 << 16, 0, 0, 0, 0, ctbs
        };
        const auto status = checked_offset(binding_locked(0x718), 0, sizeof(report));
        const auto output = checked_offset(binding_locked(0x71c), 0, bytes);
        CHECK(pwrite(fd_, report.data(), sizeof(report), status) == sizeof(report));
        CHECK(pwrite(fd_, data, bytes, output) == static_cast<ssize_t>(bytes));
    }

    struct Submission {
        unsigned index = 0;
        Outcome outcome = Outcome::success;
        unsigned engine = 0;
        std::optional<std::pair<unsigned, unsigned>> dependency;
        bool wait_observed = false;
    };

    struct Memory {
        off_t offset;
        std::uint64_t bytes;
    };

    struct Mapping {
        std::uint32_t context, permissions;
        Memory buffer;
    };

    std::atomic<Outcome> vic_outcome_{Outcome::success}, nvdec_outcome_{Outcome::success}, nvenc_outcome_{Outcome::success};
    int fd_;
    const bool nvjpg_enabled_;
    std::array<unsigned char, 2> jpeg_quantizers_{};
    off_t next_offset_ = 0;
    mutable std::mutex mutex_;
    std::condition_variable condition_;
    unsigned held_ = 0;
    bool paused_ = false;
    unsigned long failed_request_ = 0;
    unsigned failure_countdown_ = 0;
    std::uint32_t next_handle_ = 0, next_mapping_ = 0, next_channel_ = 0, next_syncpoint_ = 6;
    std::map<std::uint32_t, Memory> buffers_;
    std::map<std::uint32_t, Mapping> mappings_;
    std::map<std::uint32_t, unsigned> channels_;
    std::map<std::uint32_t, Submission> syncpoints_;
    std::vector<std::uint32_t> submitted_words_;
    std::vector<Binding> submitted_bindings_;
    std::vector<std::byte> hevc_idr_, hevc_predicted_;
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

enum class Segmentation { off, reuse, update, temporal_update };

inline std::vector<std::byte> vp9_packet(bool key, unsigned reference = 0,
                                        unsigned refresh = 1, bool visible = true,
                                        Segmentation segmentation = Segmentation::off)
{
    BitWriter out;
    out.push((key ? 0x80 : 0x84) | (visible ? 2 : 0), 8); // Profile 0.
    if (key) {
        out.push(0x498342, 24);
        out.push(0, 4);
        out.push(319, 16);
        out.push(239, 16);
    } else {
        if (!visible)
            out.push(0, 1); // Hidden inter, rather than intra-only.
        out.push(0, 2); // No context reset.
        out.push(refresh, 8);
        for (unsigned i = 0; i < 3; ++i)
            out.push(reference << 1, 4); // All three active references alias one slot.
        out.push(1, 1); // Use LAST dimensions.
    }
    out.push(0, 1); // Default render size.
    if (!key)
        out.push(1, 2); // No high precision, switchable filter.
    out.push(3, 2); // Refresh, frame-parallel.
    out.push(0, 2 + 6 + 3 + 1); // Context zero and filter disabled.
    out.push(40, 8);
    out.push(0, 3); // Quantizer deltas.
    out.push(segmentation != Segmentation::off, 1);
    if (segmentation != Segmentation::off) {
        const bool update = segmentation != Segmentation::reuse;
        out.push(update, 1);
        if (update) {
            out.push(0, 7); // No new tree probabilities.
            const bool temporal = segmentation == Segmentation::temporal_update;
            out.push(temporal, 1);
            if (temporal)
                out.push(0, 3); // No new prediction probabilities.
        }
        out.push(0, 1); // Keep the existing feature parameters.
    }
    out.push(0, 1); // One tile row.
    out.push(16, 16);
    out.bytes.resize(out.bytes.size() + 16);
    out.bytes.push_back(std::byte{0x80}); // Tile payload is opaque to the test transport.
    return out.bytes;
}

}  // namespace tegra::test
