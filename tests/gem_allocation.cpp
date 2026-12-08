#include "gem.hpp"
#include "nvdec_status.hpp"

#include <cerrno>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <system_error>
#include <vector>

#include <fcntl.h>
#include <linux/dma-buf.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <unistd.h>

#define CHECK(expr) do { \
    if (!(expr)) { \
        std::fprintf(stderr, "%s:%d: check failed: %s\n", __FILE__, __LINE__, #expr); \
        std::abort(); \
    } \
} while (false)

namespace {
constexpr unsigned size = 4096;
constexpr unsigned nvmap_handle = 71;
constexpr unsigned prime_handle = 81;
constexpr unsigned native_handle = 91;
constexpr auto create = _IOWR('N', 0, std::uint32_t[2]);
constexpr auto allocate = _IOW('N', 3, std::uint32_t[5]);
constexpr auto release = _IO('N', 4);
constexpr auto export_fd = _IOWR('N', 15, std::uint32_t[2]);

enum class Failure { none, open, create, allocate, export_fd, import, map };
enum class GemFailure { none, create, map_offset, map };

struct {
    Failure failure = Failure::none;
    bool fail_cached = false;
    bool fail_sync_end = false;
    GemFailure gem_failure = GemFailure::none;
    int allocator_fd = -1;
    int exported_fd = -1;
    unsigned opens = 0, creates = 0, frees = 0;
    unsigned imports = 0, prime_closes = 0;
    unsigned gem_creates = 0, gem_closes = 0;
    std::vector<unsigned> cache_modes;
    std::vector<std::uint64_t> sync_flags;
} fake;

int error(int value)
{
    errno = value;
    return -1;
}

void check_closed(int fd)
{
    if (fd >= 0)
        CHECK(fcntl(fd, F_GETFD) == -1 && errno == EBADF);
}

int fake_ioctl(int fd, unsigned long request, void *argument)
{
    auto *words = static_cast<std::uint32_t *>(argument);
    switch (request) {
    case DMA_BUF_IOCTL_SYNC:
        CHECK(fd == fake.exported_fd);
        fake.sync_flags.push_back(static_cast<dma_buf_sync *>(argument)->flags);
        if (fake.fail_sync_end && (fake.sync_flags.back() & DMA_BUF_SYNC_END))
            return error(EIO);
        return 0;
    case DRM_IOCTL_VERSION:
        std::memcpy(static_cast<drm_version *>(argument)->name, "tegra", 5);
        return 0;
    case create:
        CHECK(fd == fake.allocator_fd && words[0] == size);
        if (fake.failure == Failure::create)
            return error(ENOMEM);
        ++fake.creates;
        words[1] = nvmap_handle;
        return 0;
    case allocate:
        CHECK(fd == fake.allocator_fd && words[0] == nvmap_handle && words[1] == (1U << 30));
        fake.cache_modes.push_back(words[2] & 3);
        if (fake.failure == Failure::allocate || (fake.fail_cached && fake.cache_modes.back() == 3))
            return error(ENOMEM);
        return 0;
    case export_fd:
        CHECK(fd == fake.allocator_fd && words[1] == nvmap_handle);
        if (fake.failure == Failure::export_fd)
            return error(EMFILE);
        fake.exported_fd = fake.failure == Failure::map
            ? eventfd(0, EFD_CLOEXEC) : memfd_create("tegra-nvmap-export-test", MFD_CLOEXEC);
        CHECK(fake.exported_fd >= 0);
        if (fake.failure != Failure::map)
            CHECK(ftruncate(fake.exported_fd, size) == 0);
        words[0] = fake.exported_fd;
        return 0;
    case DRM_IOCTL_PRIME_FD_TO_HANDLE: {
        auto &prime = *static_cast<drm_prime_handle *>(argument);
        CHECK(prime.fd == fake.exported_fd);
        if (fake.failure == Failure::import)
            return error(EIO);
        ++fake.imports;
        prime.handle = prime_handle;
        return 0;
    }
    case DRM_IOCTL_TEGRA_GEM_CREATE: {
        check_closed(fake.allocator_fd);
        check_closed(fake.exported_fd);
        CHECK(fake.creates == fake.frees && fake.imports == fake.prime_closes);
        auto &gem = *static_cast<drm_tegra_gem_create *>(argument);
        CHECK(gem.size == size);
        if (fake.gem_failure == GemFailure::create)
            return error(ENOSPC);
        ++fake.gem_creates;
        gem.handle = native_handle;
        return 0;
    }
    case DRM_IOCTL_TEGRA_GEM_MMAP: {
        auto &map = *static_cast<drm_tegra_gem_mmap *>(argument);
        CHECK(map.handle == native_handle);
        if (fake.gem_failure == GemFailure::map_offset)
            return error(EIO);
        map.offset = fake.gem_failure == GemFailure::map ? 1 : 0;
        return 0;
    }
    case DRM_IOCTL_GEM_CLOSE: {
        const auto handle = static_cast<drm_gem_close *>(argument)->handle;
        CHECK(handle == prime_handle || handle == native_handle);
        ++(handle == prime_handle ? fake.prime_closes : fake.gem_closes);
        return 0;
    }
    default:
        CHECK(false);
        return -1;
    }
}

void check_allocation(Failure failure, GemFailure gem_failure = GemFailure::none,
                      bool cached = false, bool fail_cached = false)
{
    fake = {};
    fake.failure = failure;
    fake.gem_failure = gem_failure;
    fake.fail_cached = fail_cached;
    const int render = memfd_create("tegra-allocator-test", MFD_CLOEXEC);
    CHECK(render >= 0 && ftruncate(render, size) == 0);
    auto device = std::make_shared<tegra::DrmDevice>(render, tegra::Ioctl{});
    CHECK(close(render) == 0);
    using Usage = tegra::GemBuffer::Usage;
    try {
        const tegra::GemBuffer buffer(device, size, cached ? Usage::cpu_read : Usage::general);
        CHECK(gem_failure == GemFailure::none && buffer.size() == size);
        CHECK(fake.imports - fake.prime_closes == (failure == Failure::none));
    } catch (const std::system_error &error) {
        CHECK((gem_failure == GemFailure::create && error.code().value() == ENOSPC) ||
              (gem_failure == GemFailure::map_offset && error.code().value() == EIO) ||
              (gem_failure == GemFailure::map && error.code().value() == EINVAL));
    }
    CHECK(fake.opens == (fail_cached ? 2U : 1U));
    CHECK(fake.creates == fake.frees && fake.imports == fake.prime_closes);
    CHECK(fake.gem_creates == fake.gem_closes);
    CHECK(fake.gem_creates == (failure != Failure::none && gem_failure != GemFailure::create));
    if (failure != Failure::open && failure != Failure::create)
        CHECK(fake.creates == fake.opens);
    CHECK(fake.imports == (failure == Failure::none || failure == Failure::map));
    if (cached) {
        const auto expected = fail_cached ? std::vector<unsigned>{3, 1} : std::vector<unsigned>{3};
        CHECK(fake.cache_modes == expected);
    }
    check_closed(fake.allocator_fd);
    check_closed(fake.exported_fd);
}

void check_cpu_sync_directions()
{
    fake = {};
    const int render = memfd_create("tegra-cpu-sync-test", MFD_CLOEXEC);
    CHECK(render >= 0 && ftruncate(render, size) == 0);
    auto device = std::make_shared<tegra::DrmDevice>(render, tegra::Ioctl{});
    CHECK(close(render) == 0);
    auto buffer = std::make_shared<tegra::GemBuffer>(device, size);
    using Access = tegra::GemBuffer::CpuAccess;
    for (auto access : {Access::read, Access::write, Access::read_write}) {
        auto mapped = buffer->map_cpu(access);
        mapped.finish();
    }
    {
        const auto mapped = buffer->map_cpu();
    }
    CHECK((fake.sync_flags == std::vector<std::uint64_t>{
        DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ, DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ,
        DMA_BUF_SYNC_START | DMA_BUF_SYNC_WRITE, DMA_BUF_SYNC_END | DMA_BUF_SYNC_WRITE,
        DMA_BUF_SYNC_START | DMA_BUF_SYNC_RW, DMA_BUF_SYNC_END | DMA_BUF_SYNC_RW,
        DMA_BUF_SYNC_START | DMA_BUF_SYNC_RW, DMA_BUF_SYNC_END | DMA_BUF_SYNC_RW,
    }));
}
void check_status_requires_sync_end()
{
    fake = {};
    const int render = memfd_create("tegra-status-sync-test", MFD_CLOEXEC);
    CHECK(render >= 0 && ftruncate(render, size) == 0);
    auto device = std::make_shared<tegra::DrmDevice>(render, tegra::Ioctl{});
    CHECK(close(render) == 0);
    auto buffer = std::make_shared<tegra::GemBuffer>(device, size);
    const char macroblocks = 1;
    CHECK(pwrite(fake.exported_fd, &macroblocks, sizeof(macroblocks), 0) == sizeof(macroblocks));
    CHECK(tegra::NvdecStatus::read(*buffer).macroblocks == 1);
    fake.fail_sync_end = true;
    try {
        tegra::NvdecStatus::read(*buffer);
        std::abort();
    } catch (const std::system_error &error) {
        CHECK(error.code().value() == EIO);
    }
    CHECK(buffer->poisoned());
}
}

