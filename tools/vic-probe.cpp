#include "vic.hpp"
#include "nvjpg_decode.hpp"
#include "nvenc_h264.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdio>
#include <exception>
#include <fcntl.h>
#include <fstream>
#include <functional>
#include <future>
#include <linux/dma-buf.h>
#if __has_include(<linux/sync_file.h>)
#include <linux/sync_file.h>
#endif
#include <optional>
#include <poll.h>
#include <stdexcept>
#include <string>
#include <string_view>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <system_error>
#include <utility>
#include <unistd.h>

namespace {

struct File {
    explicit File(int descriptor) : fd(descriptor) {}
    File(const File &) = delete;
    File &operator=(const File &) = delete;
    ~File() { reset(); }
    void reset() { if (fd >= 0) close(std::exchange(fd, -1)); }
    int fd;
};

void check_ioctl(int status, const char *operation)
{
    if (status < 0)
        throw std::system_error(errno, std::generic_category(), operation);
}

#if defined(DMA_BUF_IOCTL_IMPORT_SYNC_FILE) && defined(DMA_BUF_IOCTL_EXPORT_SYNC_FILE) && \
    defined(SYNC_IOC_FILE_INFO) && defined(DRM_IOCTL_SYNCOBJ_HANDLE_TO_FD)
struct Syncobj {
    const tegra::Ioctl &ioctl;
    std::uint32_t handle;
    ~Syncobj()
    {
        drm_syncobj_destroy request{};
        request.handle = handle;
        ioctl(DRM_IOCTL_SYNCOBJ_DESTROY, &request);
    }
};

void check_signaled_sync_file(int fd)
{
    pollfd wait{fd, POLLIN, 0};
    check_ioctl(poll(&wait, 1, 1000), "poll completion sync_file");
    if (!(wait.revents & POLLIN))
        throw std::runtime_error("completion sync_file did not become readable");
    sync_file_info info{};
    check_ioctl(ioctl(fd, SYNC_IOC_FILE_INFO, &info), "query completion sync_file");
    if (info.status != 1 || !info.num_fences)
        throw std::runtime_error("completion sync_file lacks a successful fence");
}

using SubmitObserver = std::function<void()>;

std::string dma_buf_exporter(int fd)
{
    std::ifstream info("/proc/self/fdinfo/" + std::to_string(fd));
    std::string line;
    constexpr std::string_view field = "exp_name:\t";
    while (std::getline(info, line))
        if (line.compare(0, field.size(), field) == 0)
            return line.substr(field.size());
    throw std::runtime_error("DMA-BUF exporter missing from fdinfo");
}

bool check_sync_file(const std::shared_ptr<tegra::DrmDevice> &device,
                     const std::shared_ptr<tegra::DrmDevice> &allocator, tegra::Vic42 &vic,
                     tegra::ArgbLayout layout, SubmitObserver *observer = nullptr)
{
    const auto &drm = device->ioctl();
    drm_get_cap capability{};
    capability.capability = DRM_CAP_SYNCOBJ;
    check_ioctl(drm(DRM_IOCTL_GET_CAP, &capability), "query DRM syncobj capability");
    if (!capability.value)
        throw std::runtime_error("render node has no DRM syncobj support");
    drm_syncobj_create create{};
    check_ioctl(drm(DRM_IOCTL_SYNCOBJ_CREATE, &create), "create DRM syncobj");
    const Syncobj syncobj{drm, create.handle};

    auto allocation = std::make_shared<tegra::GemBuffer>(allocator, layout.size());
    // Export before the submit acquires its exclusive backing reservation.
    const File buffer{allocation->export_dma_buf()};
    // The observation transport allocates native GEM. Import the separate
    // allocator's DMA-BUF to exercise the normal NvMap backing as well.
    if (allocator != device && dma_buf_exporter(buffer.fd) != "nvmap_dmabuf")
        throw std::runtime_error("pending NvMap probe fell back to native GEM");
    auto output = allocator == device ? allocation :
        tegra::GemBuffer::import_dma_buf(device, buffer.fd, layout.size());
    std::optional<File> fence, dependency;
    std::exception_ptr observation_error;
    bool pending = false;
    const auto publish = [&] {
        try {
            if (observer) {
                // The read dependency must have been ready before the explicit
                // attachment. Otherwise this cannot isolate the attachment.
                dma_buf_export_sync_file initial{DMA_BUF_SYNC_READ, -1};
                check_ioctl(ioctl(buffer.fd, DMA_BUF_IOCTL_EXPORT_SYNC_FILE, &initial),
                            "export initial DMA-BUF read dependency");
                const File initial_dependency{initial.fd};
                pollfd before{initial_dependency.fd, POLLIN, 0};
                const auto ready = poll(&before, 1, 0);
                check_ioctl(ready, "poll initial DMA-BUF read dependency");
                if (ready != 1 || before.revents != POLLIN)
                    throw std::runtime_error("VIC DMA-BUF already had a pending or invalid dependency");
            }
            drm_syncobj_handle exported{};
            exported.handle = syncobj.handle;
            exported.flags = DRM_SYNCOBJ_HANDLE_TO_FD_FLAGS_EXPORT_SYNC_FILE;
            check_ioctl(drm(DRM_IOCTL_SYNCOBJ_HANDLE_TO_FD, &exported), "export VIC completion sync_file");
            fence.emplace(exported.fd);
            dma_buf_import_sync_file attach{DMA_BUF_SYNC_WRITE, fence->fd};
            check_ioctl(ioctl(buffer.fd, DMA_BUF_IOCTL_IMPORT_SYNC_FILE, &attach), "attach VIC fence to DMA-BUF");
            dma_buf_export_sync_file retrieve{DMA_BUF_SYNC_READ, -1};
            check_ioctl(ioctl(buffer.fd, DMA_BUF_IOCTL_EXPORT_SYNC_FILE, &retrieve), "export DMA-BUF read dependency");
            dependency.emplace(retrieve.fd);
            pollfd wait{dependency->fd, POLLIN, 0};
            const int status = poll(&wait, 1, 0);
            check_ioctl(status, "poll DMA-BUF read dependency");
            pending = status == 0;
        } catch (...) {
            // The probe must finish the normal VIC wait even if inspection fails.
            observation_error = std::current_exception();
        }
    };
    if (observer)
        *observer = publish;
    try {
        vic.fill(output, layout, {0, 0, layout.width - 1, layout.height - 1}, 0xffff0000, syncobj.handle);
    } catch (...) {
        if (observer)
            *observer = {};
        throw;
    }
    if (observer)
        *observer = {};
    else
        publish();
    if (observation_error)
        std::rethrow_exception(observation_error);
    if (!fence || !dependency)
        throw std::runtime_error("VIC probe did not observe its submission");
    check_signaled_sync_file(fence->fd);
    check_signaled_sync_file(dependency->fd);

    auto pixels = output->map_cpu(tegra::GemBuffer::CpuAccess::read);
    constexpr std::array red{std::byte{0}, std::byte{0}, std::byte{0xff}, std::byte{0xff}};
    for (unsigned y = 0; y < layout.height; ++y)
        for (unsigned x = 0; x < layout.width; ++x) {
            const auto offset = (y * layout.stride + x) * red.size();
            if (!std::equal(red.begin(), red.end(), pixels.data() + offset))
                throw std::runtime_error("VIC fill with a completion syncobj changed the expected pixels");
        }
    pixels.finish();
    return pending;
}

void check_sync_file(const char *node, bool require_pending)
{
    if (!require_pending) {
        auto device = std::make_shared<tegra::DrmDevice>(node);
        tegra::Vic42 vic(device);
        check_sync_file(device, device, vic, {64, 32, 256});
        std::puts("VIC syncobj completion exported as sync_file and attached to DMA-BUF. Exact ARGB readback.");
        return;
    }

    const File render{open(node, O_RDWR | O_CLOEXEC)};
    check_ioctl(render.fd, "open render node for pending VIC fence probe");
    SubmitObserver on_submit;
    auto device = std::make_shared<tegra::DrmDevice>(render.fd,
        [system = tegra::system_ioctl(render.fd), &on_submit](unsigned long request, void *value) {
            const auto result = system(request, value);
            if (result == 0 && request == DRM_IOCTL_TEGRA_CHANNEL_SUBMIT && on_submit)
                on_submit();
            return result;
        });
    tegra::Vic42 vic(device);
    const auto verify = [&](const std::shared_ptr<tegra::DrmDevice> &allocator, const char *name) {
        constexpr unsigned attempts = 8;
        for (unsigned i = 1; i <= attempts; ++i) {
            if (check_sync_file(device, allocator, vic, {1024, 1024, 1024}, &on_submit)) {
                std::printf("%s read dependency was pending before VIC wait on attempt %u. "
                            "Both fences signaled and ARGB readback was exact.\n", name, i);
                return;
            }
        }
        throw std::runtime_error(std::string("VIC finished before every dependency poll for ") + name);
    };
    verify(device, "Native Tegra GEM");
    verify(std::make_shared<tegra::DrmDevice>(node), "Imported NvMap DMA-BUF");
}
#else
void check_sync_file(const char *, bool)
{
    throw std::runtime_error("VIC sync-file probe requires DRM syncobj and DMA-BUF sync-file headers");
}
#endif

#ifdef DRM_TEGRA_SUBMIT_CMD_WAIT_SYNCPT
bool syncpoint_pending(const tegra::Ioctl &ioctl, const drm_tegra_submit_syncpt &dependency)
{
    drm_tegra_syncpoint_wait request{};
    request.id = dependency.id;
    request.threshold = dependency.value;
    const auto status = ioctl(DRM_IOCTL_TEGRA_SYNCPOINT_WAIT, &request);
    if (status < 0 && (errno == EAGAIN || errno == ETIMEDOUT))
        return true;
    check_ioctl(status, "poll producer syncpoint");
    return false;
}

int submit_with_syncpoint_wait(const tegra::Ioctl &ioctl, drm_tegra_channel_submit &original,
                               const drm_tegra_submit_syncpt &dependency)
{
    if (original.num_cmds != 1)
        throw std::runtime_error("VIC syncpoint test needs one ordinary consumer gather");
    auto submit = original;
    std::array<drm_tegra_submit_cmd, 2> commands{};
    commands[0].type = DRM_TEGRA_SUBMIT_CMD_WAIT_SYNCPT;
    commands[0].wait_syncpt.id = dependency.id;
    commands[0].wait_syncpt.value = dependency.value;
    commands[1] = *reinterpret_cast<const drm_tegra_submit_cmd *>(original.cmds_ptr);
    submit.cmds_ptr = reinterpret_cast<std::uintptr_t>(commands.data());
    submit.num_cmds = commands.size();
    const auto result = ioctl(DRM_IOCTL_TEGRA_CHANNEL_SUBMIT, &submit);
    if (result == 0)
        original.syncpt = submit.syncpt;
    return result;
}

void check_solid_argb(const std::shared_ptr<tegra::GemBuffer> &buffer, tegra::ArgbLayout layout,
                      const std::array<std::byte, 4> &color)
{
    auto pixels = buffer->map_cpu(tegra::GemBuffer::CpuAccess::read);
    for (unsigned y = 0; y < layout.height; ++y)
        for (unsigned x = 0; x < layout.width; ++x)
            if (!std::equal(color.begin(), color.end(), pixels.data() + (y * layout.stride + x) * color.size()))
                throw std::runtime_error("VIC syncpoint test pixel mismatch");
    pixels.finish();
}

bool try_syncpoint_wait(int fd)
{
    using namespace std::chrono_literals;
    const auto system = tegra::system_ioctl(fd);
    std::promise<drm_tegra_submit_syncpt> producer_submission;
    auto dependency = producer_submission.get_future();
    std::promise<void> consumer_ready;
    auto prepared = consumer_ready.get_future();
    bool pending_after_submit = false;
    std::exception_ptr poll_error;
    std::optional<drm_tegra_submit_syncpt> consumed_dependency;

    auto producer_device = std::make_shared<tegra::DrmDevice>(fd, [&](unsigned long request, void *value) {
        const auto result = system(request, value);
        if (request == DRM_IOCTL_TEGRA_CHANNEL_SUBMIT && result == 0)
            producer_submission.set_value(static_cast<drm_tegra_channel_submit *>(value)->syncpt);
        return result;
    });
    auto consumer_device = std::make_shared<tegra::DrmDevice>(fd, [&](unsigned long request, void *value) {
        if (request != DRM_IOCTL_TEGRA_CHANNEL_SUBMIT)
            return system(request, value);
        auto &original = *static_cast<drm_tegra_channel_submit *>(value);
        consumer_ready.set_value();
        if (dependency.wait_for(2s) != std::future_status::ready)
            throw std::runtime_error("VIC syncpoint test producer did not submit in time");
        const auto wait = dependency.get();
        consumed_dependency = wait;
        const auto result = submit_with_syncpoint_wait(system, original, wait);
        if (result == 0) {
            try {
                pending_after_submit = syncpoint_pending(system, wait);
            } catch (...) {
                // The consumer still performs its normal wait before reporting this.
                poll_error = std::current_exception();
            }
        }
        return result;
    });

    constexpr tegra::ArgbLayout producer_layout{1024, 1024, 1024};
    constexpr tegra::ArgbLayout consumer_layout{64, 32, 256};
    auto source = std::make_shared<tegra::GemBuffer>(producer_device, producer_layout.size());
    auto target = std::make_shared<tegra::GemBuffer>(consumer_device, consumer_layout.size());
    tegra::Vic42 producer(producer_device), consumer(consumer_device);
    auto consumer_done = std::async(std::launch::async, [&] {
        consumer.fill(target, consumer_layout, {0, 0, 63, 31}, 0xff00ff00);
        if (!consumed_dependency || syncpoint_pending(system, *consumed_dependency))
            throw std::runtime_error("VIC consumer completed before its producer syncpoint");
    });
    if (prepared.wait_for(2s) != std::future_status::ready) {
        consumer_done.get();
        throw std::runtime_error("VIC syncpoint test consumer did not prepare its submit");
    }
    producer.fill(source, producer_layout, {0, 0, 1023, 1023}, 0xffff0000);
    consumer_done.get();
    if (poll_error)
        std::rethrow_exception(poll_error);
    // Both jobs have retired before releasing either channel or syncpoint.
    check_solid_argb(source, producer_layout, {std::byte{0}, std::byte{0}, std::byte{0xff}, std::byte{0xff}});
    check_solid_argb(target, consumer_layout, {std::byte{0}, std::byte{0xff}, std::byte{0}, std::byte{0xff}});
    return pending_after_submit;
}

void check_syncpoint_wait(const char *node)
{
    const File render{open(node, O_RDWR | O_CLOEXEC)};
    check_ioctl(render.fd, "open render node for VIC syncpoint test");
    for (unsigned attempt = 1; attempt <= 8; ++attempt) {
        if (try_syncpoint_wait(render.fd)) {
            std::printf("VIC consumer submitted with the producer syncpoint still pending on attempt %u. "
                        "Both fills matched every pixel.\n", attempt);
            return;
        }
    }
    throw std::runtime_error("producer finished before every post-submit syncpoint poll");
}
#if defined(DRM_IOCTL_TEGRA_SYNCPT_READ) && defined(DRM_IOCTL_TEGRA_SYNCPT_INCR)
class GateRelease {
public:
    GateRelease(int render, std::uint32_t id)
    {
        int descriptors[2];
        check_ioctl(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, descriptors),
                    "create VIC gate release socket");
        File peer{descriptors[0]};
        control_.fd = descriptors[1];
        child_ = fork();
        check_ioctl(child_, "fork VIC gate guardian");
        if (child_ == 0) {
            close(control_.fd);
            run_guardian(peer.fd, render, id);
        }
        peer.reset();
        pollfd ready{control_.fd, POLLIN, 0};
        char ack = 0;
        if (poll(&ready, 1, 1000) != 1 || recv(control_.fd, &ack, 1, 0) != 1 || ack != armed_byte) {
            reap();
            throw std::runtime_error("VIC gate guardian did not arm");
        }
    }

