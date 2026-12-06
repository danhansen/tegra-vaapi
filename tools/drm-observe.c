// Observe Tegra DRM calls made by one synthetic codec process.
#define _GNU_SOURCE

#include <dlfcn.h>
#include "tegra_uapi.h"
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <linux/dma-buf.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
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
static int buffer_capture;
static int bitstream_capture;
static int motion_capture;
static int enc_setup_capture;
static int hevc_capture;
static int vp9_capture;
static int block_submit;

static int forward(int fd, unsigned long request, uintptr_t arg);

static void initialize(void)
{
    real_ioctl = dlsym(RTLD_NEXT, "ioctl");
    const char *path = getenv("TEGRA_DRM_TRACE");
    buffer_capture = getenv("TEGRA_DRM_BUFFERS") != NULL;
    bitstream_capture = getenv("TEGRA_DRM_H264_STREAM") != NULL;
    motion_capture = getenv("TEGRA_DRM_H264_MOTION") != NULL;
    enc_setup_capture = getenv("TEGRA_DRM_NVENC_SETUP") != NULL;
    hevc_capture = getenv("TEGRA_DRM_HEVC_SETUP") != NULL;
    vp9_capture = getenv("TEGRA_DRM_VP9_SETUP") != NULL;
    block_submit = getenv("TEGRA_DRM_BLOCK_SUBMIT") != NULL;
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

// Optional diagnostic for a dedicated synthetic workload. The ordinary
// observer records the original scheduling without an extra wait.
struct channel_record {
    int used, fd;
    uint32_t context, engine_class;
};

struct mapping_record {
    int used, fd, dma_fd;
    uint32_t context, mapping;
};

static struct channel_record channels[64];
static struct mapping_record mappings[512];

struct status_target {
    int fd;
    uint64_t offset;
    uint32_t mapping, word, method;
    dev_t device;
    ino_t inode;
    int writer_slot, ambiguous;
    int motion_fd;
    uint32_t motion_mapping, motion_word;
    uint64_t motion_offset;
    int counts_fd;
    uint32_t counts_mapping, counts_word;
    uint64_t counts_offset;
};

static struct status_target *active_status[64];

static void track_status(struct status_target *status)
{
    struct stat info;
    if (status->fd < 0 || fstat(status->fd, &info) < 0) {
        status->ambiguous = 1;
        return;
    }
    status->device = info.st_dev;
    status->inode = info.st_ino;
    int free_slot = -1;
    for (size_t i = 0; i < sizeof(active_status) / sizeof(active_status[0]); ++i) {
        struct status_target *other = active_status[i];
        if (!other && free_slot < 0)
            free_slot = (int)i;
        if (!other || other->device != status->device || other->inode != status->inode)
            continue;
        const uint64_t distance = status->offset > other->offset
            ? status->offset - other->offset : other->offset - status->offset;
        if (distance < 64)
            other->ambiguous = status->ambiguous = 1;
    }
    if (free_slot < 0)
        status->ambiguous = 1;
    else {
        status->writer_slot = free_slot;
        active_status[free_slot] = status;
    }
}

static void forget_mapping(struct mapping_record *mapping)
{
    if (mapping->dma_fd >= 0)
        close(mapping->dma_fd);
    mapping->used = 0;
}

static void forget_channel(int fd, uint32_t context)
{
    for (size_t i = 0; i < sizeof(channels) / sizeof(channels[0]); ++i)
        if (channels[i].used && channels[i].fd == fd && channels[i].context == context)
            channels[i].used = 0;
    for (size_t i = 0; i < sizeof(mappings) / sizeof(mappings[0]); ++i)
        if (mappings[i].used && mappings[i].fd == fd && mappings[i].context == context)
            forget_mapping(&mappings[i]);
}

static int mapped_fd(int fd, uint32_t context, uint32_t mapping)
{
    for (size_t i = 0; i < sizeof(mappings) / sizeof(mappings[0]); ++i) {
        if (!mappings[i].used || mappings[i].fd != fd ||
            mappings[i].context != context || mappings[i].mapping != mapping)
            continue;
        return mappings[i].dma_fd >= 0
            ? fcntl(mappings[i].dma_fd, F_DUPFD_CLOEXEC, 0) : -1;
    }
    return -1;
}

static void record_payload(unsigned long id, int drm_fd, const char *label, int dma_fd,
                           uint64_t offset, size_t length, uint32_t method,
                           uint32_t mapping, uint32_t word)
{
    enum { max_capture = 65536 };
    unsigned char *bytes = length > 0 && length <= max_capture ? malloc(length) : NULL;
    struct stat info = {0};
    const long page = sysconf(_SC_PAGESIZE);
    int ok = 0;

    if (bytes && dma_fd >= 0 && page > 0 &&
        fstat(dma_fd, &info) == 0 && info.st_size > 0 &&
        offset <= (uint64_t)info.st_size && length <= (uint64_t)info.st_size - offset) {
        const size_t delta = offset % (uint64_t)page;
        const size_t map_length = delta + length;
        void *view = mmap(NULL, map_length, PROT_READ, MAP_SHARED, dma_fd, (off_t)(offset - delta));
        if (view != MAP_FAILED) {
            struct dma_buf_sync sync = {.flags = DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ};
            if (forward(dma_fd, DMA_BUF_IOCTL_SYNC, (uintptr_t)&sync) == 0) {
                ok = snapshot((uintptr_t)view + delta, bytes, length);
                sync.flags = DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ;
                if (forward(dma_fd, DMA_BUF_IOCTL_SYNC, (uintptr_t)&sync) < 0)
                    ok = 0;
            }
            munmap(view, map_length);
        }
    }
    prefix(id, drm_fd, label);
    fprintf(log_file, " offset=%" PRIu64 " size=%zu method=%#x map=%u word=%u"
            " dev=%ju inode=%ju data", offset, length, method, mapping, word,
            (uintmax_t)info.st_dev, (uintmax_t)info.st_ino);
    if (ok)
        for (size_t i = 0; i < length; ++i)
            fprintf(log_file, " %02x", (unsigned)bytes[i]);
    else
        fputs(" unavailable", log_file);
    fputc('\n', log_file);
    free(bytes);
}

static void select_payload(unsigned long id, int fd, uint32_t context, uint32_t method,
                           const struct drm_tegra_submit_buf *reloc,
                           struct status_target *status, uint32_t codec, uint32_t picture_index)
{
    uint32_t engine = 0;
    for (size_t i = 0; i < sizeof(channels) / sizeof(channels[0]); ++i)
        if (channels[i].used && channels[i].fd == fd && channels[i].context == context)
            engine = channels[i].engine_class;

    size_t config_size = 0;
    int full_setup = 0;
    switch (engine) {
    case 0x21:
    case 0x22:
        if (method == 0x710) {
            config_size = 1024;
            full_setup = enc_setup_capture;
        }
        if (method == 0x718 && status->fd < 0) {
            status->fd = mapped_fd(fd, context, reloc->mapping);
            status->offset = reloc->reloc.target_offset;
            status->method = method;
            status->mapping = reloc->mapping;
            status->word = reloc->reloc.gather_offset_words;
            track_status(status);
        }
        break;
    case 0xf0:
    case 0xf5:
        if (method == 0x404) {
            config_size = 1024;
            full_setup = hevc_capture && codec == 7;
            if (vp9_capture && codec == 9)
                config_size = 256;
        }
        if (vp9_capture && codec == 9) {
            const uint64_t offset = reloc->reloc.target_offset;
            if (method == 0x5c4 && status->counts_fd < 0) {
                status->counts_fd = mapped_fd(fd, context, reloc->mapping);
                status->counts_offset = offset;
                status->counts_mapping = reloc->mapping;
                status->counts_word = reloc->reloc.gather_offset_words;
            } else if (method == 0x408 || method == 0x5c0 || method == 0x5d0) {
                const int dma = mapped_fd(fd, context, reloc->mapping);
                size_t length = method == 0x408 ? 65536 : method == 0x5c0 ? 3744 : 1792;
                struct stat info;
                if (dma >= 0 && fstat(dma, &info) == 0 && info.st_size > 0 &&
                    offset < (uint64_t)info.st_size && (uint64_t)info.st_size - offset < length)
                    length = (size_t)((uint64_t)info.st_size - offset);
                const char *label = method == 0x408 ? "stream.before" :
                    method == 0x5c0 ? "probabilities.before" : "tiles.before";
                record_payload(id, fd, label, dma, offset, length, method, reloc->mapping,
                               reloc->reloc.gather_offset_words);
                if (dma >= 0)
                    close(dma);
            }
        }
        // Diagnostic for the second picture of the pinned 1280x720 fixture.
        // Its colocated slot is one and the slot span is 235520 bytes.
        if (motion_capture && codec == 3 && picture_index == 1 && method == 0x414) {
            status->motion_fd = mapped_fd(fd, context, reloc->mapping);
            status->motion_offset = reloc->reloc.target_offset + 235520;
            status->motion_mapping = reloc->mapping;
            status->motion_word = reloc->reloc.gather_offset_words;
        }
        // For a generated H.264 fixture only, keep the first 64 KiB of
        // the submitted slice region and the first slice-table entries.
        if ((bitstream_capture && codec == 3 && (method == 0x408 || method == 0x410)) ||
            (hevc_capture && codec == 7 &&
             (method == 0x408 || method == 0x580 || method == 0x584 || method == 0x590))) {
            const int dma = mapped_fd(fd, context, reloc->mapping);
            size_t bytes = method == 0x408 ? 65536 : method == 0x410 ? 64 : 4096;
            struct stat info;
            const uint64_t offset = reloc->reloc.target_offset;
            if (dma >= 0 && fstat(dma, &info) == 0 && info.st_size > 0 &&
                offset < (uint64_t)info.st_size && (uint64_t)info.st_size - offset < bytes)
                bytes = (size_t)((uint64_t)info.st_size - offset);
            const char *label = method == 0x408 ? "stream.before" : method == 0x580 ? "scaling.before"
                : method == 0x584 ? "tiles.before" : "slices.before";
            record_payload(id, fd, label, dma, offset, bytes, method, reloc->mapping,
                           reloc->reloc.gather_offset_words);
            if (dma >= 0)
                close(dma);
        }
        if (method == 0x424 && status->fd < 0) {
            status->fd = mapped_fd(fd, context, reloc->mapping);
            status->offset = reloc->reloc.target_offset;
            status->method = method;
            status->mapping = reloc->mapping;
            status->word = reloc->reloc.gather_offset_words;
            track_status(status);
        }
        break;
    case 0x5d:
        if (method == 0x708)
            config_size = 2960;
        break;
    }
    if (config_size) {
        const int dma = mapped_fd(fd, context, reloc->mapping);
        const uint64_t offset = reloc->reloc.target_offset;
        struct stat backing;
        if (full_setup && dma >= 0 && fstat(dma, &backing) == 0 &&
            backing.st_size > 0 && offset < (uint64_t)backing.st_size) {
            const uint64_t available = (uint64_t)backing.st_size - offset;
            // Includes codec fields beyond the default 1 KiB setup snapshot.
            config_size = available < 65536 ? (size_t)available : 65536;
        }
        record_payload(id, fd, "config.before", dma, reloc->reloc.target_offset, config_size,
                       method, reloc->mapping, reloc->reloc.gather_offset_words);
        if (dma >= 0)
            close(dma);
    }
}

static void record_submit(unsigned long number, int fd,
                          const struct drm_tegra_channel_submit *job, struct status_target *status)
{
    prefix(number, fd, "submit.begin");
    fprintf(log_file,
            " ctx=%u words=%u cmds=%u relocs=%u in=%u out=%u sync=%u increments=%u\n",
            job->context, job->gather_data_words, job->num_cmds, job->num_bufs,
            job->syncobj_in, job->syncobj_out, job->syncpt.id, job->syncpt.increments);

    const uint32_t count = job->gather_data_words;
    uint32_t *words = count && count <= 16384 ? malloc(count * sizeof(*words)) : NULL;
    const int have_words = words && snapshot(job->gather_data_ptr, words, count * sizeof(*words));
    if (have_words) {
        prefix(number, fd, "gather");
        for (uint32_t index = 0; index < count; ++index)
            fprintf(log_file, " %08" PRIx32, words[index]);
        fputc('\n', log_file);
    } else if (count) {
        prefix(number, fd, "gather.unreadable");
        fputc('\n', log_file);
    }
    uint32_t codec = 0, picture_index = UINT32_MAX;
    if (buffer_capture && have_words)
        for (uint32_t word = 2; word < count; ++word) {
            if (words[word - 2] != 0x10100002)
                continue;
            if (words[word - 1] == 0x80)
                codec = words[word];
            else if (words[word - 1] == 0x103)
                picture_index = words[word];
        }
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
            const uint32_t word = buf.reloc.gather_offset_words;
            if (buffer_capture && have_words && word >= 2 && word < count &&
                words[word - 2] == 0x10100002)
                select_payload(number, fd, job->context, words[word - 1] * 4, &buf, status, codec, picture_index);
        }
    }

    free(words);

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
            if (buffer_capture) {
                forget_channel(fd, op.context);
                for (size_t i = 0; i < sizeof(channels) / sizeof(channels[0]); ++i)
                    if (!channels[i].used) {
                        channels[i] = (struct channel_record){1, fd, op.context, op.host1x_class};
                        break;
                    }
            }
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
            if (buffer_capture)
                forget_channel(fd, op.context);
            fprintf(log_file, " ctx=%u", op.context);
            break;
        }
        case DRM_IOCTL_TEGRA_CHANNEL_UNMAP: {
            struct drm_tegra_channel_unmap op;
            memcpy(&op, arg, sizeof(op));
            if (buffer_capture)
                for (size_t i = 0; i < sizeof(mappings) / sizeof(mappings[0]); ++i)
                    if (mappings[i].used && mappings[i].fd == fd &&
                        mappings[i].context == op.context && mappings[i].mapping == op.mapping)
                        forget_mapping(&mappings[i]);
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
            if (buffer_capture)
                for (size_t i = 0; i < sizeof(mappings) / sizeof(mappings[0]); ++i)
                    if (!mappings[i].used) {
                        struct drm_prime_handle export = {
                            .handle = op.handle, .flags = DRM_CLOEXEC, .fd = -1,
                        };
                        const int rc = forward(fd, DRM_IOCTL_PRIME_HANDLE_TO_FD, (uintptr_t)&export);
                        mappings[i] = (struct mapping_record){
                            1, fd, rc == 0 ? export.fd : -1, op.context, op.mapping,
                        };
                        struct stat backing;
                        if (rc == 0 && fstat(export.fd, &backing) == 0)
                            fprintf(log_file, " backing_dev=%ju backing_ino=%ju backing_bytes=%jd",
                                    (uintmax_t)backing.st_dev, (uintmax_t)backing.st_ino,
                                    (intmax_t)backing.st_size);
                        break;
                    }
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
    struct status_target status = {.fd = -1, .writer_slot = -1, .motion_fd = -1, .counts_fd = -1};
    unsigned long number = 0;
    if (trace) {
        number = atomic_fetch_add(&sequence, 1) + 1;
        flockfile(log_file);
        union ioctl_snapshot input;
        if (read_argument(number, fd, "ioctl.input", arg, _IOC_SIZE(request), &input)
            && submit)
            record_submit(number, fd, &input.job, &status);
        fflush(log_file);
        funlockfile(log_file);
    }

    // Reject configured dry runs before forwarding even if trace setup failed.
    const int blocked = submit && block_submit;
    errno = incoming_errno;
    int result;
    if (blocked) {
        errno = ECANCELED;
        result = -1;
    } else {
        result = forward(fd, request, arg);
    }
    int result_errno = errno;
    int waited = 0;
    uint32_t waited_syncpoint = 0, waited_threshold = 0;
    if (trace && submit) {
        flockfile(log_file);
        prefix(number, fd, "submit.return");
        fprintf(log_file, " rc=%d errno=%d%s\n", result, result < 0 ? result_errno : 0,
                blocked ? " blocked=1" : "");
        funlockfile(log_file);
    }
    if (submit && status.fd >= 0 && result == 0) {
        struct drm_tegra_channel_submit completed;
        struct timespec now;
        if (snapshot(arg, &completed, sizeof(completed)) && clock_gettime(CLOCK_MONOTONIC, &now) == 0) {
            struct drm_tegra_syncpoint_wait wait = {
                .id = completed.syncpt.id,
                .threshold = completed.syncpt.value,
                .timeout_ns = (int64_t)now.tv_sec * 1000000000 + now.tv_nsec + 2000000000LL,
            };
            waited_syncpoint = wait.id;
            waited_threshold = wait.threshold;
            flockfile(log_file);
            prefix(number, fd, "diagnostic_wait.begin");
            fprintf(log_file, " sync=%u threshold=%u\n", waited_syncpoint, waited_threshold);
            funlockfile(log_file);
            waited = forward(fd, DRM_IOCTL_TEGRA_SYNCPOINT_WAIT, (uintptr_t)&wait) == 0;
            flockfile(log_file);
            prefix(number, fd, "diagnostic_wait.end");
            fprintf(log_file, " sync=%u threshold=%u completed=%d\n",
                    waited_syncpoint, waited_threshold, waited);
            funlockfile(log_file);
        }
    }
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
        if (status.fd >= 0) {
            if (status.ambiguous) {
                prefix(number, fd, "status.overlap");
                fprintf(log_file, " map=%u offset=%" PRIu64 "\n", status.mapping, status.offset);
            }
            record_payload(number, fd, "status.after", waited && !status.ambiguous ? status.fd : -1,
                           status.offset, 64, status.method, status.mapping, status.word);
            if (status.writer_slot >= 0)
                active_status[status.writer_slot] = NULL;
            close(status.fd);
        }
        if (status.motion_fd >= 0) {
            for (size_t index = 0; index < 235520; index += 65536) {
                const size_t remaining = 235520 - index;
                record_payload(number, fd, "motion.after",
                               waited && !status.ambiguous ? status.motion_fd : -1,
                               status.motion_offset + index, remaining > 65536 ? 65536 : remaining,
                               0x414, status.motion_mapping, status.motion_word);
            }
            close(status.motion_fd);
        }
        if (status.counts_fd >= 0) {
            record_payload(number, fd, "counts.after", waited && !status.ambiguous ? status.counts_fd : -1,
                           status.counts_offset, 13264, 0x5c4, status.counts_mapping, status.counts_word);
            close(status.counts_fd);
        }
        fflush(log_file);
        funlockfile(log_file);
    }
    errno = result_errno;
    return result;
}
