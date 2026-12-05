// Observe Tegra DRM calls made by one synthetic codec process.
#define _GNU_SOURCE

#include <dlfcn.h>
#include <drm/tegra_drm.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/sysmacros.h>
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

static void record_submit(unsigned long number, int fd,
                          const struct drm_tegra_channel_submit *job)
{
    prefix(number, fd, "submit.begin");
    fprintf(log_file,
            " ctx=%u words=%u cmds=%u relocs=%u in=%u out=%u sync=%u increments=%u\n",
            job->context, job->gather_data_words, job->num_cmds, job->num_bufs,
            job->syncobj_in, job->syncobj_out, job->syncpt.id, job->syncpt.increments);

    // This observer runs only with the local synthetic workload. Bound the
    // capture and retain the original counts for identifying omissions.
    if (job->gather_data_ptr && job->gather_data_words <= 16384) {
        const uint32_t *words = (const void *)(uintptr_t)job->gather_data_ptr;
        prefix(number, fd, "gather");
        for (uint32_t index = 0; index < job->gather_data_words; ++index)
            fprintf(log_file, " %08" PRIx32, words[index]);
        fputc('\n', log_file);
    }

    if (job->bufs_ptr && job->num_bufs <= 1024) {
        const struct drm_tegra_submit_buf *bufs = (const void *)(uintptr_t)job->bufs_ptr;
        for (uint32_t index = 0; index < job->num_bufs; ++index) {
            const struct drm_tegra_submit_buf *buf = &bufs[index];
            prefix(number, fd, "reloc");
            fprintf(log_file, " mapping=%u flags=%#x offset=%llu word=%u shift=%u\n",
                    buf->mapping, buf->flags,
                    (unsigned long long)buf->reloc.target_offset,
                    buf->reloc.gather_offset_words, buf->reloc.shift);
        }
    }

    if (job->cmds_ptr && job->num_cmds <= 1024) {
        const struct drm_tegra_submit_cmd *cmds = (const void *)(uintptr_t)job->cmds_ptr;
        for (uint32_t index = 0; index < job->num_cmds; ++index) {
            prefix(number, fd, "command");
            fprintf(log_file, " type=%u flags=%#x a=%u b=%u\n",
                    cmds[index].type, cmds[index].flags, cmds[index].reserved[0],
                    cmds[index].reserved[1]);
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
            const struct drm_tegra_channel_open *op = arg;
            fprintf(log_file, " class=%#x ctx=%u version=%#x", op->host1x_class,
                    op->context, op->version);
            break;
        }
        case DRM_IOCTL_TEGRA_CHANNEL_MAP: {
            const struct drm_tegra_channel_map *op = arg;
            fprintf(log_file, " ctx=%u handle=%u mapping=%u flags=%#x", op->context,
                    op->handle, op->mapping, op->flags);
            break;
        }
        case DRM_IOCTL_TEGRA_CHANNEL_SUBMIT:
        case OBSERVED_EXTENDED_SUBMIT: {
            const struct drm_tegra_channel_submit *op = arg;
            fprintf(log_file, " ctx=%u sync=%u value=%u", op->context,
                    op->syncpt.id, op->syncpt.value);
            break;
        }
        case DRM_IOCTL_TEGRA_SYNCPOINT_WAIT: {
            const struct drm_tegra_syncpoint_wait *op = arg;
            fprintf(log_file, " sync=%u threshold=%u value=%u", op->id, op->threshold,
                    op->value);
            break;
        }
        }
    }
    fputc('\n', log_file);
}

static int observes(unsigned long request, int fd)
{
    switch (request) {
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
        return fstat(fd, &state) == 0 && S_ISCHR(state.st_mode) &&
               major(state.st_rdev) == 226;
    }
    default:
        return 0;
    }
}

int ioctl(int fd, unsigned long request, ...)
{
    int incoming_errno = errno;
    va_list args;
    va_start(args, request);
    void *arg = va_arg(args, void *);
    va_end(args);

    pthread_once(&initialize_once, initialize);
    int trace = arg && log_file && observes(request, fd);
    unsigned long number = 0;
    if (trace) {
        number = atomic_fetch_add(&sequence, 1) + 1;
        if (request == DRM_IOCTL_TEGRA_CHANNEL_SUBMIT || request == OBSERVED_EXTENDED_SUBMIT) {
            flockfile(log_file);
            record_submit(number, fd, arg);
            if (request == OBSERVED_EXTENDED_SUBMIT) {
                const unsigned char *payload = arg;
                prefix(number, fd, "submit.extra");
                for (unsigned index = sizeof(struct drm_tegra_channel_submit);
                     index < _IOC_SIZE(request); ++index)
                    fprintf(log_file, " %02x", (unsigned int)payload[index]);
                fputc('\n', log_file);
            }
            fflush(log_file);
            funlockfile(log_file);
        }
    }

    errno = incoming_errno;
    int result = real_ioctl ? real_ioctl(fd, request, arg)
                            : (int)syscall(SYS_ioctl, fd, request, arg);
    int result_errno = errno;
    if (trace) {
        flockfile(log_file);
        record_result(number, fd, request, arg, result, result < 0 ? result_errno : 0);
        fflush(log_file);
        funlockfile(log_file);
    }
    errno = result_errno;
    return result;
}