    GateRelease(const GateRelease &) = delete;
    GateRelease &operator=(const GateRelease &) = delete;

    ~GateRelease()
    {
        if (child_ > 0)
            reap();
    }

    bool release()
    {
        const int status = reap();
        if (!WIFEXITED(status) || (WEXITSTATUS(status) != 0 && WEXITSTATUS(status) != 2))
            throw std::runtime_error("VIC gate guardian could not release the syncpoint");
        return WEXITSTATUS(status) == 2;
    }

private:
    static constexpr char armed_byte = 1;

    [[noreturn]] static void run_guardian(int control, int render, std::uint32_t id)
    {
        // Be ready before the parent submits. A separate session keeps a
        // terminal interrupt in the parent from stranding the private wait.
        timespec at{};
        const char armed = armed_byte;
        bool expired = false;
        if (setsid() >= 0 && clock_gettime(CLOCK_MONOTONIC, &at) == 0 &&
            send(control, &armed, 1, MSG_NOSIGNAL) == 1) {
            constexpr std::int64_t ns_per_second = 1000000000;
            const auto deadline = at.tv_sec * ns_per_second + at.tv_nsec + 150000000;
            pollfd descriptor{control, POLLIN, 0};
            for (;;) {
                if (clock_gettime(CLOCK_MONOTONIC, &at) < 0)
                    break;
                const auto remaining = deadline - (at.tv_sec * ns_per_second + at.tv_nsec);
                if (remaining <= 0) {
                    expired = true;
                    break;
                }
                const int ready = poll(&descriptor, 1, static_cast<int>((remaining + 999999) / 1000000));
                if (ready < 0 && errno == EINTR)
                    continue;
                expired = ready == 0;
                break;
            }
        }
        drm_tegra_syncpt_incr increment{id, 0};
        long result;
        do {
            result = syscall(SYS_ioctl, render, DRM_IOCTL_TEGRA_SYNCPT_INCR, &increment);
        } while (result < 0 && errno == EINTR);
        _exit(result < 0 ? 1 : expired ? 2 : 0);
    }

