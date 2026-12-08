#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <va/va_drm.h>
#include <va/va_str.h>

static void check(VAStatus status, const char *operation)
{
    if (status != VA_STATUS_SUCCESS) {
        fprintf(stderr, "%s: %s\n", operation, vaErrorStr(status));
        exit(1);
    }
}

static void print_formats(const VASurfaceAttrib *attrs, unsigned count)
{
    int separator = 0;
    for (unsigned i = 0; i < count; ++i) {
        if (attrs[i].type != VASurfaceAttribPixelFormat ||
            attrs[i].value.type != VAGenericValueTypeInteger)
            continue;
        unsigned fourcc = (unsigned)attrs[i].value.value.i;
        if (separator)
            putchar(',');
        printf("%c%c%c%c", fourcc & 255, (fourcc >> 8) & 255,
               (fourcc >> 16) & 255, (fourcc >> 24) & 255);
        separator = 1;
    }
}

static int surface_value(const VASurfaceAttrib *attrs, unsigned count, VASurfaceAttribType type)
{
    for (unsigned i = 0; i < count; ++i)
        if (attrs[i].type == type && attrs[i].value.type == VAGenericValueTypeInteger)
            return attrs[i].value.value.i;
    return 0;
}

static void check_context_bounds(VADisplay display, VAConfigID config, const char *profile,
                                 VAEntrypoint entry, int min_width, int min_height,
                                 int max_width, int max_height)
{
    const int candidate[][2] = {
        {min_width, min_height}, {max_width, max_height},
        {max_width + 2, max_height}, {max_width, max_height + 2},
    };
    for (unsigned i = 0; i < sizeof(candidate) / sizeof(candidate[0]); ++i) {
        VAContextID context;
        VAStatus status = vaCreateContext(display, config, candidate[i][0], candidate[i][1],
                                          VA_PROGRESSIVE, NULL, 0, &context);
        if (status == VA_STATUS_SUCCESS)
            check(vaDestroyContext(display, context), "vaDestroyContext");
        if (status != (i < 2 ? VA_STATUS_SUCCESS : VA_STATUS_ERROR_INVALID_PARAMETER)) {
            fprintf(stderr, "%s %s: unexpected context status at %dx%d: %s\n",
                    profile, vaEntrypointStr(entry), candidate[i][0], candidate[i][1], vaErrorStr(status));
            exit(1);
        }
    }
}

static void print_entry(VADisplay display, VAProfile profile, VAEntrypoint entry, int verify_bounds)
{
    VAConfigAttrib config_attrs[] = {
        {.type = VAConfigAttribRTFormat},
        {.type = VAConfigAttribRateControl},
        {.type = VAConfigAttribEncMaxRefFrames},
        {.type = VAConfigAttribEncMaxSlices},
    };
    check(vaGetConfigAttributes(display, profile, entry, config_attrs, 4), "vaGetConfigAttributes");
    VAConfigID config;
    check(vaCreateConfig(display, profile, entry, NULL, 0, &config), "vaCreateConfig");
    unsigned count = 0;
    check(vaQuerySurfaceAttributes(display, config, NULL, &count), "count surface attributes");
    VASurfaceAttrib *attrs = calloc(count, sizeof(*attrs));
    if (!attrs && count) {
        perror("allocate surface attributes");
        exit(1);
    }
    check(vaQuerySurfaceAttributes(display, config, attrs, &count), "vaQuerySurfaceAttributes");
    const char *profile_name = profile == (VAProfile)41
        ? "VAProfileH264High444Predictive" : vaProfileStr(profile);
    const int min_width = surface_value(attrs, count, VASurfaceAttribMinWidth);
    const int min_height = surface_value(attrs, count, VASurfaceAttribMinHeight);
    const int max_width = surface_value(attrs, count, VASurfaceAttribMaxWidth);
    const int max_height = surface_value(attrs, count, VASurfaceAttribMaxHeight);
    if (verify_bounds)
        check_context_bounds(display, config, profile_name, entry, min_width, min_height, max_width, max_height);
    printf("%d\t%s\t%s\t%d\t%d\t%d\t%d\t%#x\t%#x\t%#x\t%#x\t", profile, profile_name,
           vaEntrypointStr(entry), min_width, min_height, max_width, max_height, config_attrs[0].value,
           config_attrs[1].value, config_attrs[2].value, config_attrs[3].value);
    print_formats(attrs, count);
    putchar('\n');
    free(attrs);
    check(vaDestroyConfig(display, config), "vaDestroyConfig");
}

