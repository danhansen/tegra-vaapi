#include "h264-mvc-fixture.hpp"

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <iostream>
#include <string_view>
#include <system_error>
#include <unistd.h>
#include <va/va_drm.h>

namespace {

constexpr unsigned width = 1280, height = 720;
constexpr unsigned references_per_view = 5;

void check(VAStatus result, const char *operation)
{
    if (result != VA_STATUS_SUCCESS)
        throw std::runtime_error(std::string(operation) + ": " + vaErrorStr(result));
}

class Connection {
public:
    explicit Connection(const char *node) : fd_(open(node, O_RDWR | O_CLOEXEC))
    {
        if (fd_ < 0)
            throw std::system_error(errno, std::generic_category(), "open VA render node");
        display = vaGetDisplayDRM(fd_);
        int major = 0, minor = 0;
        const auto result = display ? vaInitialize(display, &major, &minor) : VA_STATUS_ERROR_INVALID_DISPLAY;
        if (result != VA_STATUS_SUCCESS) {
            close(fd_);
            check(result, "vaInitialize");
        }
    }

    ~Connection()
    {
        vaTerminate(display);
        close(fd_);
    }

    Connection(const Connection &) = delete;
    Connection &operator=(const Connection &) = delete;
    VADisplay display = nullptr;

private:
    int fd_;
};

VAPictureH264 reference_record(VASurfaceID surface, const tegra::H264Reference &ref)
{
    VAPictureH264 record{};
    record.picture_id = surface;
    record.frame_idx = ref.frame_index;
    record.flags = ref.long_term ? VA_PICTURE_H264_LONG_TERM_REFERENCE : VA_PICTURE_H264_SHORT_TERM_REFERENCE;
    record.TopFieldOrderCnt = ref.top_order;
    record.BottomFieldOrderCnt = ref.bottom_order;
    return record;
}

unsigned fixture_slice_type(const tegra::H264SliceStream &stream, bool dependent)
{
    // These synthetic fixtures start every single slice at macroblock zero.
    const unsigned payload = dependent ? 7 : 4;
    if (stream.offsets.at(1) < payload + 2)
        throw std::invalid_argument("truncated MVC fixture slice");
    const unsigned bits = (std::to_integer<unsigned>(stream.bytes[payload]) << 8) |
                           std::to_integer<unsigned>(stream.bytes[payload + 1]);
    if (!(bits & (1U << 15)))
        throw std::invalid_argument("expected fixture slice at macroblock zero");
    unsigned suffix = 0;
    while (suffix < 4 && !(bits & (1U << (14 - suffix))))
        ++suffix;
    if (suffix == 4)
        throw std::invalid_argument("invalid MVC fixture slice type");
    const unsigned type = (bits >> (14 - 2 * suffix)) & ((2U << suffix) - 1);
    return (type - 1) % 5;
}

void decode(VADisplay display, VAContextID context, VASurfaceID surface,
            const tegra::H264Picture &picture, const tegra::H264SliceStream &stream,
            const std::map<unsigned, VASurfaceID> &surfaces)
{
    const auto &c = picture.controls;
    VAPictureParameterBufferH264 p{};
    p.CurrPic = reference_record(surface, {picture.id, {}, picture.frame_number, picture.top_order,
                                          picture.bottom_order, false});
    if (!picture.reference)
        p.CurrPic.flags = 0;
    p.picture_width_in_mbs_minus1 = width / 16 - 1;
    p.picture_height_in_mbs_minus1 = height / 16 - 1;
    p.num_ref_frames = references_per_view;
    p.frame_num = picture.frame_number;
    p.seq_fields.bits.chroma_format_idc = 1;
    p.seq_fields.bits.frame_mbs_only_flag = c.frame_mbs_only;
    p.seq_fields.bits.direct_8x8_inference_flag = c.direct8x8;
    p.seq_fields.bits.log2_max_frame_num_minus4 = c.log2_frame_number_minus4;
    p.seq_fields.bits.pic_order_cnt_type = c.poc_type;
    p.seq_fields.bits.log2_max_pic_order_cnt_lsb_minus4 = c.log2_poc_minus4;
    p.pic_init_qp_minus26 = c.initial_qp_minus26;
    p.chroma_qp_index_offset = c.chroma_qp_offset;
    p.second_chroma_qp_index_offset = c.second_chroma_qp_offset;
    p.pic_fields.bits.entropy_coding_mode_flag = c.cabac;
    p.pic_fields.bits.weighted_pred_flag = c.weighted_pred;
    p.pic_fields.bits.weighted_bipred_idc = c.weighted_bipred;
    p.pic_fields.bits.transform_8x8_mode_flag = c.transform8x8;
    p.pic_fields.bits.pic_order_present_flag = c.bottom_field_order_in_frame;
    p.pic_fields.bits.deblocking_filter_control_present_flag = c.deblock_control;
    p.pic_fields.bits.redundant_pic_cnt_present_flag = c.redundant_pic_count;
    p.pic_fields.bits.constrained_intra_pred_flag = c.constrained_intra;
    p.pic_fields.bits.reference_pic_flag = picture.reference;
    for (auto &ref : p.ReferenceFrames)
        ref.flags = VA_PICTURE_H264_INVALID;
    unsigned dpb_count = 0;
    for (const auto &ref : picture.refs) {
        const auto id = surfaces.at(ref.id);
        const auto used = std::find_if(p.ReferenceFrames, p.ReferenceFrames + dpb_count,
                                      [&](const auto &record) { return record.picture_id == id; });
        if (used == p.ReferenceFrames + dpb_count)
            p.ReferenceFrames[dpb_count++] = reference_record(id, ref);
    }

    VASliceParameterBufferH264 slice{};
    slice.slice_data_size = stream.offsets.at(1) - 3;
    slice.slice_data_flag = VA_SLICE_DATA_FLAG_ALL;
    slice.slice_type = fixture_slice_type(stream, picture.mvc->view_id != 0);
    slice.num_ref_idx_l0_active_minus1 = c.ref_l0_minus1;
    slice.num_ref_idx_l1_active_minus1 = c.ref_l1_minus1;
    const auto fill_list = [&](auto &list, unsigned list_id, unsigned active) {
        for (auto &ref : list)
            ref.flags = VA_PICTURE_H264_INVALID;
        unsigned count = 0;
        for (const auto entry : picture.mvc->inter_view[list_id]) {
            const auto &ref = picture.refs.at(entry);
            auto record = reference_record(surfaces.at(ref.id), ref);
            record.flags = 0;
            list[count++] = record;
        }
        for (unsigned index = 0; index < dpb_count && count < active; ++index) {
            const auto &record = p.ReferenceFrames[index];
            const auto used = std::find_if(list, list + count,
                [&](const auto &entry) { return entry.picture_id == record.picture_id; });
            if (used == list + count)
                list[count++] = record;
        }
    };
    if (slice.slice_type != 2)
        fill_list(slice.RefPicList0, 0, 1U + slice.num_ref_idx_l0_active_minus1);
    if (slice.slice_type == 1)
        fill_list(slice.RefPicList1, 1, 1U + slice.num_ref_idx_l1_active_minus1);

    VAIQMatrixBufferH264 weights{};
    std::memcpy(weights.ScalingList4x4, picture.scaling.data(), sizeof(weights.ScalingList4x4));
    std::memcpy(weights.ScalingList8x8, picture.scaling.data() + sizeof(weights.ScalingList4x4),
                sizeof(weights.ScalingList8x8));
    std::array<VABufferID, 4> buffers{};
    check(vaCreateBuffer(display, context, VAPictureParameterBufferType, sizeof(p), 1, &p, &buffers[0]),
          "create MVC picture parameters");
    check(vaCreateBuffer(display, context, VAIQMatrixBufferType, sizeof(weights), 1, &weights, &buffers[1]),
          "create MVC scaling lists");
    check(vaCreateBuffer(display, context, VASliceParameterBufferType, sizeof(slice), 1, &slice, &buffers[2]),
          "create MVC slice parameters");
    check(vaCreateBuffer(display, context, VASliceDataBufferType, slice.slice_data_size, 1,
                         const_cast<std::byte *>(stream.bytes.data() + 3), &buffers[3]), "create MVC slice data");
    check(vaBeginPicture(display, context, surface), "vaBeginPicture");
    check(vaRenderPicture(display, context, buffers.data(), buffers.size()), "vaRenderPicture");
    check(vaEndPicture(display, context), "vaEndPicture");
    for (const auto buffer : buffers)
        check(vaDestroyBuffer(display, buffer), "vaDestroyBuffer");
    check(vaSyncSurface(display, surface), "vaSyncSurface");
}

void write_frame(VADisplay display, VASurfaceID surface, const VAImage &image, std::ostream &out)
{
    check(vaGetImage(display, surface, 0, 0, width, height, image.image_id), "vaGetImage");
    void *base = nullptr;
    check(vaMapBuffer(display, image.buf, &base), "vaMapBuffer");
    for (unsigned plane = 0; plane < 2; ++plane)
        for (unsigned row = 0; row < (height >> plane); ++row)
            out.write(static_cast<const char *>(base) + image.offsets[plane] + row * image.pitches[plane], width);
    check(vaUnmapBuffer(display, image.buf), "vaUnmapBuffer");
    if (!out)
        throw std::runtime_error("could not write MVC frame");
}

} // namespace