    int reap()
    {
        control_.reset();
        int status = -1;
        while (waitpid(child_, &status, 0) < 0 && errno == EINTR) {}
        child_ = -1;
        return status;
    }

    File control_{-1};
    pid_t child_ = -1;
};

std::vector<std::byte> read_probe_bytes(const char *path)
{
    std::ifstream file(path, std::ios::binary | std::ios::ate);
    const auto size = file.tellg();
    if (!file || size <= 0 || size > (1 << 20))
        throw std::runtime_error(std::string("invalid VIC probe fixture: ") + path);
    std::vector<std::byte> bytes(static_cast<std::size_t>(size));
    if (!file.seekg(0).read(reinterpret_cast<char *>(bytes.data()), size))
        throw std::runtime_error(std::string("could not read VIC probe fixture: ") + path);
    return bytes;
}

void check_jpeg_probe(const tegra::NvjpgDecoded &decoded, const std::vector<std::byte> &reference)
{
    const auto &layout = decoded.layout;
    if (reference.size() != layout.width * layout.height + 2 * layout.chroma_width * layout.chroma_height)
        throw std::runtime_error("invalid independent NVJPG reference size");
    auto expected = reference.begin();
    const auto compare = [&](const std::shared_ptr<tegra::GemBuffer> &plane,
                             unsigned width, unsigned height, unsigned pitch) {
        if (!width)
            return;
        auto pixels = plane->map_cpu(tegra::GemBuffer::CpuAccess::read);
        for (unsigned y = 0; y < height; ++y) {
            const auto row = pixels.data() + y * pitch;
            if (!std::equal(row, row + width, expected))
                throw std::runtime_error("independent NVJPG output pixel mismatch");
            expected += width;
        }
        pixels.finish();
    };
    compare(decoded.y, layout.width, layout.height, layout.y_pitch);
    compare(decoded.u, layout.chroma_width, layout.chroma_height, layout.uv_pitch);
    compare(decoded.v, layout.chroma_width, layout.chroma_height, layout.uv_pitch);
}

