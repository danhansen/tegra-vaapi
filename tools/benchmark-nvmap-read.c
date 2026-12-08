// Xavier R36 NvMap CPU copy control. Build with cc -O2 -fno-builtin-memcpy -o benchmark-nvmap-read benchmark-nvmap-read.c -ldl
#define _GNU_SOURCE
#include <dlfcn.h>
#include <fcntl.h>
#include <linux/dma-buf.h>
#include <stdint.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <time.h>
#include <unistd.h>

struct nvmap_handle { uint32_t value, handle; };
struct nvmap_alloc { uint32_t handle, heap, flags, align; int32_t numa; };

static void check(int result, const char *operation)
{
    if (result < 0) {
        perror(operation);
        exit(EXIT_FAILURE);
    }
}

static unsigned char *allocate_heap(size_t size)
{
    void *memory;
    if (posix_memalign(&memory, 4096, size))
        exit(EXIT_FAILURE);
    return memory;
}

static double seconds(void)
{
    struct timespec stamp;
    check(clock_gettime(CLOCK_MONOTONIC, &stamp), "clock_gettime");
    return stamp.tv_sec + stamp.tv_nsec * 1e-9;
}

static int allocate_nvmap(int device, uint32_t size, unsigned cache_flags)
{
    struct nvmap_handle request = {.value = size};
    check(ioctl(device, _IOWR('N', 0, struct nvmap_handle), &request), "nvmap create");
    struct nvmap_alloc allocation = {
        .handle = request.handle, .heap = 1u << 30,
        .flags = cache_flags | (1u << 5) | (0x0f01u << 16), .numa = -1,
    };
    check(ioctl(device, _IOW('N', 3, struct nvmap_alloc), &allocation), "nvmap allocate");
    struct nvmap_handle exported = {.handle = request.handle};
    check(ioctl(device, _IOWR('N', 15, struct nvmap_handle), &exported), "nvmap export");
    check(ioctl(device, _IO('N', 4), (unsigned long)request.handle), "nvmap free handle");
    return (int)exported.value;
}

static void measure(const char *mapping, unsigned char *dst, const unsigned char *src, size_t size,
                    size_t source_offset, size_t dest_offset, int cpu)
{
    const size_t chunks[] = {128, 256, 512, 1024, 1280, 2048, 3840, 4096, 8192, 16384, 32768, 65536,
                             262144, 1048576, size};
    const size_t count = sizeof(chunks) / sizeof(*chunks);
    // Target the same dynamically resolved implementation as the driver's memcpy@plt.
    void *(*copy)(void *, const void *, size_t) = dlsym(RTLD_DEFAULT, "memcpy");
    if (!copy)
        exit(EXIT_FAILURE);
    for (unsigned trial = 0; trial < 3; ++trial) {
        for (size_t index = 0; index < count; ++index) {
            const size_t chunk = chunks[trial % 2 ? count - index - 1 : index];
            if (cpu >= 0 && chunk != 3840 && chunk != 4096 && chunk != 8192 && chunk != size)
                continue;
            const double start = seconds();
            for (unsigned rep = 0; rep < 3; ++rep)
                for (size_t at = 0; at < size; at += chunk)
                    copy(dst + dest_offset + at, src + source_offset + at, chunk < size - at ? chunk : size - at);
            const double end = seconds();
            if (dst[dest_offset] != 0x63 || dst[dest_offset + size - 1] != 0x63)
                exit(EXIT_FAILURE);
            printf("%s,%zu,%zu,%zu,%d,%u,%.3f\n", mapping, chunk, source_offset, dest_offset, cpu, trial,
                   1000 * (end - start) / 3);
        }
    }
}

#ifdef MADV_POPULATE_WRITE
static long minor_faults(void)
{
    struct rusage usage;
    check(getrusage(RUSAGE_SELF, &usage), "getrusage");
    return usage.ru_minflt;
}

static long anonymous_huge_kib(const void *address)
{
    FILE *maps = fopen("/proc/self/smaps", "r");
    if (!maps) {
        perror("smaps");
        exit(EXIT_FAILURE);
    }
    char line[256];
    unsigned long start, end;
    int selected = 0;
    long kib = -1;
    while (fgets(line, sizeof(line), maps)) {
        if (sscanf(line, "%lx-%lx", &start, &end) == 2)
            selected = (uintptr_t)address >= start && (uintptr_t)address < end;
        if (selected && sscanf(line, "AnonHugePages: %ld", &kib) == 1)
            break;
    }
    fclose(maps);
    return kib;
}

