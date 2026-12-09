// Observe Tegra DRM calls made by one synthetic codec process.
#define _GNU_SOURCE

#include <dlfcn.h>
#include "tegra_uapi.h"
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <linux/dma-buf.h>
#include <limits.h>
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
static size_t motion_slot_bytes;
static int enc_setup_capture;
static int enc_rate_capture;
static int hevc_encode_reconstruction;
static int vp9_encode_capture;
static int nvjpg_capture;
static int hevc_capture;
static int mpeg2_capture;
static int vc1_capture;
static int mpeg4_capture, mpeg4_reconstruction;
static int vp9_capture;
static int vp9_segments;
static int vp8_capture;
static int block_submit;
static int nvmap_capture;
static int nvmap_exports_only;
static int cpu_sync_capture;
static dev_t nvmap_device;
static unsigned vic_guard_stride, vic_guard_height, vic_guard_coded_height;
static atomic_int fail_first_gem;
static atomic_int fail_after_first_wait;
static atomic_int fail_allocations;
static const char *fail_allocations_file;

// A fixture can ask for the threshold of its next successfully submitted
// job. The fixture arms again only after finishing its polls and teardown.
// Polling this threshold does not change the submission or its wait.
static atomic_int pending_probe_state;
static int pending_probe_fd;
static struct drm_tegra_syncpoint_wait pending_probe_wait;

static int forward(int fd, unsigned long request, uintptr_t arg);

// Parse decimal dimensions without depending on glibc's C23 scanf ABI.
static int read_dimension(const char **cursor, char delimiter, unsigned *value)
{
    const char *p = *cursor;
    unsigned number = 0;
    if (*p < '0' || *p > '9')
        return 0;
    while (*p >= '0' && *p <= '9' && number <= 16384)
        number = 10 * number + (unsigned)(*p++ - '0');
    if (number > 16384 || *p != delimiter)
        return 0;
    *value = number;
    *cursor = delimiter ? p + 1 : p;
    return 1;
}

static void initialize(void)
{
    real_ioctl = dlsym(RTLD_NEXT, "ioctl");
    const char *path = getenv("TEGRA_DRM_TRACE");
    buffer_capture = getenv("TEGRA_DRM_BUFFERS") != NULL;
    bitstream_capture = getenv("TEGRA_DRM_H264_STREAM") != NULL;
    const char *motion = getenv("TEGRA_DRM_H264_MOTION");
    if (motion) {
        // Preserve the pinned 1280x720 diagnostic for flag-only callers.
        motion_slot_bytes = 235520;
        const unsigned limit = 1U << 20;
        unsigned bytes = 0;
        while (*motion >= '0' && *motion <= '9' && bytes <= limit)
            bytes = 10 * bytes + (unsigned)(*motion++ - '0');
        if (!*motion && bytes >= 256 && bytes <= limit && bytes % 256 == 0)
            motion_slot_bytes = bytes;
    }
    enc_setup_capture = getenv("TEGRA_DRM_NVENC_SETUP") != NULL;
    enc_rate_capture = getenv("TEGRA_DRM_NVENC_RC") != NULL;
    hevc_encode_reconstruction = getenv("TEGRA_DRM_HEVC_ENCODE_RECON") != NULL;
    vp9_encode_capture = getenv("TEGRA_DRM_VP9_ENCODE") != NULL;
    nvjpg_capture = getenv("TEGRA_DRM_NVJPG") != NULL;
    hevc_capture = getenv("TEGRA_DRM_HEVC_SETUP") != NULL;
    mpeg2_capture = getenv("TEGRA_DRM_MPEG2_SETUP") != NULL;
    vc1_capture = getenv("TEGRA_DRM_VC1_SETUP") != NULL;
    mpeg4_capture = getenv("TEGRA_DRM_MPEG4_SETUP") != NULL;
    mpeg4_reconstruction = getenv("TEGRA_DRM_MPEG4_RECON") != NULL;
    vp9_capture = getenv("TEGRA_DRM_VP9_SETUP") != NULL;
    vp9_segments = getenv("TEGRA_DRM_VP9_SEGMENTS") != NULL;
    vp8_capture = getenv("TEGRA_DRM_VP8_SETUP") != NULL;
    block_submit = getenv("TEGRA_DRM_BLOCK_SUBMIT") != NULL;
    cpu_sync_capture = getenv("TEGRA_DRM_CPU_SYNC") != NULL;
    nvmap_capture = getenv("TEGRA_DRM_NVMAP") != NULL;
    nvmap_exports_only = getenv("TEGRA_DRM_NVMAP_EXPORTS_ONLY") != NULL;
    if (nvmap_exports_only) {
        struct stat device;
        if (stat("/dev/nvmap", &device) == 0 && S_ISCHR(device.st_mode))
            nvmap_device = device.st_rdev;
    }
    const char *rows = getenv("TEGRA_DRM_VIC_GUARD_ROWS");
    unsigned stride, height, coded_height;
    if (block_submit && rows && strlen(rows) < 24 &&
        read_dimension(&rows, ':', &stride) && read_dimension(&rows, ':', &height) &&
        read_dimension(&rows, '\0', &coded_height) &&
        stride && height >= 2 && height % 2 == 0 &&
        coded_height >= height && coded_height % 2 == 0) {
        vic_guard_stride = stride;
        vic_guard_height = height;
        vic_guard_coded_height = coded_height;
    }
    atomic_store(&fail_first_gem, getenv("TEGRA_DRM_FAIL_FIRST_GEM") != NULL);
    atomic_store(&fail_after_first_wait, getenv("TEGRA_DRM_FAIL_AFTER_FIRST_WAIT") != NULL);
    atomic_store(&fail_allocations, getenv("TEGRA_DRM_FAIL_ALLOCATIONS") != NULL);
    fail_allocations_file = getenv("TEGRA_DRM_FAIL_ALLOCATIONS_FILE");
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
    uint32_t context, mapping, permissions;
};