void check_syncpoint_independent(const char *node, const char *jpeg, const char *reference_path)
{
    using namespace std::chrono_literals;
    const File render{open(node, O_RDWR | O_CLOEXEC)};
    check_ioctl(render.fd, "open render node for independent VIC test");
    const auto system = tegra::system_ioctl(render.fd);
    tegra::Syncpoint gate(system);
    drm_tegra_syncpt_read current{gate.id(), 0};
    check_ioctl(system(DRM_IOCTL_TEGRA_SYNCPT_READ, &current), "read private VIC gate syncpoint");
    drm_tegra_submit_syncpt gate_wait{};
    gate_wait.id = gate.id();
    gate_wait.value = current.value + 1U;
    if (!syncpoint_pending(system, gate_wait))
        throw std::runtime_error("private VIC gate did not start pending");
    drm_tegra_syncpt_incr increment{gate.id(), 0};
    check_ioctl(system(DRM_IOCTL_TEGRA_SYNCPT_INCR, &increment), "test CPU release of private VIC gate");
    if (syncpoint_pending(system, gate_wait))
        throw std::runtime_error("CPU increment did not release the private VIC gate");
    ++gate_wait.value;
    if (!syncpoint_pending(system, gate_wait))
        throw std::runtime_error("private VIC gate cannot hold the next threshold");

    std::promise<drm_tegra_submit_syncpt> producer_submission, consumer_submission;
    auto producer = producer_submission.get_future();
    auto consumer = consumer_submission.get_future();
    auto producer_device = std::make_shared<tegra::DrmDevice>(render.fd, [&](unsigned long request, void *data) {
        if (request != DRM_IOCTL_TEGRA_CHANNEL_SUBMIT)
            return system(request, data);
        auto &submission = *static_cast<drm_tegra_channel_submit *>(data);
        const int result = submit_with_syncpoint_wait(system, submission, gate_wait);
        if (result == 0)
            producer_submission.set_value(submission.syncpt);
        return result;
    });
    auto consumer_device = std::make_shared<tegra::DrmDevice>(render.fd, [&](unsigned long request, void *data) {
        if (request != DRM_IOCTL_TEGRA_CHANNEL_SUBMIT)
            return system(request, data);
        if (producer.wait_for(2s) != std::future_status::ready)
            throw std::runtime_error("gated producer did not submit");
        auto &submission = *static_cast<drm_tegra_channel_submit *>(data);
        const int result = submit_with_syncpoint_wait(system, submission, producer.get());
        if (result == 0)
            consumer_submission.set_value(submission.syncpt);
        return result;
    });
    bool independent_submit_while_pending = false;
    std::exception_ptr observation_error;
    auto independent_device = std::make_shared<tegra::DrmDevice>(render.fd, [&](unsigned long request, void *data) {
        const int result = system(request, data);
        if (request == DRM_IOCTL_TEGRA_CHANNEL_SUBMIT && result == 0) {
            try {
                independent_submit_while_pending = syncpoint_pending(system, gate_wait);
            } catch (...) {
                observation_error = std::current_exception();
            }
        }
        return result;
    });

    constexpr tegra::ArgbLayout layout{64, 32, 256};
    constexpr tegra::VicRect rect{0, 0, 63, 31};
    auto red = std::make_shared<tegra::GemBuffer>(producer_device, layout.size());
    auto green = std::make_shared<tegra::GemBuffer>(consumer_device, layout.size());
    tegra::Vic42 first(producer_device), second(consumer_device);
    std::optional<tegra::Vic42> independent;
    std::shared_ptr<tegra::GemBuffer> blue;
    std::vector<std::byte> jpeg_packet, reference;
    std::optional<tegra::JpegDecodeImage> jpeg_image;
    std::optional<tegra::NvjpgDecoded> jpeg_decoded;
    if (jpeg) {
        jpeg_packet = read_probe_bytes(jpeg);
        jpeg_image = tegra::parse_baseline_jpeg(jpeg_packet);
        reference = read_probe_bytes(reference_path);
    } else {
        independent.emplace(independent_device);
        blue = std::make_shared<tegra::GemBuffer>(independent_device, layout.size());
    }
    // On error, the guardian releases before the futures join their workers.
    std::future<void> first_done, second_done;
    GateRelease guardian(render.fd, gate.id());
    first_done = std::async(std::launch::async, [&] { first.fill(red, layout, rect, 0xffff0000); });
    second_done = std::async(std::launch::async, [&] { second.fill(green, layout, rect, 0xff00ff00); });
    if (consumer.wait_for(2s) != std::future_status::ready)
        throw std::runtime_error("dependent VIC job did not submit");
    const auto dependent = consumer.get();
    if (!syncpoint_pending(system, gate_wait) || !syncpoint_pending(system, dependent))
        throw std::runtime_error("gate released before the dependent VIC job could be observed pending");

    const auto independent_begin = std::chrono::steady_clock::now();
    if (jpeg_image)
        jpeg_decoded = tegra::NvjpgDecoder(independent_device).decode(jpeg_packet, *jpeg_image);
    else
        independent->fill(blue, layout, rect, 0xff0000ff);
    const auto elapsed = std::chrono::steady_clock::now() - independent_begin;
    const bool independent_done_while_pending =
        syncpoint_pending(system, gate_wait) && syncpoint_pending(system, dependent);
    const bool expired = guardian.release();
    first_done.get();
    second_done.get();
    if (observation_error)
        std::rethrow_exception(observation_error);
    if (syncpoint_pending(system, gate_wait) || syncpoint_pending(system, dependent))
        throw std::runtime_error("VIC gates did not retire");
    check_solid_argb(red, layout, {std::byte{0}, std::byte{0}, std::byte{0xff}, std::byte{0xff}});
    check_solid_argb(green, layout, {std::byte{0}, std::byte{0xff}, std::byte{0}, std::byte{0xff}});
    if (jpeg_decoded)
        check_jpeg_probe(*jpeg_decoded, reference);
    else
        check_solid_argb(blue, layout, {std::byte{0xff}, std::byte{0}, std::byte{0}, std::byte{0xff}});
    std::printf("Independent %s submit while gate pending: %s; completion while pending: %s; "
                "elapsed %.3f ms; gate release: %s. All three outputs matched.\n",
                jpeg ? "NVJPG" : "VIC", independent_submit_while_pending ? "yes" : "no",
                independent_done_while_pending ? "yes" : "no",
                std::chrono::duration<double, std::milli>(elapsed).count(),
                expired ? "deadline" : "explicit");
}
#endif

// Each process has its own DRM file and GEM registry. The producer grants
// access to one owned DMA-BUF and sends the threshold of its accepted job.
constexpr tegra::Nv12Layout syncpoint_copy_layout{1920, 1080, 2048};

void send_threshold(int fd, const drm_tegra_submit_syncpt &threshold)
{
    const auto sent = send(fd, &threshold, sizeof(threshold), MSG_NOSIGNAL);
    if (sent != sizeof(threshold))
        throw std::runtime_error("could not send VIC syncpoint probe message");
}

drm_tegra_submit_syncpt receive_threshold(int fd)
{
    pollfd readable{fd, POLLIN, 0};
    if (poll(&readable, 1, 2000) != 1 || !(readable.revents & POLLIN))
        throw std::runtime_error("VIC syncpoint probe message timeout");
    drm_tegra_submit_syncpt value{};
    if (recv(fd, &value, sizeof(value), MSG_TRUNC) != sizeof(value))
        throw std::runtime_error("incomplete VIC syncpoint probe message");
    return value;
}

void verify_syncpoint_copy_pixels(const std::shared_ptr<tegra::GemBuffer> &buffer, bool initialize)
{
    const auto layout = syncpoint_copy_layout;
    auto map = buffer->map_cpu(initialize ? tegra::GemBuffer::CpuAccess::write : tegra::GemBuffer::CpuAccess::read);
    if (initialize)
        std::fill_n(map.data(), layout.size(), std::byte{0});
    for (unsigned plane = 0; plane < 2; ++plane) {
        auto *base = map.data() + (plane ? layout.uv_offset() : 0);
        for (unsigned row = 0; row < (layout.height >> plane); ++row)
            for (unsigned col = 0; col < layout.width; ++col) {
                const auto value = static_cast<std::byte>(32 + (7 * row + 11 * col + 63 * plane) % 160);
                auto &pixel = base[row * layout.stride + col];
                if (initialize)
                    pixel = value;
                else if (pixel != value)
                    throw std::runtime_error("shared NV12 copy differs from producer input");
            }
    }
    map.finish();
}

std::shared_ptr<tegra::GemBuffer> syncpoint_copy_buffer(
    const std::shared_ptr<tegra::DrmDevice> &allocator, const std::shared_ptr<tegra::DrmDevice> &device)
{
    const auto backing = std::make_shared<tegra::GemBuffer>(allocator, syncpoint_copy_layout.size());
    const File dma_buf(backing->export_dma_buf());
    return tegra::GemBuffer::import_dma_buf(device, dma_buf.fd, syncpoint_copy_layout.size());
}