static void measure_first_touch(int device)
{
    // Match a 1920x1080 upload with padded pitch and coded height. Give
    // both mappings identical alignment and room for one complete PMD.
    const size_t bytes = 2048 * 1088 * 3 / 2, align = 2 * 1024 * 1024;
    unsigned char *src = allocate_heap(bytes);
    memset(src, 33, bytes);
    puts("backing,round,huge_hint,populate,first_write_ms,minor_faults,anonymous_huge_kib");
    for (int nvmap = 0; nvmap <= 1; ++nvmap) {
        for (unsigned round = 0; round < 7; ++round) {
            for (unsigned i = 0; i < 4; ++i) {
                const unsigned mode = (round + i) % 4;
                void *reservation = mmap(NULL, bytes + align, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
                if (reservation == MAP_FAILED) {
                    perror("reserve aligned VA");
                    exit(EXIT_FAILURE);
                }
                const uintptr_t address = ((uintptr_t)reservation + align - 1) & ~(uintptr_t)(align - 1);
                const int fd = nvmap ? allocate_nvmap(device, bytes, 3) : -1;
                const int flags = nvmap ? MAP_SHARED : MAP_PRIVATE | MAP_ANONYMOUS;
                // MAP_FIXED replaces only part of our own reservation.
                unsigned char *dst = mmap((void *)address, bytes, PROT_READ | PROT_WRITE, MAP_FIXED | flags, fd, 0);
                if (dst == MAP_FAILED) {
                    perror("map first-touch destination");
                    exit(EXIT_FAILURE);
                }
                struct dma_buf_sync sync = {.flags = DMA_BUF_SYNC_START | DMA_BUF_SYNC_RW};
                if (nvmap)
                    check(ioctl(fd, DMA_BUF_IOCTL_SYNC, &sync), "CPU access");
                const double start = seconds();
                const long before = minor_faults();
                check(madvise(dst, bytes, mode & 1 ? MADV_HUGEPAGE : MADV_NOHUGEPAGE), "THP advice");
                if (mode & 2)
                    check(madvise(dst, bytes, MADV_POPULATE_WRITE), "populate");
                memcpy(dst, src, bytes);
                const double ms = 1000 * (seconds() - start);
                const long faults = minor_faults() - before;
                if (memcmp(dst, src, bytes))
                    exit(EXIT_FAILURE);
                if (nvmap) {
                    sync.flags = DMA_BUF_SYNC_END | DMA_BUF_SYNC_RW;
                    check(ioctl(fd, DMA_BUF_IOCTL_SYNC, &sync), "CPU release");
                }
                printf("%s,%u,%u,%u,%.3f,%ld,%ld\n", nvmap ? "nvmap" : "anonymous",
                       round, mode & 1, !!(mode & 2), ms, faults, anonymous_huge_kib(dst));
                check(munmap(reservation, bytes + align), "release aligned VA");
                if (nvmap)
                    check(close(fd), "close DMA-BUF");
            }
        }
    }
    free(src);
}

#endif

int main(int argc, char **argv)
{
    const size_t size = 3840 * 2160, capacity = size + 4096;
    const int phase = argc == 2 && strcmp(argv[1], "--page-offsets") == 0;
    const int tour = argc == 2 && strcmp(argv[1], "--cpu-tour") == 0;
    const int first_touch = argc == 2 && strcmp(argv[1], "--first-touch") == 0;
    if (argc != 1 && !phase && !tour && !first_touch) {
        fputs("usage: benchmark-nvmap-read [--page-offsets | --cpu-tour | --first-touch]\n", stderr);
        return EXIT_FAILURE;
    }
    int device = open("/dev/nvmap", O_RDWR | O_CLOEXEC);
    check(device, "/dev/nvmap");
    if (first_touch) {
#ifdef MADV_POPULATE_WRITE
        measure_first_touch(device);
#else
        fputs("--first-touch requires headers with MADV_POPULATE_WRITE\n", stderr);
        close(device);
        return EXIT_FAILURE;
#endif
        check(close(device), "close NvMap");
        return EXIT_SUCCESS;
    }
    unsigned char *dest = allocate_heap(capacity);
    memset(dest, 0, capacity);
    puts("mapping,call_bytes,source_offset,dest_offset,cpu,trial,read_ms");
    for (unsigned mode = 0; mode < (phase ? 1u : 3u); ++mode) {
        const char *name = mode == 0 ? "WC" : mode == 1 ? "cacheable" : "heap";
        int fd = -1;
        unsigned char *src;
        struct dma_buf_sync sync = {.flags = DMA_BUF_SYNC_RW | DMA_BUF_SYNC_START};
        if (mode == 2) {
            src = allocate_heap(capacity);
        } else {
            fd = allocate_nvmap(device, capacity, mode == 0 ? 1u : 3u);
            src = mmap(NULL, capacity, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
            if (src == MAP_FAILED) {
                perror("mmap DMA-BUF");
                return EXIT_FAILURE;
            }
            check(ioctl(fd, DMA_BUF_IOCTL_SYNC, &sync), "DMA-BUF CPU access");
        }
        memset(src, 0x63, capacity);
        // Alternate the three Xavier NX CPU clusters while retaining the
        // exact same source and destination mappings throughout each tour.
        const int cores[] = {0, 2, 1, 3, 0, 4, 1, 5, 0};
        const unsigned visits = tour ? sizeof(cores) / sizeof(*cores) : 1;
        for (unsigned visit = 0; visit < visits; ++visit) {
            const int cpu = tour ? cores[visit] : -1;
            if (tour) {
                cpu_set_t mask;
                CPU_ZERO(&mask);
                CPU_SET(cpu, &mask);
                check(sched_setaffinity(0, sizeof(mask), &mask), "sched_setaffinity");
            }
            for (size_t from = 0; from <= (phase ? 2048u : 0u); from += 2048)
                for (size_t to = 0; to <= (phase ? 2048u : 0u); to += 2048)
                    measure(name, dest, src, size, from, to, cpu);
        }
        if (fd < 0) {
            free(src);
        } else {
            sync.flags = DMA_BUF_SYNC_RW | DMA_BUF_SYNC_END;
            check(ioctl(fd, DMA_BUF_IOCTL_SYNC, &sync), "DMA-BUF CPU release");
            check(munmap(src, capacity), "munmap DMA-BUF");
            check(close(fd), "close DMA-BUF");
        }
    }
    check(close(device), "close NvMap");
    free(dest);
    return EXIT_SUCCESS;
}