int main(int argc, char **argv)
{
    if (argc != 6) {
        std::cerr << "usage: " << argv[0] << " DRM_NODE MVC_ANNEX_B PLAN OUTPUT_PREFIX both|base|dependent\n";
        return 2;
    }
    try {
        const std::string_view mode = argv[5];
        const bool base_only = mode == "base", dependent_only = mode == "dependent";
        if (!base_only && !dependent_only && mode != "both")
            throw std::invalid_argument("unknown MVC output mode");
        const auto streams = tegra::tools::fixture_pictures(tegra::tools::read_file(argv[2]), true);
        if (streams.size() != 24)
            throw std::invalid_argument("expected the 24-picture MVC fixture");
        std::ifstream plan(argv[3]);
        auto [pictures, last_use] = tegra::tools::read_mvc_plan(plan, streams.size());
        if (base_only) {
            last_use.clear();
            for (unsigned i = 0; i < pictures.size(); i += 2)
                for (const auto &ref : pictures[i].refs)
                    last_use[ref.id] = i;
        }
        std::array<std::map<int, unsigned>, 2> presentation;
        for (const auto &picture : pictures)
            if (!presentation.at(picture.mvc->view_id).emplace(picture.top_order, 0).second)
                throw std::invalid_argument("duplicate MVC fixture presentation order");
        for (auto &view : presentation) {
            unsigned frame = 0;
            for (auto &position : view)
                position.second = frame++;
        }
        std::array<std::ofstream, 2> outputs;
        for (unsigned view = 0; view < 2; ++view)
            if (!(view == 0 ? dependent_only : base_only)) {
                outputs[view].open(std::string(argv[4]) + ".view" + std::to_string(view) + ".nv12", std::ios::binary);
                if (!outputs[view])
                    throw std::runtime_error("could not open MVC output");
            }

        const Connection connection(argv[1]);
        const auto display = connection.display;
        VAConfigID config;
        VAConfigAttrib attribute{VAConfigAttribRTFormat, VA_RT_FORMAT_YUV420};
        check(vaCreateConfig(display, VAProfileH264StereoHigh, VAEntrypointVLD, &attribute, 1, &config),
              "vaCreateConfig Stereo High");
        VAContextID context;
        check(vaCreateContext(display, config, width, height, VA_PROGRESSIVE, nullptr, 0, &context),
              "vaCreateContext");
        VAImage image{};
        VAImageFormat image_format{};
        image_format.fourcc = VA_FOURCC_NV12;
        image_format.byte_order = VA_LSB_FIRST;
        check(vaCreateImage(display, &image_format, width, height, &image), "vaCreateImage");

        std::map<unsigned, VASurfaceID> surfaces;
        for (unsigned index = 0; index < pictures.size(); index += base_only ? 2 : 1) {
            const auto &picture = pictures[index];
            VASurfaceID surface;
            check(vaCreateSurfaces(display, VA_RT_FORMAT_YUV420, width, height, &surface, 1, nullptr, 0),
                  "vaCreateSurfaces");
            surfaces.emplace(picture.id, surface);
            decode(display, context, surface, picture, streams[index], surfaces);
            auto &out = outputs.at(picture.mvc->view_id);
            if (out.is_open()) {
                const auto frame = presentation[picture.mvc->view_id].at(picture.top_order);
                out.seekp(static_cast<std::streamoff>(frame) * (width * height * 3 / 2));
                write_frame(display, surface, image, out);
            }
            for (auto it = surfaces.begin(); it != surfaces.end();) {
                const auto last = last_use.find(it->first);
                if (last == last_use.end() || last->second == index) {
                    check(vaDestroySurfaces(display, &it->second, 1), "vaDestroySurfaces");
                    it = surfaces.erase(it);
                } else {
                    ++it;
                }
            }
        }
        check(vaDestroyImage(display, image.image_id), "vaDestroyImage");
        check(vaDestroyContext(display, context), "vaDestroyContext");
        check(vaDestroyConfig(display, config), "vaDestroyConfig");
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