bool consume_syncpoint_copy(const char *node, int shared_fd, int socket)
{
    const File render(open(node, O_RDWR | O_CLOEXEC));
    check_ioctl(render.fd, "open consumer render node");
    const auto system = tegra::system_ioctl(render.fd);
    drm_tegra_submit_syncpt dependency{};
    bool pending_after_submit = false;
    std::exception_ptr poll_error;
    const auto device = std::make_shared<tegra::DrmDevice>(render.fd, [&](unsigned long request, void *value) {
        if (request != DRM_IOCTL_TEGRA_CHANNEL_SUBMIT)
            return system(request, value);
        send_threshold(socket, {});
        dependency = receive_threshold(socket);
        if (!dependency.increments)
            throw std::runtime_error("missing accepted VIC producer submission");
        auto &submit = *static_cast<drm_tegra_channel_submit *>(value);
        const auto result = submit_with_syncpoint_wait(system, submit, dependency);
        if (result == 0) {
            try {
                pending_after_submit = syncpoint_pending(system, dependency);
            } catch (...) {
                poll_error = std::current_exception();
            }
        }
        return result;
    });
    const auto allocator = std::make_shared<tegra::DrmDevice>(node);
    auto source = tegra::GemBuffer::import_dma_buf(device, shared_fd, syncpoint_copy_layout.size());
    auto destination = syncpoint_copy_buffer(allocator, device);
    tegra::Vic42 vic(device);
    vic.blit_nv12(source, syncpoint_copy_layout, destination, syncpoint_copy_layout);
    if (poll_error)
        std::rethrow_exception(poll_error);
    if (syncpoint_pending(system, dependency))
        throw std::runtime_error("shared NV12 copy finished before the producer syncpoint");
    verify_syncpoint_copy_pixels(destination, false);
    return pending_after_submit;
}

bool try_syncpoint_copy(const char *node)
{
    const auto layout = syncpoint_copy_layout;
    const auto allocator = std::make_shared<tegra::DrmDevice>(node);
    auto shared = std::make_shared<tegra::GemBuffer>(allocator, layout.size());
    {
        auto blank = shared->map_cpu(tegra::GemBuffer::CpuAccess::write);
        std::fill_n(blank.data(), layout.size(), std::byte{0xa7});
        blank.finish();
    }
    const File shared_fd(shared->export_dma_buf());
    int sockets[2];
    check_ioctl(socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sockets), "create VIC probe socket");
    File parent_socket(sockets[0]), child_socket(sockets[1]);
    const pid_t child = fork();
    check_ioctl(child, "fork VIC syncpoint consumer");
    if (!child) {
        parent_socket.reset();
        try {
            _exit(consume_syncpoint_copy(node, shared_fd.fd, child_socket.fd) ? 0 : 2);
        } catch (const std::exception &error) {
            std::fprintf(stderr, "VIC syncpoint consumer: %s\n", error.what());
            _exit(1);
        }
    }

    child_socket.reset();
    std::exception_ptr producer_error;
    const File render(open(node, O_RDWR | O_CLOEXEC));
    tegra::Ioctl system;
    std::shared_ptr<tegra::DrmDevice> device;
    std::shared_ptr<tegra::GemBuffer> source, destination;
    std::unique_ptr<tegra::Vic42> vic;
    try {
        check_ioctl(render.fd, "open producer render node");
        system = tegra::system_ioctl(render.fd);
        device = std::make_shared<tegra::DrmDevice>(render.fd, [&](unsigned long request, void *value) {
            const auto result = system(request, value);
            if (request == DRM_IOCTL_TEGRA_CHANNEL_SUBMIT && result == 0) {
                try {
                    send_threshold(parent_socket.fd, static_cast<drm_tegra_channel_submit *>(value)->syncpt);
                } catch (...) {
                    // Finish the producer's normal wait even if IPC failed.
                    producer_error = std::current_exception();
                }
            }
            return result;
        });
        source = syncpoint_copy_buffer(allocator, device);
        destination = tegra::GemBuffer::import_dma_buf(device, shared_fd.fd, layout.size());
        verify_syncpoint_copy_pixels(source, true);
        vic = std::make_unique<tegra::Vic42>(device);
        receive_threshold(parent_socket.fd);
        vic->blit_nv12(source, layout, destination, layout);
    } catch (...) {
        producer_error = std::current_exception();
    }
    if (producer_error)
        shutdown(parent_socket.fd, SHUT_RDWR);

    // Keep the producer syncpoint and all backing objects alive until the
    // successful consumer wait. A failed submit is terminal for this test.
    int status = 0;
    pid_t reaped;
    do {
        reaped = waitpid(child, &status, 0);
    } while (reaped < 0 && errno == EINTR);
    check_ioctl(reaped, "reap VIC syncpoint consumer");
    if (producer_error)
        std::rethrow_exception(producer_error);
    if (!WIFEXITED(status) || (WEXITSTATUS(status) != 0 && WEXITSTATUS(status) != 2))
        throw std::runtime_error("VIC syncpoint consumer failed");
    verify_syncpoint_copy_pixels(destination, false);
    return WEXITSTATUS(status) == 0;
}

void check_syncpoint_copy(const char *node)
{
    for (unsigned attempt = 1; attempt <= 8; ++attempt) {
        if (try_syncpoint_copy(node)) {
            std::printf("VIC consumer queued before the shared NV12 producer completed on attempt %u. "
                        "Both readbacks matched every visible byte.\n", attempt);
            return;
        }
    }
    throw std::runtime_error("shared NV12 copies matched, but the producer finished before every consumer poll");
}
#else
void check_syncpoint_wait(const char *)
{
    throw std::runtime_error("VIC syncpoint probe requires the DRM Tegra absolute-wait command");
}
void check_syncpoint_copy(const char *)
{
    throw std::runtime_error("VIC syncpoint probe requires the DRM Tegra absolute-wait command");
}
#endif

void check_nv12(const std::shared_ptr<tegra::DrmDevice> &device, tegra::Vic42 &vic)
{
    constexpr tegra::Nv12Layout source_layout{64, 32, 256};
    constexpr tegra::Nv12Layout target_layout{64, 32, 512};
    auto source = std::make_shared<tegra::GemBuffer>(device, source_layout.size());
    auto target = std::make_shared<tegra::GemBuffer>(device, target_layout.size() + 4096);
    constexpr auto sentinel = std::byte{0x67};
    {
        auto source_map = source->map_cpu();
        auto target_map = target->map_cpu();
        std::fill_n(source_map.data(), source->size(), std::byte{0xfe});
        std::fill_n(target_map.data(), target->size(), sentinel);
        for (unsigned y = 0; y < source_layout.height * 3 / 2; ++y) {
            for (unsigned x = 0; x < source_layout.width; ++x) {
                const unsigned sample = y < source_layout.height ? 16 + (y * 13 + x * 7) % 220
                    : (x % 2 ? 160 : 48) + (y * 3 + x / 2) % 48;
                source_map.data()[y * source_layout.stride + x] = static_cast<std::byte>(sample);
            }
        }

    }
    vic.blit_nv12(source, source_layout, target, target_layout);
    const auto source_map = source->map_cpu();
    const auto target_map = target->map_cpu();
    for (unsigned y = 0; y < target_layout.height * 3 / 2; ++y) {
        for (unsigned x = 0; x < target_layout.width; ++x) {
            const auto actual = target_map.data()[y * target_layout.stride + x];
            const auto expected = source_map.data()[y * source_layout.stride + x];
            if (actual != expected) {
                std::fprintf(stderr, "NV12 mismatch row=%u x=%u actual=%u expected=%u\n",
                             y, x, std::to_integer<unsigned>(actual),
                             std::to_integer<unsigned>(expected));
                throw std::runtime_error("VIC NV12 copy differs from its source");
            }
        }
    }
    if (!std::all_of(target_map.data() + target_layout.size(), target_map.data() + target->size(),
                     [](std::byte value) { return value == sentinel; }))
        throw std::runtime_error("VIC NV12 copy wrote outside the image extent");
    std::puts("VIC4.2 verified exact NV12 luma and UV copy with different pitches");
}

