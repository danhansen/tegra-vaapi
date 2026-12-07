/* Read encoder controls through the vendor libv4l2 wrapper. No frame queues. */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/videodev2.h>
#include <stdio.h>
#include <string.h>

static int (*video_ioctl)(int fd, unsigned long request, ...);

static int format(int fd, unsigned type, unsigned fourcc, unsigned planes)
{
    struct v4l2_format fmt = { .type = type };
    fmt.fmt.pix_mp.width = 352;
    fmt.fmt.pix_mp.height = 256;
    fmt.fmt.pix_mp.pixelformat = fourcc;
    fmt.fmt.pix_mp.num_planes = planes;
    fmt.fmt.pix_mp.field = V4L2_FIELD_NONE;
    if (type == V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE)
        fmt.fmt.pix_mp.plane_fmt[0].sizeimage = 2U << 20;
    int result = video_ioctl(fd, VIDIOC_S_FMT, &fmt);
    if (!result)
        fprintf(stderr, "plane %u: FourCC %#x, %ux%u, %u planes\n", type,
                fmt.fmt.pix_mp.pixelformat, fmt.fmt.pix_mp.width,
                fmt.fmt.pix_mp.height, fmt.fmt.pix_mp.num_planes);
    return result;
}

static void query(int fd, const char *name, unsigned id)
{
    struct v4l2_query_ext_ctrl extended = { .id = id };
    struct v4l2_queryctrl legacy = { .id = id };
    struct v4l2_control current = { .id = id };
    /* Distinguish a returned value from a successful no-op. */
    struct v4l2_ext_control ext_value = { .id = id, .value = 0x5a5a1234 };
    struct v4l2_ext_controls ext_get = {
        .ctrl_class = V4L2_CTRL_ID2CLASS(id), .count = 1, .controls = &ext_value,
    };
    int ext_rc = video_ioctl(fd, VIDIOC_QUERY_EXT_CTRL, &extended);
    int ext_error = ext_rc ? errno : 0;
    int legacy_rc = video_ioctl(fd, VIDIOC_QUERYCTRL, &legacy);
    int legacy_error = legacy_rc ? errno : 0;
    int get_rc = video_ioctl(fd, VIDIOC_G_CTRL, &current);
    int get_error = get_rc ? errno : 0;
    int ext_get_rc = video_ioctl(fd, VIDIOC_G_EXT_CTRLS, &ext_get);
    int ext_get_error = ext_get_rc ? errno : 0;
    printf("%s\t%#x\t%d\t%d\t%.32s\t%d\t%d\t%.32s\t%d\t%d\t%d\t%d\t%d\t%d\n",
           name, id, ext_rc, ext_error, extended.name, legacy_rc, legacy_error,
           legacy.name, get_rc, get_error, current.value, ext_get_rc, ext_get_error, ext_value.value);
}

int main(void)
{
    void *lib = dlopen("libv4l2.so.0", RTLD_NOW | RTLD_LOCAL);
    if (!lib) {
        fprintf(stderr, "libv4l2: %s\n", dlerror());
        return 1;
    }
    int (*video_open)(const char *, int, ...) = dlsym(lib, "v4l2_open");
    int (*video_close)(int) = dlsym(lib, "v4l2_close");
    video_ioctl = dlsym(lib, "v4l2_ioctl");
    if (!video_open || !video_close || !video_ioctl)
        return 1;
    int fd = video_open("/dev/v4l2-nvenc", O_RDWR);
    if (fd < 0) {
        perror("v4l2_open");
        return 1;
    }
    const unsigned vendor_hevc = v4l2_fourcc('H', '2', '6', '5');
    if (format(fd, V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE, vendor_hevc, 1) ||
        format(fd, V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE, V4L2_PIX_FMT_NV12M, 2)) {
        perror("VIDIOC_S_FMT");
        video_close(fd);
        return 1;
    }
    puts("control\tid\text_rc\text_errno\text_name\tquery_rc\tquery_errno\tquery_name\tget_rc\tget_errno\tvalue\tg_ext_rc\tg_ext_errno\tg_ext_value");
    query(fd, "brightness", V4L2_CID_BRIGHTNESS);
    query(fd, "bitrate", V4L2_CID_MPEG_VIDEO_BITRATE);
    query(fd, "HEVC profile (Linux)", V4L2_CID_MPEG_VIDEO_HEVC_PROFILE);
    query(fd, "HEVC loop-filter mode", V4L2_CID_MPEG_VIDEO_HEVC_LOOP_FILTER_MODE);
    query(fd, "HEVC beta offset", V4L2_CID_MPEG_VIDEO_HEVC_LF_BETA_OFFSET_DIV2);
    query(fd, "HEVC tc offset", V4L2_CID_MPEG_VIDEO_HEVC_LF_TC_OFFSET_DIV2);
    query(fd, "HEVC I-frame QP", V4L2_CID_MPEG_VIDEO_HEVC_I_FRAME_QP);
    return video_close(fd) ? 1 : 0;
}
