/* White-box checks for the observer's private copy and range helpers. */
#include "../tools/drm-observe.c"

#define CHECK(expression) do { if (!(expression)) abort(); } while (0)

static void check_mapped_copy(void)
{
    const long page = sysconf(_SC_PAGESIZE);
    CHECK(page >= PIPE_BUF);
    const size_t length = 2 * (size_t)page;
    unsigned char *source = mmap(NULL, length, PROT_READ | PROT_WRITE,
                                 MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(source != MAP_FAILED);
    unsigned char *destination = malloc(length);
    CHECK(destination);
    for (size_t i = 0; i < length; ++i)
        source[i] = (unsigned char)(i * 73U + 17U);
    CHECK(snapshot_mapped(source, destination, length));
    CHECK(memcmp(source, destination, length) == 0);

    CHECK(mprotect(source + page, (size_t)page, PROT_NONE) == 0);
    CHECK(!snapshot_mapped(source, destination, length));
    CHECK(errno == EFAULT);
    free(destination);
    CHECK(munmap(source, length) == 0);
}

static void check_after_ranges(void)
{
    const int first = memfd_create("observer-range", MFD_CLOEXEC);
    CHECK(first >= 0 && ftruncate(first, 8192) == 0);
    const int second = fcntl(first, F_DUPFD_CLOEXEC, 0);
    const int independent = memfd_create("observer-other-range", MFD_CLOEXEC);
    CHECK(second >= 0 && independent >= 0 && ftruncate(independent, 8192) == 0);
    struct after_target status_a = {.fd = first, .offset = 0, .length = 64, .writer_slot = -1};
    struct after_target status_b = {.fd = second, .offset = 64, .length = 64, .writer_slot = -1};
    struct after_target counters_a = {.fd = first, .offset = 1024, .length = 512, .writer_slot = -1};
    struct after_target counters_b = {.fd = second, .offset = 1280, .length = 512, .writer_slot = -1};
    struct after_target another = {.fd = independent, .offset = 1024, .length = 512, .writer_slot = -1};

    track_target(&status_a);
    track_target(&status_b);
    track_target(&counters_a);
    track_target(&counters_b);
    track_target(&another);
    CHECK(counters_a.ambiguous && counters_b.ambiguous);
    CHECK(!status_a.ambiguous && !status_b.ambiguous && !another.ambiguous);
    CHECK(!before_capture_safe(second, 1535, 2));
    CHECK(before_capture_safe(second, 1792, 64));
    CHECK(before_capture_safe(independent, 1536, 2));
    struct after_target overrun = {.fd = first, .offset = 8190, .length = 4, .writer_slot = -1};
    track_target(&overrun);
    CHECK(overrun.ambiguous && overrun.writer_slot == -1);
    CHECK(!before_capture_safe(first, 8188, 4));
    capture_unreliable = 0;
    memset(active_targets, 0, sizeof(active_targets));
    CHECK(before_capture_safe(first, 1024, 512));
    capture_unreliable = 1; // An unresolved writer was removed from the registry.
    CHECK(!before_capture_safe(first, 1024, 512));
    capture_unreliable = 0;
    close(first);
    close(second);
    close(independent);
}

int main(void)
{
    check_mapped_copy();
    check_after_ranges();
    pthread_once(&initialize_once, initialize);
    nvmap_exports_only = 1;
    block_submit = 1;
    CHECK(observe_ioctl(-1, DRM_IOCTL_TEGRA_CHANNEL_SUBMIT, 0) == -1 && errno == ECANCELED);
    atomic_store(&fail_after_first_wait, 1);
    CHECK(!take_completed_wait_fault(DRM_IOCTL_TEGRA_CHANNEL_SUBMIT, 0));
    CHECK(!take_completed_wait_fault(DRM_IOCTL_TEGRA_SYNCPOINT_WAIT, -1));
    CHECK(take_completed_wait_fault(DRM_IOCTL_TEGRA_SYNCPOINT_WAIT, 0));
    CHECK(!take_completed_wait_fault(DRM_IOCTL_TEGRA_SYNCPOINT_WAIT, 0));
    return 0;
}