void check_tiled_nv12(const std::shared_ptr<tegra::DrmDevice> &device, tegra::Vic42 &vic)
{
    constexpr tegra::Nv12Layout linear{320, 240, 512};
    constexpr tegra::BlockLinear420 layout{320, 240, 320, 1, 131072, false};
    auto source = std::make_shared<tegra::GemBuffer>(device, linear.size());
    auto tiled = std::make_shared<tegra::GemBuffer>(device, 2 * layout.uv_offset);
    auto target = std::make_shared<tegra::GemBuffer>(device, linear.size());
    {
        auto map = source->map_cpu();
        for (unsigned y = 0; y < linear.height * 3 / 2; ++y)
            for (unsigned x = 0; x < linear.width; ++x) {
                const auto sample = y < linear.height ? 16 + (y * (x + 13) + x * 7) % 220
                    : (x % 2 ? 160 : 48) + (y * (x / 2 + 3) + x / 2) % 47;
                map.data()[y * linear.stride + x] = static_cast<std::byte>(sample);
            }
    }
    vic.tile_420(source, linear, tiled, layout);
    vic.detile_420(tiled, layout, target, linear);
    const auto input = source->map_cpu();
    const auto output = target->map_cpu();
    for (unsigned y = 0; y < linear.height * 3 / 2; ++y) {
        const auto *first = input.data() + y * linear.stride;
        const auto *actual = output.data() + y * linear.stride;
        if (!std::equal(first, first + linear.width, actual))
            throw std::runtime_error("VIC tiled NV12 round trip differs at row " + std::to_string(y));
    }
    std::puts("VIC4.2 verified exact patterned 320x240 tiled NV12 round trip");
}

void check_tiled_p010(const std::shared_ptr<tegra::DrmDevice> &device, tegra::Vic42 &vic)
{
    constexpr tegra::P010Layout input_layout{320, 256, 768}, output_layout{320, 256, 1024};
    constexpr tegra::BlockLinear420 layout{320, 256, 640, 1, 262144, false, tegra::Pixel420::p010};
    auto source = std::make_shared<tegra::GemBuffer>(device, input_layout.size());
    auto tiled = std::make_shared<tegra::GemBuffer>(device, layout.uv_offset + 131072);
    auto target = std::make_shared<tegra::GemBuffer>(device, output_layout.size());
    {
        auto map = source->map_cpu();
        for (unsigned y = 0; y < input_layout.height * 3 / 2; ++y)
            for (unsigned x = 0; x < input_layout.width; ++x) {
                const unsigned base = y < input_layout.height ? 64 : x % 2 ? 640 : 400;
                const unsigned value = (base + (y * (x / 2 + 3) + x) % 111) << 6;
                auto *pixel = map.data() + y * input_layout.stride + 2 * x;
                pixel[0] = static_cast<std::byte>(value);
                pixel[1] = static_cast<std::byte>(value >> 8);
            }
    }
    vic.tile_p010(source, input_layout, tiled, layout);
    vic.detile_p010(tiled, layout, target, output_layout);
    const auto input = source->map_cpu();
    const auto output = target->map_cpu();
    for (unsigned y = 0; y < output_layout.height * 3 / 2; ++y) {
        const auto *first = input.data() + y * input_layout.stride;
        if (!std::equal(first, first + 2 * input_layout.width, output.data() + y * output_layout.stride))
            throw std::runtime_error("VIC tiled P010 round trip differs at row " + std::to_string(y));
    }
    std::puts("VIC4.2 verified exact patterned 320x256 tiled P010 round trip");
}

void check_tiled_444(const std::shared_ptr<tegra::DrmDevice> &device, tegra::Vic42 &vic,
                     tegra::Pixel444 format)
{
    const auto bytes = tegra::sample_bytes(format);
    const tegra::Linear444 input_layout{864, 480, 1024 * bytes, 2048 * bytes, format};
    const tegra::Linear444 output_layout{854, 480, 1024 * bytes, 2048 * bytes, format};
    const tegra::BlockLinear444 layout{864, 480, 896 * bytes, 1728 * bytes, 1, 524288 * bytes, format};
    auto source = std::make_shared<tegra::GemBuffer>(device, input_layout.size());
    auto tiled = std::make_shared<tegra::GemBuffer>(device, layout.uv_offset + layout.chroma_size());
    auto output = std::make_shared<tegra::GemBuffer>(device, output_layout.size() + 4096);
    constexpr auto sentinel = std::byte{0x67};
    {
        const auto src = source->map_cpu();
        const auto dst = output->map_cpu();
        std::fill_n(dst.data(), output->size(), sentinel);
        for (unsigned plane = 0; plane < 2; ++plane) {
            const auto offset = plane ? input_layout.luma_size() : 0;
            const auto pitch = plane ? input_layout.chroma_stride : input_layout.stride;
            for (unsigned y = 0; y < input_layout.height; ++y) {
                auto *row = src.data() + offset + y * pitch;
                for (unsigned x = 0; x < (plane + 1) * input_layout.width; ++x) {
                    const auto base = plane ? (x % 2 ? 160 : 48) : 24;
                    const auto delta = (x * 13 + y * 7) % 48;
                    const auto value = bytes == 1 ? base + delta :
                        ((base + delta) * 4 + (x + 3 * y) % 4) << 6;
                    for (unsigned b = 0; b < bytes; ++b)
                        row[x * bytes + b] = static_cast<std::byte>(value >> (8 * b));
                }
            }
        }
    }
    vic.tile_444(source, input_layout, tiled, layout);
    const tegra::VicRect crop{0, 0, output_layout.width - 1, output_layout.height - 1};
    vic.detile_444(tiled, {}, layout, output, output_layout, crop);
    const auto verify = [&] {
        const auto src = source->map_cpu();
        const auto dst = output->map_cpu();
        for (unsigned plane = 0; plane < 2; ++plane) {
            const auto src_offset = plane ? input_layout.luma_size() : 0;
            const auto dst_offset = plane ? output_layout.luma_size() : 0;
            const auto src_pitch = plane ? input_layout.chroma_stride : input_layout.stride;
            const auto dst_pitch = plane ? output_layout.chroma_stride : output_layout.stride;
            for (unsigned y = 0; y < output_layout.height; ++y) {
                const auto *row = src.data() + src_offset + y * src_pitch;
                if (!std::equal(row, row + (plane + 1) * bytes * output_layout.width,
                                dst.data() + dst_offset + y * dst_pitch))
                    throw std::runtime_error("VIC 4:4:4 mismatch in plane " + std::to_string(plane) +
                                             " row " + std::to_string(y));
            }
        }
        if (!std::all_of(dst.data() + output_layout.size(), dst.data() + output->size(),
                         [](std::byte value) { return value == sentinel; }))
            throw std::runtime_error("VIC 4:4:4 copy wrote outside its layout");
    };
    verify();

    auto chroma = std::make_shared<tegra::GemBuffer>(device, layout.chroma_size());
    {
        const auto packed = tiled->map_cpu();
        const auto separate = chroma->map_cpu();
        const auto dst = output->map_cpu();
        std::copy_n(packed.data() + layout.uv_offset, chroma->size(), separate.data());
        std::fill_n(dst.data(), output_layout.size(), sentinel);
    }
    auto separate_layout = layout;
    separate_layout.uv_offset = 0;
    vic.detile_444(tiled, chroma, separate_layout, output, output_layout, crop);
    verify();
    std::printf("VIC4.2 verified exact cropped %s round trip with both plane arrangements\n",
                bytes == 1 ? "NV24" : "P410");

    constexpr std::array transforms{
        tegra::VicTransform{true, false, false}, tegra::VicTransform{false, true, false},
        tegra::VicTransform{true, true, false}, tegra::VicTransform{false, false, true},
        tegra::VicTransform{true, false, true}, tegra::VicTransform{false, true, true},
        tegra::VicTransform{true, true, true},
    };
    auto reference = std::make_shared<tegra::GemBuffer>(device, tegra::Nv12Layout{96, 128, 256}.size());
    for (const auto transform : transforms) {
        const tegra::Nv12Layout scaled = transform.transpose ? tegra::Nv12Layout{96, 128, 256}
                                                           : tegra::Nv12Layout{128, 96, 256};
        vic.blit_444_to_420(source, input_layout, {scaled, reference}, tegra::Pixel420::nv12, crop, transform);
        const auto equal = [&] {
            const auto linear = reference->map_cpu();
            const auto converted = output->map_cpu();
            for (unsigned plane = 0; plane < 2; ++plane) {
                const auto base = plane ? scaled.uv_offset() : 0;
                for (unsigned y = 0; y < scaled.height / (plane + 1); ++y) {
                    const auto offset = base + y * scaled.stride;
                    if (!std::equal(linear.data() + offset, linear.data() + offset + scaled.width,
                                    converted.data() + offset))
                        throw std::runtime_error("VIC transformed 4:4:4 differs for tiled input");
                }
            }
        };
        vic.blit_444_to_420(tiled, {}, layout, {scaled, output}, tegra::Pixel420::nv12, crop, transform);
        equal();
        vic.blit_444_to_420(tiled, chroma, separate_layout, {scaled, output}, tegra::Pixel420::nv12, crop, transform);
        equal();
    }
    std::printf("VIC4.2 verified all seven %s transforms across linear and tiled plane arrangements\n",
                bytes == 1 ? "NV24" : "P410");
}