static struct channel_record channels[64];
static struct mapping_record mappings[512];

struct after_target {
    int fd;
    uint64_t offset;
    size_t length;
    uint32_t mapping, word, method;
    dev_t device;
    ino_t inode;
    int writer_slot, ambiguous;
};

// Bounded prefixes are enough to distinguish firmware packet syntax and
// persistent tables from transient VP9 workspaces.
static const struct {
    uint32_t method;
    size_t bytes;
} vp9_encode_samples[] = {
    {0x71c, 32768}, {0x524, 4096}, {0x528, 4096}, {0x52c, 4096}, {0x530, 4096},
    {0x534, 4096}, {0x538, 4096}, {0x53c, 4096}, {0x750, 4096},
};

struct status_target {
    struct after_target status, motion, motion_writer, counts, jpeg_packet, enc_rate, vp9_setup;
    struct after_target vp8_setup, vp8_probabilities, vp8_history;
    struct after_target vp9_segment_input, vp9_segment_output;
    struct after_target mpeg4_luma, mpeg4_chroma;
    struct after_target hevc_encode_luma, hevc_encode_chroma;
    struct after_target vp9_encode[sizeof(vp9_encode_samples) / sizeof(vp9_encode_samples[0])];
};

static struct after_target *active_targets[128];
static int capture_unreliable;

static int overlaps(const struct after_target *a, const struct after_target *b)
{
    if (a->device != b->device || a->inode != b->inode)
        return 0;
    return a->offset <= b->offset ? b->offset - a->offset < a->length
                                  : a->offset - b->offset < b->length;
}

