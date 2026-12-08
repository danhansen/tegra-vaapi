#include "apple-mvhevc-fixture.hpp"
#include "../src/va_tegra_hevc_multiview.h"

#include <va/va_drm.h>

#include <algorithm>
#include <fcntl.h>
#include <iostream>
#include <unistd.h>

namespace {

void check(VAStatus status, const char *call)
{
    if (status != VA_STATUS_SUCCESS)
        throw std::runtime_error(std::string(call) + ": " + vaErrorStr(status));
}

struct Client {
    int fd = -1;
    VADisplay display = nullptr;
    VAConfigID config = VA_INVALID_ID;
    VAContextID context = VA_INVALID_ID;
    VAImage image{};
    std::vector<VASurfaceID> surfaces;

    ~Client()
    {
        if (display) {
            if (image.image_id != VA_INVALID_ID)
                vaDestroyImage(display, image.image_id);
            if (context != VA_INVALID_ID)
                vaDestroyContext(display, context);
            for (auto id : surfaces)
                if (id != VA_INVALID_SURFACE)
                    vaDestroySurfaces(display, &id, 1);
            if (config != VA_INVALID_ID)
                vaDestroyConfig(display, config);
            vaTerminate(display);
        }
        if (fd >= 0)
            close(fd);
    }
};

template<unsigned Width, unsigned Count>
void transpose(uint8_t (&dest)[Count][Width * Width], const uint8_t (&source)[Count][Width * Width])
{
    for (unsigned index = 0; index < Count; ++index)
        for (unsigned x = 0; x < Width; ++x)
            for (unsigned y = 0; y < Width; ++y)
                dest[index][x * Width + y] = source[index][y * Width + x];
}

VAIQMatrixBufferHEVC make_iq(const tegra::HevcSequence::ScalingLists &scale)
{
    VAIQMatrixBufferHEVC iq{};
    std::memcpy(iq.ScalingListDC16x16, scale.dc16, sizeof(iq.ScalingListDC16x16));
    std::memcpy(iq.ScalingListDC32x32, scale.dc32, sizeof(iq.ScalingListDC32x32));
    transpose<4>(iq.ScalingList4x4, scale.matrix4);
    transpose<8>(iq.ScalingList8x8, scale.matrix8);
    transpose<8>(iq.ScalingList16x16, scale.matrix16);
    transpose<8>(iq.ScalingList32x32, scale.matrix32);
    return iq;
}

VAPictureParameterBufferHEVC parameters(const tegra::HevcSequence &seq, const tegra::HevcPicture &pic,
                                        const std::vector<VASurfaceID> &surfaces)
{
    VAPictureParameterBufferHEVC p{};
    p.CurrPic.picture_id = surfaces.at(pic.id);
    p.CurrPic.pic_order_cnt = pic.poc;
    for (auto &ref : p.ReferenceFrames) {
        ref.picture_id = VA_INVALID_SURFACE;
        ref.flags = VA_PICTURE_HEVC_INVALID;
    }
    unsigned slot = 0;
    for (auto id : pic.references) {
        if (slot == std::size(p.ReferenceFrames) || surfaces.at(id) == VA_INVALID_SURFACE)
            throw std::runtime_error("missing VA temporal surface");
        auto &ref = p.ReferenceFrames[slot++];
        ref.picture_id = surfaces.at(id);
        ref.flags = 0;
    }
    p.pic_width_in_luma_samples = seq.width;
    p.pic_height_in_luma_samples = seq.height;
    p.bit_depth_luma_minus8 = p.bit_depth_chroma_minus8 = seq.depth - 8;
    p.log2_min_luma_coding_block_size_minus3 = seq.min_cb - 3;
    p.log2_diff_max_min_luma_coding_block_size = seq.max_cb - seq.min_cb;
    p.log2_min_transform_block_size_minus2 = seq.min_tb - 2;
    p.log2_diff_max_min_transform_block_size = seq.max_tb - seq.min_tb;
    p.max_transform_hierarchy_depth_inter = seq.transform_depth_inter;
    p.max_transform_hierarchy_depth_intra = seq.transform_depth_intra;
    p.init_qp_minus26 = seq.initial_qp - 26;
    p.num_ref_idx_l0_default_active_minus1 = seq.default_l0 - 1;
    p.num_ref_idx_l1_default_active_minus1 = seq.default_l1 - 1;
    p.diff_cu_qp_delta_depth = seq.qp_delta_depth;
    p.log2_parallel_merge_level_minus2 = seq.parallel_merge_log2 - 2;
    p.log2_max_pic_order_cnt_lsb_minus4 = seq.poc_bits - 4;
    auto &f = p.pic_fields.bits;
    f.chroma_format_idc = seq.chroma_format;
    f.scaling_list_enabled_flag = seq.scaling_lists.has_value();
    f.cu_qp_delta_enabled_flag = seq.qp_delta;
    f.entropy_coding_sync_enabled_flag = seq.entropy_sync;
    auto &h = p.slice_parsing_fields.bits;
    h.IdrPicFlag = pic.idr;
    h.RapPicFlag = pic.idr || pic.cra;
    h.sample_adaptive_offset_enabled_flag = seq.sao;
    h.sps_temporal_mvp_enabled_flag = seq.temporal_mvp;
    h.lists_modification_present_flag = seq.list_modification;
    return p;
}

void emit(Client &va, const tegra::HevcPicture &picture, unsigned width, unsigned height)
{
    const auto id = va.surfaces.at(picture.id);
    check(vaSyncSurface(va.display, id), "vaSyncSurface");
    check(vaGetImage(va.display, id, 0, 0, width, height, va.image.image_id), "vaGetImage");
    const unsigned pitch = 2 * width;
    for (unsigned plane = 0; plane < 2; ++plane) {
        const auto end = std::uint64_t(va.image.offsets[plane]) + std::uint64_t(va.image.pitches[plane]) *
                         ((height >> plane) - 1) + pitch;
        if (va.image.pitches[plane] < pitch || end > va.image.data_size)
            throw std::runtime_error("invalid VA image plane");
    }
    void *data = nullptr;
    check(vaMapBuffer(va.display, va.image.buf, &data), "vaMapBuffer");
    std::cout << "FRAME " << picture.id << ' ' << picture.poc << ' ' << pitch * height * 3 / 2 << '\n';
    for (unsigned plane = 0; plane < 2; ++plane) {
        const auto *plane_data = static_cast<const char *>(data) + va.image.offsets[plane];
        for (unsigned y = 0; y < (height >> plane); ++y)
            std::cout.write(plane_data + y * va.image.pitches[plane], pitch);
    }
    std::cout.flush();
    check(vaUnmapBuffer(va.display, va.image.buf), "vaUnmapBuffer");
    std::string verdict;
    if (!std::cout || !std::getline(std::cin, verdict) || verdict != "OK")
        throw std::runtime_error("VA output was rejected by the verifier");
}

void run(const char *node, const std::filesystem::path &directory, unsigned count)
{
    using namespace tegra::diagnostic;
    const auto fixture = read_apple_pair(directory);
    const auto pictures = read_picture_pairs(directory, count);
    const auto &sequence = fixture.sequences[0];
    Client va;
    va.image.image_id = VA_INVALID_ID;
    va.surfaces.resize(2 * count + 1, VA_INVALID_SURFACE);
    va.fd = open(node, O_RDWR | O_CLOEXEC);
    if (va.fd < 0)
        throw std::runtime_error("could not open VA DRM node");
    va.display = vaGetDisplayDRM(va.fd);
    if (!va.display)
        throw std::runtime_error("could not create VA DRM display");
    int major, minor;
    check(vaInitialize(va.display, &major, &minor), "vaInitialize");
    const auto submit = reinterpret_cast<VATegraSubmitHEVCMultiviewV1>(
        vaGetLibFunc(va.display, VA_TEGRA_HEVC_MULTIVIEW_V1));
    if (!submit)
        throw std::runtime_error("the optional Tegra HEVC multiview extension is unavailable");
    VAConfigAttrib rt{VAConfigAttribRTFormat, VA_RT_FORMAT_YUV420_10};
    check(vaCreateConfig(va.display, VAProfileHEVCMain10, VAEntrypointVLD, &rt, 1, &va.config), "vaCreateConfig");
    check(vaCreateContext(va.display, va.config, sequence.width, sequence.height, VA_PROGRESSIVE,
                          nullptr, 0, &va.context), "vaCreateContext");
    VAImageFormat format{};
    format.fourcc = VA_FOURCC_P010;
    check(vaCreateImage(va.display, &format, sequence.width, sequence.height, &va.image), "vaCreateImage");
    if (va.image.num_planes != 2)
        throw std::runtime_error("expected two VA image planes");

    std::vector<tegra::H264Slots::PictureId> last_use(va.surfaces.size());
    for (const auto &pair : pictures)
        for (const auto &pic : pair) {
            last_use[pic.id] = std::max(last_use[pic.id], pair[1].id);
            for (auto id : pic.references)
                last_use[id] = std::max(last_use[id], pair[1].id);
        }

    const auto iq = make_iq(*sequence.scaling_lists);
    for (const auto &pair : pictures) {
        const auto packet = [&](const auto &p) { return read_binary(directory / (std::to_string(p.id) + ".hevc")); };
        const std::array packets{packet(pair[0]), packet(pair[1])};
        VATegraHEVCMultiviewPairV1 input{};
        input.enhancement_layer_id = fixture.layer.layer_id;
        input.enhancement_pps_id = fixture.layer.pps_id;
        input.flags = VA_TEGRA_HEVC_MV_DEFAULT_REFS | VA_TEGRA_HEVC_MV_ONE_ACTIVE_REF;
        for (unsigned eye = 0; eye < 2; ++eye) {
            const auto &pic = pair[eye];
            check(vaCreateSurfaces(va.display, VA_RT_FORMAT_YUV420_10, sequence.width, sequence.height,
                                   &va.surfaces[pic.id], 1, nullptr, 0), "vaCreateSurfaces");
            input.eyes[eye] = {parameters(fixture.sequences[eye], pic, va.surfaces), &iq,
                               reinterpret_cast<const uint8_t *>(packets[eye].data()),
                               static_cast<uint32_t>(packets[eye].size())};
        }
        check(submit(va.display, va.context, &input), "vaTegraSubmitHevcMultiviewV1");
        for (const auto &pic : pair)
            emit(va, pic, sequence.width, sequence.height);
        for (std::size_t id = 1; id <= pair[1].id; ++id)
            if (last_use[id] == pair[1].id && va.surfaces[id] != VA_INVALID_SURFACE) {
                check(vaDestroySurfaces(va.display, &va.surfaces[id], 1), "vaDestroySurfaces");
                va.surfaces[id] = VA_INVALID_SURFACE;
            }
    }
}

} // namespace

int main(int argc, char **argv)
{
    if (argc != 4) {
        std::cerr << "usage: " << argv[0] << " DRM_NODE PREPARED_DIRECTORY PAIRS\n";
        return 2;
    }
    try {
        run(argv[1], argv[2], tegra::diagnostic::parse_pair_count(argv[3]));
        return 0;
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