void check_scale(const std::shared_ptr<tegra::DrmDevice> &device, tegra::Vic42 &vic)
{
    constexpr tegra::Nv12Layout source_layout{64, 32, 256};
    constexpr tegra::Nv12Layout target_layout{32, 16, 512};
    auto source = std::make_shared<tegra::GemBuffer>(device, source_layout.size());
    auto target = std::make_shared<tegra::GemBuffer>(device, target_layout.size() + 4096);
    constexpr auto sentinel = std::byte{0x67};
    constexpr std::array<unsigned, 4> luma{34, 92, 155, 213};
    constexpr std::array<unsigned, 4> cb{55, 97, 137, 177};
    constexpr std::array<unsigned, 4> cr{172, 130, 89, 49};
    {
        auto input = source->map_cpu();
        auto output = target->map_cpu();
        std::fill_n(input.data(), source->size(), std::byte{0xfe});
        std::fill_n(output.data(), target->size(), sentinel);
        for (unsigned y = 0; y < source_layout.height; ++y)
            for (unsigned x = 0; x < source_layout.width; ++x)
                input.data()[y * source_layout.stride + x] =
                    static_cast<std::byte>(luma[(y >= 16 ? 2 : 0) + (x >= 32 ? 1 : 0)]);
        for (unsigned y = 0; y < source_layout.height / 2; ++y)
            for (unsigned pair = 0; pair < source_layout.width / 2; ++pair) {
                const auto quadrant = (y >= 8 ? 2 : 0) + (pair >= 16 ? 1 : 0);
                auto ptr = input.data() + (source_layout.height + y) * source_layout.stride +
                           2 * pair;
                ptr[0] = static_cast<std::byte>(cb[quadrant]);
                ptr[1] = static_cast<std::byte>(cr[quadrant]);
            }
    }
    vic.blit_nv12(source, source_layout, target, target_layout);
    auto output = target->map_cpu();
    // Interior markers avoid imposing an undocumented VIC interpolation kernel
    // at the four boundaries. Their placement distinguishes scaling from a crop.
    for (unsigned row_index = 0; row_index < 2; ++row_index)
        for (unsigned col_index = 0; col_index < 2; ++col_index) {
            const auto quadrant = row_index * 2 + col_index;
            for (unsigned dy = 0; dy < 2; ++dy)
                for (unsigned dx = 0; dx < 3; ++dx) {
                    const auto y = 3 + row_index * 8 + dy;
                    const auto x = 5 + col_index * 16 + dx;
                    const auto actual = output.data()[y * target_layout.stride + x];
                    if (std::to_integer<unsigned>(actual) != luma[quadrant])
                        throw std::runtime_error("VIC scaled luma marker differed");
                }
            const auto chroma = output.data() + (target_layout.height + 2 + row_index * 4) *
                                target_layout.stride + 2 * (3 + col_index * 8);
            if (std::to_integer<unsigned>(chroma[0]) != cb[quadrant] ||
                std::to_integer<unsigned>(chroma[1]) != cr[quadrant])
                throw std::runtime_error("VIC scaled chroma marker differed");
        }
    if (!std::all_of(output.data() + target_layout.size(), output.data() + target->size(),
                     [](std::byte value) { return value == sentinel; }))
        throw std::runtime_error("VIC NV12 scale wrote outside the image extent");
    std::puts("VIC4.2 verified 2x NV12 downscaling at 24 Y and 8 Cb/Cr markers");
}