static void track_target(struct after_target *target)
{
    struct stat info;
    if (fstat(target->fd, &info) < 0 || info.st_size <= 0 ||
        target->offset > (uint64_t)info.st_size ||
        target->length > (uint64_t)info.st_size - target->offset) {
        // Without a valid interval we cannot rule out concurrent writes
        // into another sample from the same object.
        target->ambiguous = 1;
        capture_unreliable = 1;
        return;
    }
    target->device = info.st_dev;
    target->inode = info.st_ino;
    int free_slot = -1;
    for (size_t i = 0; i < sizeof(active_targets) / sizeof(active_targets[0]); ++i) {
        struct after_target *other = active_targets[i];
        if (!other && free_slot < 0)
            free_slot = (int)i;
        if (other && overlaps(target, other))
            other->ambiguous = target->ambiguous = 1;
    }
    if (free_slot < 0)
        // The untracked target may overlap any subsequent target.
        capture_unreliable = 1;
    else {
        target->writer_slot = free_slot;
        active_targets[free_slot] = target;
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

static const struct mapping_record *find_mapping(int fd, uint32_t context, uint32_t mapping)
{
    for (size_t i = 0; i < sizeof(mappings) / sizeof(mappings[0]); ++i)
        if (mappings[i].used && mappings[i].fd == fd &&
            mappings[i].context == context && mappings[i].mapping == mapping)
            return &mappings[i];
    return NULL;
}

static int mapped_fd(int fd, uint32_t context, uint32_t mapping)
{
    const struct mapping_record *record = find_mapping(fd, context, mapping);
    return record && record->dma_fd >= 0 ? fcntl(record->dma_fd, F_DUPFD_CLOEXEC, 0) : -1;
}

// This is only used for an observer-owned, bounds-checked DMA-BUF mmap.
// process_vm_readv can reject PFN mappings that ordinary CPU loads can
// read. A buffered pipe uses copy_from_user and contains a fault without
// installing signal handlers or dereferencing arbitrary trace pointers.
static int snapshot_mapped(const unsigned char *source, unsigned char *target, size_t length)
{
    int descriptors[2];
    if (pipe2(descriptors, O_CLOEXEC | O_NONBLOCK) < 0)
        return 0;
    int failed = 0;
    while (length && !failed) {
        const size_t chunk = length < PIPE_BUF ? length : PIPE_BUF;
        ssize_t sent;
        do {
            sent = write(descriptors[1], source, chunk);
        } while (sent < 0 && errno == EINTR);
        if (sent != (ssize_t)chunk) {
            failed = sent < 0 ? errno : EIO;
            break;
        }
        size_t received = 0;
        while (received < chunk) {
            const ssize_t got = read(descriptors[0], target + received, chunk - received);
            if (got > 0)
                received += got;
            else if (!got || errno != EINTR) {
                failed = got < 0 ? errno : EIO;
                break;
            }
        }
        source += chunk;
        target += chunk;
        length -= chunk;
    }
    close(descriptors[0]);
    close(descriptors[1]);
    if (failed)
        errno = failed;
    return !failed;
}

static void record_payload(unsigned long id, int drm_fd, const char *label, int dma_fd,
                           uint64_t offset, size_t length, uint32_t method,
                           uint32_t mapping, uint32_t word)
{
    enum { max_capture = 65536 };
    unsigned char *bytes = length > 0 && length <= max_capture ? malloc(length) : NULL;
    struct stat info = {0};
    const long page = sysconf(_SC_PAGESIZE);
    int ok = 0, failure = 0;
    const char *capture = "bounds";

    if (bytes && dma_fd >= 0 && page > 0 &&
        fstat(dma_fd, &info) == 0 && info.st_size > 0 &&
        offset <= (uint64_t)info.st_size && length <= (uint64_t)info.st_size - offset) {
        // Tegra GEM exports can map from the object start even for a
        // nonzero file offset. The guarded VIC samples need exact rows.
        const uint64_t base = strcmp(label, "vic.input.before") == 0
            ? 0 : offset - offset % (uint64_t)page;
        const size_t delta = offset - base;
        const size_t map_length = delta + length;
        void *view = mmap(NULL, map_length, PROT_READ, MAP_SHARED, dma_fd, (off_t)base);
        if (view == MAP_FAILED) {
            capture = "mmap";
            failure = errno;
        } else {
            struct dma_buf_sync sync = {.flags = DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ};
            if (forward(dma_fd, DMA_BUF_IOCTL_SYNC, (uintptr_t)&sync) < 0) {
                capture = "sync.start";
                failure = errno;
            } else {
                const unsigned char *source = (const unsigned char *)view + delta;
                capture = "process_vm_readv";
                ok = snapshot((uintptr_t)source, bytes, length);
                if (!ok) {
                    capture = "copy_from_user";
                    ok = snapshot_mapped(source, bytes, length);
                    if (!ok)
                        failure = errno;
                }
                sync.flags = DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ;
                if (forward(dma_fd, DMA_BUF_IOCTL_SYNC, (uintptr_t)&sync) < 0) {
                    capture = "sync.end";
                    failure = errno;
                    ok = 0;
                }
            }
            munmap(view, map_length);
        }
    }
    prefix(id, drm_fd, label);
    fprintf(log_file, " offset=%" PRIu64 " size=%zu method=%#x map=%u word=%u"
            " dev=%ju inode=%ju capture=%s capture_errno=%d data", offset, length, method, mapping, word,
            (uintmax_t)info.st_dev, (uintmax_t)info.st_ino, capture, failure);
    if (ok)
        for (size_t i = 0; i < length; ++i)
            fprintf(log_file, " %02x", (unsigned)bytes[i]);
    else
        fputs(" unavailable", log_file);
    fputc('\n', log_file);
    free(bytes);
}

static int before_capture_safe(int dma, uint64_t offset, size_t length)
{
    if (capture_unreliable)
        return 0;
    struct stat info;
    if (dma >= 0 && fstat(dma, &info) == 0 && info.st_size > 0) {
        const struct after_target requested = {
            .device = info.st_dev, .inode = info.st_ino, .offset = offset, .length = length,
        };
        for (size_t i = 0; i < sizeof(active_targets) / sizeof(active_targets[0]); ++i)
            if (active_targets[i] && overlaps(&requested, active_targets[i]))
                return 0;
    }
    return 1;
}

static void record_before(unsigned long id, int fd, const char *label, int dma,
                          uint64_t offset, size_t length, uint32_t method, uint32_t mapping, uint32_t word)
{
    const int stable = before_capture_safe(dma, offset, length);
    if (!stable) {
        prefix(id, fd, capture_unreliable ? "payload.before_unreliable" : "payload.before_overlap");
        fprintf(log_file, " sample=%s map=%u offset=%" PRIu64 " size=%zu\n",
                label, mapping, offset, length);
    }
    record_payload(id, fd, label, stable ? dma : -1, offset, length, method, mapping, word);
}

static void record_mapping_payload(unsigned long id, int fd, uint32_t context, uint32_t method,
                                   const struct drm_tegra_submit_buf *reloc,
                                   const char *label, size_t length, int clamp)
{
    const int dma = mapped_fd(fd, context, reloc->mapping);
    const uint64_t offset = reloc->reloc.target_offset;
    struct stat info;
    if (clamp && dma >= 0 && fstat(dma, &info) == 0 && info.st_size > 0 &&
        offset < (uint64_t)info.st_size && (uint64_t)info.st_size - offset < length)
        length = (size_t)((uint64_t)info.st_size - offset);
    record_before(id, fd, label, dma, offset, length, method, reloc->mapping,
                  reloc->reloc.gather_offset_words);
    if (dma >= 0)
        close(dma);
}

static void select_after(int fd, uint32_t context, uint32_t method, const struct drm_tegra_submit_buf *reloc,
                         struct after_target *target, uint64_t relative, size_t length, int clamp)
{
    if (target->fd >= 0 || relative > UINT64_MAX - reloc->reloc.target_offset)
        return;
    const int dma = mapped_fd(fd, context, reloc->mapping);
    if (dma < 0)
        return;
    const uint64_t offset = reloc->reloc.target_offset + relative;
    struct stat info;
    if (clamp && fstat(dma, &info) == 0 && info.st_size > 0 &&
        offset < (uint64_t)info.st_size && (uint64_t)info.st_size - offset < length)
        length = (size_t)((uint64_t)info.st_size - offset);
    *target = (struct after_target){
        .fd = dma, .offset = offset, .length = length, .mapping = reloc->mapping,
        .word = reloc->reloc.gather_offset_words, .method = method, .writer_slot = -1,
    };
    track_target(target);
}

static int has_after_targets(const struct status_target *target)
{
    for (size_t i = 0; i < sizeof(target->vp9_encode) / sizeof(target->vp9_encode[0]); ++i)
        if (target->vp9_encode[i].fd >= 0)
            return 1;
    return target->mpeg4_luma.fd >= 0 || target->mpeg4_chroma.fd >= 0 ||
           target->hevc_encode_luma.fd >= 0 || target->hevc_encode_chroma.fd >= 0 ||
           target->status.fd >= 0 || target->enc_rate.fd >= 0 || target->motion.fd >= 0 || target->motion_writer.fd >= 0 ||
           target->counts.fd >= 0 || target->jpeg_packet.fd >= 0 || target->vp8_setup.fd >= 0 ||
           target->vp8_probabilities.fd >= 0 || target->vp8_history.fd >= 0 ||
           target->vp9_segment_input.fd >= 0 || target->vp9_segment_output.fd >= 0 ||
           target->vp9_setup.fd >= 0;
}

static void release_target(struct after_target *target)
{
    if (target->fd < 0)
        return;
    if (target->writer_slot >= 0)
        active_targets[target->writer_slot] = NULL;
    close(target->fd);
}

static void record_after(unsigned long id, int fd, const char *label, struct after_target *target,
                         int finished)
{
    if (target->fd < 0)
        return;
    if (target->ambiguous) {
        prefix(id, fd, "payload.overlap");
        fprintf(log_file, " sample=%s map=%u offset=%" PRIu64 " size=%zu\n",
                label, target->mapping, target->offset, target->length);
    }
    const int safe_fd = finished && !target->ambiguous && !capture_unreliable ? target->fd : -1;
    for (size_t index = 0; index < target->length; index += 65536) {
        const size_t left = target->length - index;
        record_payload(id, fd, label, safe_fd, target->offset + index,
                       left < 65536 ? left : 65536, target->method, target->mapping, target->word);
    }
    release_target(target);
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
        if (method == 0x718)
            select_after(fd, context, method, reloc, &status->status, 0, 64, 0);
        if (enc_rate_capture && method == 0x724 && (codec == 1 || codec == 3)) {
            record_mapping_payload(id, fd, context, method, reloc, "nvenc.rc.before", 512, 1);
            select_after(fd, context, method, reloc, &status->enc_rate, 0, 512, 1);
        }
        if (hevc_encode_reconstruction && codec == 3 && (method == 0x730 || method == 0x74c)) {
            struct after_target *target = method == 0x730 ? &status->hevc_encode_luma : &status->hevc_encode_chroma;
            // Bound each snapshot for the 320x240 reconstruction fixtures.
            select_after(fd, context, method, reloc, target, 0, 256 * 1024, 1);
        }
        if (vp9_encode_capture && codec == 4) {
            for (size_t i = 0; i < sizeof(vp9_encode_samples) / sizeof(vp9_encode_samples[0]); ++i) {
                if (vp9_encode_samples[i].method != method)
                    continue;
                const size_t size = vp9_encode_samples[i].bytes;
                if (method != 0x71c)
                    record_mapping_payload(id, fd, context, method, reloc, "vp9.encode.before", size, 1);
                select_after(fd, context, method, reloc, &status->vp9_encode[i], 0, size, 1);
                break;
            }
        }
        break;
    case 0xc0:
        if (nvjpg_capture && (codec == 1 || codec == 2)) {
            if (method == 0x708)
                record_mapping_payload(id, fd, context, method, reloc, "config.before", 4096, 1);
            else if (method == 0x70c)
                select_after(fd, context, method, reloc, &status->status, 0, 128, 1);
            else if (method == 0x710) {
                record_mapping_payload(id, fd, context, method, reloc, "jpeg.packet.before",
                                       codec == 1 ? 32768 : 1024, 1);
                if (codec == 2)
                    select_after(fd, context, method, reloc, &status->jpeg_packet, 0, 32768, 1);
            }
        }
        break;
    case 0xf0:
    case 0xf5:
        if (method == 0x404 && !(vp8_capture && codec == 5)) {
            config_size = 1024;
            full_setup = hevc_capture && codec == 7;
            if (vp9_capture && codec == 9)
                config_size = 256;
        }
        if (vp8_capture && codec == 5) {
            switch (method) {
            case 0x404:
                record_mapping_payload(id, fd, context, method, reloc, "config.before", 0xc0, 0);
                select_after(fd, context, method, reloc, &status->vp8_setup, 0, 0xc0, 0);
                break;
            case 0x408:
                record_mapping_payload(id, fd, context, method, reloc, "stream.before", 65536, 1);
                break;
            case 0x418:
                record_mapping_payload(id, fd, context, method, reloc, "history.before", 65536, 1);
                select_after(fd, context, method, reloc, &status->vp8_history, 0, 65536, 1);
                break;
            case 0x540:
                record_mapping_payload(id, fd, context, method, reloc, "probabilities.before", 0x4b00, 0);
                select_after(fd, context, method, reloc, &status->vp8_probabilities, 0, 0x4b00, 0);
                break;
            case 0x544:
                record_mapping_payload(id, fd, context, method, reloc, "control.before", 65536, 1);
                break;
            }
        }
        if (((mpeg2_capture && codec == 1) || (vc1_capture && codec == 2)) &&
            (method == 0x408 || method == 0x410)) {
            const int stream = method == 0x408;
            record_mapping_payload(id, fd, context, method, reloc,
                                   stream ? "stream.before" : "slices.before", stream ? 65536 : 4096, 1);
        }
        if (mpeg4_reconstruction && codec == 4 && (method == 0x430 || method == 0x474)) {
            struct after_target *target = method == 0x430 ? &status->mpeg4_luma : &status->mpeg4_chroma;
            // Bound captures of the split-field qualification fixtures.
            select_after(fd, context, method, reloc, target, 0, 512 * 1024, 1);
        }
        if (mpeg4_capture && codec == 4 && method == 0x408)
            record_mapping_payload(id, fd, context, method, reloc, "stream.before", 65536, 1);
        if (vp9_capture && codec == 9) {
            if (method == 0x5c4) {
                select_after(fd, context, method, reloc, &status->counts, 0, 13264, 0);
            } else if (method == 0x408 || method == 0x5c0 || method == 0x5d0) {
                const size_t length = method == 0x408 ? 65536 : method == 0x5c0 ? 3744 : 1792;
                const char *label = method == 0x408 ? "stream.before" :
                    method == 0x5c0 ? "probabilities.before" : "tiles.before";
                record_mapping_payload(id, fd, context, method, reloc, label, length, 1);
            }
        }
        if (vp9_segments && codec == 9 && (method == 0x5c8 || method == 0x5cc)) {
            const int output = method == 0x5cc;
            record_mapping_payload(id, fd, context, method, reloc,
                                   output ? "segment.output.before" : "segment.input.before", 65536, 1);
            // Treat both read-write mappings as possible firmware writes.
            struct after_target *target = output ? &status->vp9_segment_output : &status->vp9_segment_input;
            select_after(fd, context, method, reloc, target, 0, 65536, 1);
        }
        // Capture the second synthetic picture, whose colocated slot is one.
        if (motion_slot_bytes && codec == 3 && method == 0x414) {
            if (picture_index == 1)
                select_after(fd, context, method, reloc, &status->motion,
                             motion_slot_bytes, motion_slot_bytes, 0);
            else
                // Other pictures can overwrite the retained sample. Track
                // their whole colocated mapping without dumping its bytes.
                select_after(fd, context, method, reloc, &status->motion_writer, 0, SIZE_MAX, 1);
        }
        // For a generated H.264 fixture only, keep the first 64 KiB of
        // the submitted slice region and the first slice-table entries.
        if ((bitstream_capture && codec == 3 && (method == 0x408 || method == 0x410)) ||
            (hevc_capture && codec == 7 &&
             (method == 0x408 || method == 0x580 || method == 0x584 || method == 0x590))) {
            const size_t bytes = method == 0x408 ? 65536 : method == 0x410 ? 64 : 4096;
            const char *label = method == 0x408 ? "stream.before" : method == 0x580 ? "scaling.before"
                : method == 0x584 ? "tiles.before" : "slices.before";
            record_mapping_payload(id, fd, context, method, reloc, label, bytes, 1);
        }
        if (method == 0x424)
            select_after(fd, context, method, reloc, &status->status, 0, 64, 0);
        break;
    case 0x5d:
        if (method == 0x708)
            config_size = 2960;
        if (vic_guard_stride && (method == 0x1200 || method == 0x1204)) {
            const unsigned visible_rows = vic_guard_height >> (method == 0x1204);
            const size_t edge_rows = vic_guard_coded_height > vic_guard_height ? 2 : 1;
            const uint64_t offset = reloc->reloc.target_offset;
            const uint64_t edge = (uint64_t)(visible_rows - 1) * vic_guard_stride;
            const int dma = mapped_fd(fd, context, reloc->mapping);
            record_before(id, fd, "vic.input.before", dma, offset, vic_guard_stride,
                          method, reloc->mapping, reloc->reloc.gather_offset_words);
            if (edge <= UINT64_MAX - offset)
                record_before(id, fd, "vic.input.before", dma, offset + edge, edge_rows * vic_guard_stride,
                              method, reloc->mapping, reloc->reloc.gather_offset_words);
            if (dma >= 0)
                close(dma);
        }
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
        record_before(id, fd, "config.before", dma, reloc->reloc.target_offset, config_size,
                      method, reloc->mapping, reloc->reloc.gather_offset_words);
        if (dma >= 0)
            close(dma);
        if (full_setup && codec == 4 && (engine == 0x21 || engine == 0x22) && method == 0x710) {
            const struct mapping_record *record = find_mapping(fd, context, reloc->mapping);
            if (record && record->permissions == DRM_TEGRA_CHANNEL_MAP_READ)
                select_after(fd, context, method, reloc, &status->vp9_setup, 0, config_size, 0);
        }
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
        case DRM_IOCTL_TEGRA_GEM_CREATE: {
            struct drm_tegra_gem_create op;
            memcpy(&op, arg, sizeof(op));
            fprintf(log_file, " handle=%u", op.handle);
            break;
        }
        case DRM_IOCTL_GEM_CLOSE: {
            struct drm_gem_close op;
            memcpy(&op, arg, sizeof(op));
            fprintf(log_file, " handle=%u", op.handle);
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
                            1, fd, rc == 0 ? export.fd : -1, op.context, op.mapping, op.flags,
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

void tegra_observe_fail_allocations(int enabled)
{
    pthread_once(&initialize_once, initialize);
    atomic_store(&fail_allocations, enabled != 0);
    if (log_file) {
        flockfile(log_file);
        fputs(enabled ? "tegra-allocation-fault-begin\n" : "tegra-allocation-fault-end\n", log_file);
        fflush(log_file);
        funlockfile(log_file);
    }
}

void tegra_observe_arm_submit_poll(void)
{
    atomic_store(&pending_probe_state, 1);
}

int tegra_observe_poll_submit(void)
{
    if (atomic_load(&pending_probe_state) != 3)
        return -EAGAIN;
    struct drm_tegra_syncpoint_wait wait = pending_probe_wait;
    int result;
    do {
        result = forward(pending_probe_fd, DRM_IOCTL_TEGRA_SYNCPOINT_WAIT, (uintptr_t)&wait);
    } while (result < 0 && errno == EINTR);
    if (result == 0)
        return 0;
    if (errno == ETIMEDOUT || errno == EAGAIN)
        return 1;
    return -errno;
}

static int is_tegra(int fd)
{
    struct stat state;
    if (fstat(fd, &state) < 0 || !S_ISCHR(state.st_mode) || major(state.st_rdev) != 226)
        return 0;
    char name[32] = "";
    struct drm_version version = {.name_len = sizeof(name) - 1, .name = name};
    return forward(fd, DRM_IOCTL_VERSION, (uintptr_t)&version) == 0 &&
           strcmp(name, "tegra") == 0;
}

static int is_nvmap(int fd)
{
    struct stat node, file;
    return stat("/dev/nvmap", &node) == 0 && S_ISCHR(node.st_mode) &&
           fstat(fd, &file) == 0 && S_ISCHR(file.st_mode) && node.st_rdev == file.st_rdev;
}

// Withhold one already successful completion from the caller. The real
// kernel wait is always issued and its result is logged separately.
static int take_completed_wait_fault(unsigned long request, int result)
{
    return request == DRM_IOCTL_TEGRA_SYNCPOINT_WAIT && result == 0 &&
           atomic_load(&fail_after_first_wait) && atomic_exchange(&fail_after_first_wait, 0);
}

static int observes(unsigned long request, int fd)
{
    switch (request) {
    case DRM_IOCTL_PRIME_FD_TO_HANDLE:
    case DRM_IOCTL_TEGRA_GEM_CREATE:
    case DRM_IOCTL_GEM_CLOSE:
    case DRM_IOCTL_TEGRA_CHANNEL_OPEN:
    case DRM_IOCTL_TEGRA_CHANNEL_CLOSE:
    case DRM_IOCTL_TEGRA_CHANNEL_MAP:
    case DRM_IOCTL_TEGRA_CHANNEL_UNMAP:
    case DRM_IOCTL_TEGRA_CHANNEL_SUBMIT:
    case OBSERVED_EXTENDED_SUBMIT:
    case DRM_IOCTL_TEGRA_SYNCPOINT_ALLOCATE:
    case DRM_IOCTL_TEGRA_SYNCPOINT_FREE:
    case DRM_IOCTL_TEGRA_SYNCPOINT_WAIT:
        return is_tegra(fd);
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

static int observe_nvmap_export(int fd, unsigned long request, uintptr_t arg, int incoming_errno)
{
    struct stat device;
    const int trace = log_file && nvmap_device &&
        fstat(fd, &device) == 0 && S_ISCHR(device.st_mode) && device.st_rdev == nvmap_device;
    errno = incoming_errno;
    int result = forward(fd, request, arg);
    const int result_errno = errno;
    if (trace) {
        uint32_t exported[2];
        struct stat buffer;
        flockfile(log_file);
        prefix(atomic_fetch_add(&sequence, 1) + 1, fd, "nvmap.export");
        fprintf(log_file, " rc=%d", result);
        if (result < 0)
            fprintf(log_file, " errno=%d", result_errno);
        else if (snapshot(arg, exported, sizeof(exported)) && exported[0] <= INT_MAX &&
                 fstat((int)exported[0], &buffer) == 0 && buffer.st_size > 0)
            fprintf(log_file, " inode=%ju bytes=%jd", (uintmax_t)buffer.st_ino, (intmax_t)buffer.st_size);
        else
            fputs(" unreadable", log_file);
        fputc('\n', log_file);
        fflush(log_file);
        funlockfile(log_file);
    }
    errno = result_errno;
    return result;
}

// Keep metadata lookups and trace output outside the measured ioctl interval.
static int observe_cpu_sync(int fd, unsigned long request, uintptr_t arg, int incoming_errno)
{
    struct timespec start, end;
    struct dma_buf_sync sync;
    struct stat buffer;
    const int identified = fstat(fd, &buffer) == 0 && snapshot(arg, &sync, sizeof(sync));
    clock_gettime(CLOCK_MONOTONIC, &start);
    errno = incoming_errno;
    const int result = forward(fd, request, arg);
    const int saved = errno;
    clock_gettime(CLOCK_MONOTONIC, &end);
    if (identified) {
        const int64_t elapsed = (int64_t)(end.tv_sec - start.tv_sec) * 1000000000 +
                                end.tv_nsec - start.tv_nsec;
        flockfile(log_file);
        prefix(atomic_fetch_add(&sequence, 1) + 1, fd, "cpu.sync");
        fprintf(log_file, " inode=%ju bytes=%jd flags=%ju ns=%" PRId64 " rc=%d\n",
                (uintmax_t)buffer.st_ino, (intmax_t)buffer.st_size, (uintmax_t)sync.flags, elapsed, result);
        funlockfile(log_file);
    }
    errno = saved;
    return result;
}

int observe_ioctl(int fd, unsigned long request, uintptr_t arg)
{
    int incoming_errno = errno;
    pthread_once(&initialize_once, initialize);
    if (log_file && cpu_sync_capture && request == DMA_BUF_IOCTL_SYNC)
        return observe_cpu_sync(fd, request, arg, incoming_errno);
    const int gem_create = request == DRM_IOCTL_TEGRA_GEM_CREATE;
    const int nvmap_allocate = request == _IOW('N', 3, uint32_t[5]);
    if ((gem_create || nvmap_allocate) &&
        (atomic_load(&fail_allocations) ||
         (fail_allocations_file && access(fail_allocations_file, F_OK) == 0)) &&
        (gem_create ? is_tegra(fd) : is_nvmap(fd))) {
        if (log_file) {
            flockfile(log_file);
            prefix(atomic_fetch_add(&sequence, 1) + 1, fd, "allocation.inject");
            fprintf(log_file, " request=%#lx errno=%d\n", request, ENOMEM);
            fflush(log_file);
            funlockfile(log_file);
        }
        errno = ENOMEM;
        return -1;
    }
    if (nvmap_exports_only && request == _IOWR('N', 15, uint32_t[2]))
        return observe_nvmap_export(fd, request, arg, incoming_errno);
    // R36 NvMap ALLOC includes a fifth word for the NUMA node.
    if (log_file && nvmap_capture && request == _IOW('N', 3, uint32_t[5])) {
        uint32_t allocation[5];
        int captured = snapshot(arg, allocation, sizeof(allocation));
        errno = incoming_errno;
        int result = forward(fd, request, arg);
        int result_errno = errno;
        if (captured) {
            flockfile(log_file);
            prefix(atomic_fetch_add(&sequence, 1) + 1, fd, "nvmap.allocate");
            fprintf(log_file, " heap=%#x flags=%#x rc=%d errno=%d\n",
                    allocation[1], allocation[2], result, result < 0 ? result_errno : 0);
            funlockfile(log_file);
        }
        errno = result_errno;
        return result;
    }
    if (request == DRM_IOCTL_TEGRA_GEM_CREATE && atomic_load(&fail_first_gem) &&
        is_tegra(fd) && atomic_exchange(&fail_first_gem, 0)) {
        if (log_file) {
            flockfile(log_file);
            prefix(atomic_fetch_add(&sequence, 1) + 1, fd, "gem.create.inject");
            fprintf(log_file, " errno=%d\n", ENOMEM);
            fflush(log_file);
            funlockfile(log_file);
        }
        errno = ENOMEM;
        return -1;
    }
    int trace = arg && log_file && (!nvmap_exports_only || block_submit) && observes(request, fd);
    int submit = request == DRM_IOCTL_TEGRA_CHANNEL_SUBMIT ||
                 request == OBSERVED_EXTENDED_SUBMIT;
    struct status_target status = {
        .status.fd = -1, .motion.fd = -1, .motion_writer.fd = -1, .counts.fd = -1,
        .jpeg_packet.fd = -1, .enc_rate.fd = -1,
        .vp8_setup.fd = -1, .vp8_probabilities.fd = -1, .vp8_history.fd = -1,
        .vp9_segment_input.fd = -1, .vp9_segment_output.fd = -1, .vp9_setup.fd = -1,
        .mpeg4_luma.fd = -1, .mpeg4_chroma.fd = -1,
        .hevc_encode_luma.fd = -1, .hevc_encode_chroma.fd = -1,
    };
    for (size_t i = 0; i < sizeof(status.vp9_encode) / sizeof(status.vp9_encode[0]); ++i)
        status.vp9_encode[i].fd = -1;
    unsigned long number = 0;
    int diagnose_completion = 0;
    if (trace) {
        number = atomic_fetch_add(&sequence, 1) + 1;
        flockfile(log_file);
        union ioctl_snapshot input;
        if (read_argument(number, fd, "ioctl.input", arg, _IOC_SIZE(request), &input)
            && submit)
            record_submit(number, fd, &input.job, &status);
        diagnose_completion = !capture_unreliable && has_after_targets(&status);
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
    int armed = 1;
    if (submit && result == 0 && atomic_load(&pending_probe_state) == 1 && (trace || is_tegra(fd)) &&
        atomic_compare_exchange_strong(&pending_probe_state, &armed, 2)) {
        struct drm_tegra_channel_submit completed;
        if (snapshot(arg, &completed, sizeof(completed))) {
            pending_probe_fd = fd;
            pending_probe_wait = (struct drm_tegra_syncpoint_wait){
                .id = completed.syncpt.id, .threshold = completed.syncpt.value,
            };
            atomic_store(&pending_probe_state, 3);
        }
    }
    int waited = 0;
    uint32_t waited_syncpoint = 0, waited_threshold = 0;
    if (trace && submit) {
        flockfile(log_file);
        prefix(number, fd, "submit.return");
        fprintf(log_file, " rc=%d errno=%d%s\n", result, result < 0 ? result_errno : 0,
                blocked ? " blocked=1" : "");
        funlockfile(log_file);
    }
    if (diagnose_completion && result == 0) {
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
        if (!blocked && !waited && has_after_targets(&status)) {
            capture_unreliable = 1;
            prefix(number, fd, "payload.completion_unknown");
            fputc('\n', log_file);
        }
        record_after(number, fd, "status.after", &status.status, waited);
        record_after(number, fd, "nvenc.rc.after", &status.enc_rate, waited);
        record_after(number, fd, "mpeg4.luma.after", &status.mpeg4_luma, waited);
        record_after(number, fd, "mpeg4.chroma.after", &status.mpeg4_chroma, waited);
        record_after(number, fd, "hevc.encode.luma.after", &status.hevc_encode_luma, waited);
        record_after(number, fd, "hevc.encode.chroma.after", &status.hevc_encode_chroma, waited);
        record_after(number, fd, "jpeg.packet.after", &status.jpeg_packet, waited);
        record_after(number, fd, "motion.after", &status.motion, waited);
        release_target(&status.motion_writer);
        record_after(number, fd, "counts.after", &status.counts, waited);
        record_after(number, fd, "config.after", &status.vp8_setup, waited);
        record_after(number, fd, "config.after", &status.vp9_setup, waited);
        record_after(number, fd, "probabilities.after", &status.vp8_probabilities, waited);
        record_after(number, fd, "history.after", &status.vp8_history, waited);
        record_after(number, fd, "segment.input.after", &status.vp9_segment_input, waited);
        record_after(number, fd, "segment.output.after", &status.vp9_segment_output, waited);
        for (size_t i = 0; i < sizeof(status.vp9_encode) / sizeof(status.vp9_encode[0]); ++i)
            record_after(number, fd, "vp9.encode.after", &status.vp9_encode[i], waited);
        if (take_completed_wait_fault(request, result)) {
            prefix(number, fd, "wait.inject");
            fprintf(log_file, " kernel_rc=0 reported_errno=%d\n", EIO);
            result = -1;
            result_errno = EIO;
        }
        fflush(log_file);
        funlockfile(log_file);
    }
    errno = result_errno;
    return result;
}