extern "C" int __wrap_open(const char *path, int flags, ...)
{
    CHECK(std::strcmp(path, "/dev/nvmap") == 0 && (flags & O_CLOEXEC));
    check_closed(fake.allocator_fd);
    ++fake.opens;
    if (fake.failure == Failure::open)
        return error(ENOENT);
    fake.allocator_fd = memfd_create("tegra-nvmap-test", MFD_CLOEXEC);
    return fake.allocator_fd;
}

extern "C" int __wrap_ioctl(int fd, unsigned long request, ...)
{
    va_list args;
    va_start(args, request);
    int result;
    if (request == release) {
        CHECK(fd == fake.allocator_fd && va_arg(args, unsigned long) == nvmap_handle);
        ++fake.frees;
        result = 0;
    } else {
        result = fake_ioctl(fd, request, va_arg(args, void *));
    }
    va_end(args);
    return result;
}

int main()
{
    for (const auto failure : {Failure::none, Failure::open, Failure::create, Failure::allocate,
                               Failure::export_fd, Failure::import, Failure::map})
        check_allocation(failure);
    for (const auto gem_failure : {GemFailure::create, GemFailure::map_offset, GemFailure::map})
        check_allocation(Failure::allocate, gem_failure);
    check_allocation(Failure::none, GemFailure::none, true);
    check_allocation(Failure::none, GemFailure::none, true, true);
    check_cpu_sync_directions();
    check_status_requires_sync_end();
}