void check_uhd_upload(const char *node, bool cropped)
{
    constexpr tegra::Nv12Layout coded{3840, 2160, 3840};
    const unsigned width = cropped ? 3834 : coded.width;
    const unsigned height = cropped ? 2150 : coded.height;
    const auto tiled = tegra::NvencH264::input_layout(coded.width, coded.height);
    const auto extent = tegra::NvencH264::reconstruction_size(tiled);
    const auto device = std::make_shared<tegra::DrmDevice>(node);
    const auto source = std::make_shared<tegra::GemBuffer>(device, coded.size());
    const auto destination = std::make_shared<tegra::GemBuffer>(device, extent + 4096);

    const auto sample = [&](unsigned plane, unsigned x, unsigned y) {
        if (x >= width || y >= (height >> plane))
            return std::byte(plane ? 128 : 16);
        // Keep all pixels in limited range while varying bytes within each GOB.
        return std::byte(16 + (3 * x + 7 * y + 79 * plane) % 219);
    };
    {
        const auto input = source->map_cpu(tegra::GemBuffer::CpuAccess::write);
        for (unsigned plane = 0; plane < 2; ++plane) {
            auto *base = input.data() + (plane ? coded.uv_offset() : 0);
            for (unsigned y = 0; y < (coded.height >> plane); ++y)
                for (unsigned x = 0; x < coded.width; ++x)
                    base[y * coded.stride + x] = sample(plane, x, y);
        }
    }
    {
        const auto output = destination->map_cpu(tegra::GemBuffer::CpuAccess::write);
        std::fill_n(output.data(), destination->size(), std::byte{0});
    }

    tegra::Vic42 vic(device);
    vic.tile_420(source, coded, destination, tiled);

    const auto output = destination->map_cpu(tegra::GemBuffer::CpuAccess::read);
    if (tiled.block_height != 1)
        throw std::logic_error("UHD upload check expects two GOBs per block");
    for (unsigned plane = 0; plane < 2; ++plane) {
        const auto *base = output.data() + (plane ? tiled.uv_offset : 0);
        for (unsigned y = 0; y < (coded.height >> plane); ++y) {
            // Tegra194 CPU-visible XBAR order with 64-byte by 8-row GOBs.
            const auto row = (y / 16) * tiled.stride * 16 + (y % 16 / 8) * 512 +
                             (y % 8 / 4) * 128 + (y % 4) * 16;
            for (unsigned x = 0; x < coded.width; ++x) {
                const auto address = row + (x / 64) * 1024 + (x % 64 / 32) * 256 +
                                     (x % 32 / 16) * 64 + x % 16;
                if (base[address] != sample(plane, x, y))
                    throw std::runtime_error("UHD upload mismatch at plane " + std::to_string(plane) +
                                             ", x " + std::to_string(x) + ", y " + std::to_string(y));
            }
        }
    }
    if (!std::all_of(output.data() + extent, output.data() + destination->size(),
                     [](std::byte value) { return value == std::byte{0}; }))
        throw std::runtime_error("UHD upload wrote beyond the tiled allocation extent");
    std::printf("VIC verified %ux%u visible pixels in a %ux%u coded upload\n",
                width, height, coded.width, coded.height);
}

}  // namespace

int main(int argc, char **argv)
{
    const std::string_view last = argc > 1 ? argv[argc - 1] : "";
    const bool pending = last == "--pending-sync-file";
    const bool sync_file = pending || last == "--sync-file";
    const bool syncpoint = last == "--syncpoint-wait";
    const bool syncpoint_copy = last == "--syncpoint-copy";
    const bool independent = last == "--syncpoint-independent";
    const bool independent_jpeg = argc > 1 && std::string_view(argv[1]) == "--syncpoint-independent-jpeg";
    const bool uhd_upload = argc > 1 && std::string_view(argv[1]) == "--uhd-upload";
    const bool has_mode = sync_file || syncpoint || syncpoint_copy || independent;
    const bool invalid = uhd_upload ? argc != 4 || (last != "cropped" && last != "full")
        : independent_jpeg ? argc != 5 : argc > (has_mode ? 3 : 2);
    if (invalid) {
        std::fprintf(stderr, "usage: %s [DRM_NODE] [--sync-file|--pending-sync-file|--syncpoint-wait|--syncpoint-copy|--syncpoint-independent]\n"
                             "       %s --syncpoint-independent-jpeg DRM_NODE INPUT.jpg REFERENCE.yuv\n"
                             "       %s --uhd-upload DRM_NODE cropped|full\n", argv[0], argv[0], argv[0]);
        return 2;
    }
    std::ifstream soc_id("/sys/devices/soc0/soc_id");
    unsigned id = 0;
    if (!(soc_id >> id) || id != 25) {
        std::fprintf(stderr, "This probe requires Tegra194\n");
        return 1;
    }
    try {
        if (uhd_upload) {
            check_uhd_upload(argv[2], last == "cropped");
            return 0;
        }
        const bool explicit_node = argc == (has_mode ? 3 : 2);
        const char *node = explicit_node ? argv[1] : "/dev/dri/renderD128";
        if (sync_file) {
            check_sync_file(node, pending);
            return 0;
        }
        if (independent || independent_jpeg) {
#if defined(DRM_TEGRA_SUBMIT_CMD_WAIT_SYNCPT) && defined(DRM_IOCTL_TEGRA_SYNCPT_READ) && defined(DRM_IOCTL_TEGRA_SYNCPT_INCR)
            check_syncpoint_independent(independent_jpeg ? argv[2] : node,
                                        independent_jpeg ? argv[3] : nullptr,
                                        independent_jpeg ? argv[4] : nullptr);
            return 0;
#else
            throw std::runtime_error("VIC independent probe requires absolute waits and CPU syncpoint increments");
#endif
        }
        if (syncpoint_copy) {
            check_syncpoint_copy(node);
            return 0;
        }
        if (syncpoint) {
            check_syncpoint_wait(node);
            return 0;
        }
        auto device = std::make_shared<tegra::DrmDevice>(node);
        tegra::Vic42 vic(device);
        constexpr tegra::ArgbLayout layout{64, 32, 256};
        const auto extent = layout.size();
        auto output = std::make_shared<tegra::GemBuffer>(device, extent + 4096);
        constexpr auto sentinel = std::byte{0x67};
        {
            auto output_map = output->map_cpu();
            std::fill_n(output_map.data(), output->size(), sentinel);
        }
        constexpr std::array red{std::byte{0}, std::byte{0}, std::byte{0xff}, std::byte{0xff}};
        constexpr std::array green{std::byte{0}, std::byte{0xff}, std::byte{0}, std::byte{0xff}};
        vic.fill(output, layout, {0, 0, 63, 31}, 0xffff0000);
        vic.fill(output, layout, {16, 8, 47, 23}, 0xff00ff00);
        const auto output_map = output->map_cpu();
        for (unsigned y = 0; y < layout.height; ++y)
            for (unsigned x = 0; x < layout.width; ++x) {
                const auto &pixel = x >= 16 && x <= 47 && y >= 8 && y <= 23 ? green : red;
                const auto actual = output_map.data() + (y * layout.stride + x) * 4;
                if (!std::equal(pixel.begin(), pixel.end(), actual)) {
                    std::fprintf(stderr, "VIC readback mismatch at (%u,%u) %02x%02x%02x%02x\n",
                                 x, y, std::to_integer<unsigned>(actual[3]),
                                 std::to_integer<unsigned>(actual[2]),
                                 std::to_integer<unsigned>(actual[1]),
                                 std::to_integer<unsigned>(actual[0]));
                    return 1;
                }
            }
        if (!std::all_of(output_map.data() + extent, output_map.data() + output->size(),
                         [=](std::byte value) { return value == sentinel; }))
            throw std::runtime_error("VIC wrote outside the image extent");
        std::printf("VIC4.2 verified 2048 ARGB pixels and 4096 unused guard bytes\n");
        check_nv12(device, vic);
        check_scale(device, vic);
        check_tiled_nv12(device, vic);
        check_tiled_p010(device, vic);
        check_tiled_444(device, vic, tegra::Pixel444::nv24);
        check_tiled_444(device, vic, tegra::Pixel444::p410);
        return 0;
    } catch (const std::exception &error) {
        std::fprintf(stderr, "%s\n", error.what());
        return 1;
    }
}
