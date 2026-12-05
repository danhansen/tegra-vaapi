// Observe Tegra DRM calls made by one synthetic codec process.
#define _GNU_SOURCE

#include <dlfcn.h>
#include "tegra_uapi.h"
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/sysmacros.h>
#include <sys/uio.h>
#include <time.h>
#include <unistd.h>

static pthread_once_t initialize_once = PTHREAD_ONCE_INIT;
static atomic_ulong sequence;
static int (*real_ioctl)(int, unsigned long, ...);
static FILE *log_file;

static void initialize(void)
{
    real_ioctl = dlsym(RTLD_NEXT, "ioctl");
    const char *path = getenv("TEGRA_DRM_TRACE");
    if (!path)
        return;

    int fd = open(path, O_WRONLY | O_APPEND | O_CREAT | O_CLOEXEC, 0600);
    if (fd < 0)
        return;

    log_file = fdopen(fd, "a");
    if (!log_file)
        close(fd);
}

static void prefix(unsigned long number, int fd, const char *operation)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    fprintf(log_file, "%ld.%09ld tid=%ld id=%lu fd=%d %s",
            now.tv_sec, now.tv_nsec, syscall(SYS_gettid), number, fd, operation);
}

// The vendor uses a 72-byte request on Xavier. The public arguments are
// the 64-byte prefix. Log extra bytes as opaque data until identified.
#define OBSERVED_EXTENDED_SUBMIT \
    _IOC(_IOC_READ | _IOC_WRITE, DRM_IOCTL_BASE, DRM_COMMAND_BASE + 0x14, \
         sizeof(struct drm_tegra_channel_submit) + 8)

_Static_assert(sizeof(struct drm_tegra_channel_submit) == 64,
               "observer requires the verified Tegra submission prefix");

static int snapshot(uintptr_t address, void *out, size_t size)
{
    if (!address || size == 0 || UINTPTR_MAX - address < size - 1)
        return 0;
    struct iovec destination = {out, size};
    struct iovec source = {(void *)address, size};
    return process_vm_readv(getpid(), &destination, 1, &source, 1, 0) ==
           (ssize_t)size;
}

union ioctl_snapshot {
    struct drm_tegra_channel_submit job;
    unsigned char bytes[72];
};

static int read_argument(unsigned long number, int fd, const char *operation,
                         uintptr_t arg, size_t size, union ioctl_snapshot *payload)
{
    prefix(number, fd, operation);
    if (size > sizeof(payload->bytes) || !snapshot(arg, payload->bytes, size)) {
        fputs(" unreadable\n", log_file);
        return 0;
    }
    for (size_t index = 0; index < size; ++index)
        fprintf(log_file, " %02x", (unsigned int)payload->bytes[index]);
    fputc('\n', log_file);
    return 1;
}

static void record_submit(unsigned long number, int fd,
                          const struct drm_tegra_channel_submit *job)
{
    prefix(number, fd, "submit.begin");
    fprintf(log_file,
            " ctx=%u words=%u cmds=%u relocs=%u in=%u out=%u sync=%u increments=%u\n",
            job->context, job->gather_data_words, job->num_cmds, job->num_bufs,
            job->syncobj_in, job->syncobj_out, job->syncpt.id, job->syncpt.increments);

    const uint32_t count = job->gather_data_words;
    uint32_t *words = count && count <= 16384 ? malloc(count * sizeof(*words)) : NULL;
    if (words && snapshot(job->gather_data_ptr, words, count * sizeof(*words))) {
        prefix(number, fd, "gather");
        for (uint32_t index = 0; index < count; ++index)
            fprintf(log_file, " %08" PRIx32, words[index]);
        fputc('\n', log_file);
    } else if (count) {
        prefix(number, fd, "gather.unreadable");
        fputc('\n', log_file);
    }
    free(words);

    if (job->bufs_ptr && job->num_bufs <= 1024) {
        for (uint32_t index = 0; index < job->num_bufs; ++index) {
            struct drm_tegra_submit_buf buf;
            uintptr_t address = job->bufs_ptr + index * sizeof(buf);
            if (address < job->bufs_ptr || !snapshot(address, &buf, sizeof(buf))) {
                prefix(number, fd, "reloc.unreadable");
                fputc('\n', log_file);
                break;
            }
            prefix(number, fd, "reloc");
            fprintf(log_file, " mapping=%u flags=%#x offset=%llu word=%u shift=%u\n",
                    buf.mapping, buf.flags,
                    (unsigned long long)buf.reloc.target_offset,
                    buf.reloc.gather_offset_words, buf.reloc.shift);
        }
    }

    if (job->cmds_ptr && job->num_cmds <= 1024) {
        for (uint32_t index = 0; index < job->num_cmds; ++index) {
            struct drm_tegra_submit_cmd cmd;
            uintptr_t address = job->cmds_ptr + index * sizeof(cmd);
            if (address < job->cmds_ptr || !snapshot(address, &cmd, sizeof(cmd))) {
                prefix(number, fd, "command.unreadable");
                fputc('\n', log_file);
                break;
            }
            prefix(number, fd, "command");
            fprintf(log_file, " type=%u flags=%#x a=%u b=%u\n",
                    cmd.type, cmd.flags, cmd.reserved[0], cmd.reserved[1]);
        }
    }
}