static void print_rate(VADisplay display, VAProfile profile, VAEntrypoint entry)
{
    VAConfigAttrib attr = {.type = VAConfigAttribProcessingRate};
    check(vaGetConfigAttributes(display, profile, entry, &attr, 1), "get processing-rate attribute");
    if (attr.value == VA_ATTRIB_NOT_SUPPORTED || !attr.value)
        return;

    VAConfigID config;
    unsigned rate;
    check(vaCreateConfig(display, profile, entry, NULL, 0, &config), "vaCreateConfig");
    check(vaQueryProcessingRate(display, config, NULL, &rate), "vaQueryProcessingRate");
    printf("%s\t%s\t%u\n", vaProfileStr(profile), vaEntrypointStr(entry), rate);
    check(vaDestroyConfig(display, config), "vaDestroyConfig");
}

int main(int argc, char **argv)
{
    const int rates = argc == 3 && !strcmp(argv[2], "--processing-rates");
    if (argc != 2 && !rates && (argc != 3 || strcmp(argv[2], "--check-bounds"))) {
        fprintf(stderr, "usage: %s DRM_RENDER_NODE [--check-bounds|--processing-rates]\n", argv[0]);
        return 2;
    }
    const int fd = open(argv[1], O_RDWR | O_CLOEXEC);
    if (fd < 0) {
        perror("open DRM render node");
        return 1;
    }
    VADisplay display = vaGetDisplayDRM(fd);
    if (!display) {
        fprintf(stderr, "vaGetDisplayDRM failed\n");
        close(fd);
        return 1;
    }
    int major, minor;
    check(vaInitialize(display, &major, &minor), "vaInitialize");
    fprintf(stderr, "VA-API %d.%d: %s\n", major, minor, vaQueryVendorString(display));
    const int max_profiles = vaMaxNumProfiles(display);
    const int max_entries = vaMaxNumEntrypoints(display);
    if (max_profiles <= 0 || max_entries <= 0) {
        fprintf(stderr, "invalid profile or entrypoint limit\n");
        return 1;
    }
    VAProfile *profiles = calloc(max_profiles, sizeof(*profiles));
    VAEntrypoint *entries = calloc(max_entries, sizeof(*entries));
    if (!profiles || !entries) {
        perror("allocate capability arrays");
        return 1;
    }
    int profile_count;
    check(vaQueryConfigProfiles(display, profiles, &profile_count), "vaQueryConfigProfiles");
    if (rates)
        puts("profile\tentrypoint\tprocessing_rate");
    else
        puts("profile_id\tprofile\tentrypoint\tmin_width\tmin_height\tmax_width\tmax_height\trt_formats\trate_modes\tmax_references\tmax_slices\tpixels");
    for (int p = 0; p < profile_count; ++p) {
        int entry_count;
        check(vaQueryConfigEntrypoints(display, profiles[p], entries, &entry_count),
              "vaQueryConfigEntrypoints");
        for (int e = 0; e < entry_count; ++e) {
            if (rates)
                print_rate(display, profiles[p], entries[e]);
            else
                print_entry(display, profiles[p], entries[e], argc == 3);
        }
    }
    free(entries);
    free(profiles);
    check(vaTerminate(display), "vaTerminate");
    close(fd);
    return 0;
}