static void record_result(unsigned long number, int fd, unsigned long request,
                          const void *arg, int result, int error)
{
    prefix(number, fd, "ioctl.end");
    fprintf(log_file, " request=%#lx rc=%d errno=%d", request, result, error);
    if (result == 0) {
        switch (request) {
        case DRM_IOCTL_TEGRA_CHANNEL_OPEN: {
            struct drm_tegra_channel_open op;
            memcpy(&op, arg, sizeof(op));
            fprintf(log_file, " class=%#x ctx=%u version=%#x", op.host1x_class,
                    op.context, op.version);
            break;
        }
        case DRM_IOCTL_PRIME_FD_TO_HANDLE: {
            struct drm_prime_handle op;
            memcpy(&op, arg, sizeof(op));
            fprintf(log_file, " dmafd=%d handle=%u", op.fd, op.handle);
            break;
        }
        case DRM_IOCTL_TEGRA_CHANNEL_CLOSE: {
            struct drm_tegra_channel_close op;
            memcpy(&op, arg, sizeof(op));
            fprintf(log_file, " ctx=%u", op.context);
            break;
        }
        case DRM_IOCTL_TEGRA_CHANNEL_UNMAP: {
            struct drm_tegra_channel_unmap op;
            memcpy(&op, arg, sizeof(op));
            fprintf(log_file, " ctx=%u mapping=%u", op.context, op.mapping);
            break;
        }
        case DRM_IOCTL_TEGRA_SYNCPOINT_ALLOCATE:
        case DRM_IOCTL_TEGRA_SYNCPOINT_FREE: {
            struct drm_tegra_syncpoint_allocate op;
            memcpy(&op, arg, sizeof(op));
            fprintf(log_file, " sync=%u", op.id);
            break;
        }
        case DRM_IOCTL_TEGRA_CHANNEL_MAP: {
            struct drm_tegra_channel_map op;
            memcpy(&op, arg, sizeof(op));
            fprintf(log_file, " ctx=%u handle=%u mapping=%u flags=%#x", op.context,
                    op.handle, op.mapping, op.flags);
            break;
        }
        case DRM_IOCTL_TEGRA_CHANNEL_SUBMIT:
        case OBSERVED_EXTENDED_SUBMIT: {
            struct drm_tegra_channel_submit op;
            memcpy(&op, arg, sizeof(op));
            fprintf(log_file, " ctx=%u sync=%u value=%u", op.context,
                    op.syncpt.id, op.syncpt.value);
            break;
        }
        case DRM_IOCTL_TEGRA_SYNCPOINT_WAIT: {
            struct drm_tegra_syncpoint_wait op;
            memcpy(&op, arg, sizeof(op));
            fprintf(log_file, " sync=%u threshold=%u value=%u", op.id, op.threshold,
                    op.value);
            break;
        }
        }
    }
    fputc('\n', log_file);
}

static int forward(int fd, unsigned long request, uintptr_t arg)
{
    return real_ioctl ? real_ioctl(fd, request, arg) : (int)syscall(SYS_ioctl, fd, request, arg);
}

static int observes(unsigned long request, int fd)
{
    switch (request) {
    case DRM_IOCTL_PRIME_FD_TO_HANDLE:
    case DRM_IOCTL_TEGRA_CHANNEL_OPEN:
    case DRM_IOCTL_TEGRA_CHANNEL_CLOSE:
    case DRM_IOCTL_TEGRA_CHANNEL_MAP:
    case DRM_IOCTL_TEGRA_CHANNEL_UNMAP:
    case DRM_IOCTL_TEGRA_CHANNEL_SUBMIT:
    case OBSERVED_EXTENDED_SUBMIT:
    case DRM_IOCTL_TEGRA_SYNCPOINT_ALLOCATE:
    case DRM_IOCTL_TEGRA_SYNCPOINT_FREE:
    case DRM_IOCTL_TEGRA_SYNCPOINT_WAIT: {
        struct stat state;
        if (fstat(fd, &state) < 0 || !S_ISCHR(state.st_mode) || major(state.st_rdev) != 226)
            return 0;
        char name[32] = "";
        struct drm_version version = {.name_len = sizeof(name) - 1, .name = name};
        return forward(fd, DRM_IOCTL_VERSION, (uintptr_t)&version) == 0 &&
               strcmp(name, "tegra") == 0;
    }
    default:
        return 0;
    }
}

// On Linux AArch64 and x86-64, forward the third argument register
// verbatim. This preserves pointer, integer and ignored arguments without
// consuming a variadic argument that might not exist.
#if !defined(__aarch64__) && !defined(__x86_64__)
#error "Verify the ioctl ABI before porting this observer"
#endif
int observe_ioctl(int fd, unsigned long request, uintptr_t arg) __asm__("ioctl");

int observe_ioctl(int fd, unsigned long request, uintptr_t arg)
{
    int incoming_errno = errno;
    pthread_once(&initialize_once, initialize);
    int trace = arg && log_file && observes(request, fd);
    int submit = request == DRM_IOCTL_TEGRA_CHANNEL_SUBMIT ||
                 request == OBSERVED_EXTENDED_SUBMIT;
    unsigned long number = 0;
    if (trace) {
        number = atomic_fetch_add(&sequence, 1) + 1;
        flockfile(log_file);
        union ioctl_snapshot input;
        if (read_argument(number, fd, "ioctl.input", arg, _IOC_SIZE(request), &input)
            && submit)
            record_submit(number, fd, &input.job);
        fflush(log_file);
        funlockfile(log_file);
    }

    errno = incoming_errno;
    int result = forward(fd, request, arg);
    int result_errno = errno;
    if (trace) {
        union ioctl_snapshot output;
        flockfile(log_file);
        if (read_argument(number, fd, "ioctl.output", arg, _IOC_SIZE(request), &output))
            record_result(number, fd, request, &output, result, result < 0 ? result_errno : 0);
        else {
            prefix(number, fd, "ioctl.end");
            fprintf(log_file, " request=%#lx rc=%d errno=%d unreadable\n",
                    request, result, result < 0 ? result_errno : 0);
        }
        fflush(log_file);
        funlockfile(log_file);
    }
    errno = result_errno;
    return result;
}
