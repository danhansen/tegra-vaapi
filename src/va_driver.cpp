#include "va_state.hpp"
#ifdef TEGRA_EXPERIMENTAL_MV_HEVC
#include "va_tegra_hevc_multiview.h"
#endif

#include <va/va_backend_vpp.h>
#include <va/va_drmcommon.h>

#include <algorithm>
#include <cstring>
#include <fstream>
#include <limits>
#include <string>
#include <memory>
#include <unistd.h>
#include <sys/mman.h>

#if __has_include(<drm_fourcc.h>)
#include <drm_fourcc.h>
#else
#include <drm/drm_fourcc.h>
#endif

namespace tegra::va {
namespace {

constexpr unsigned max_extent = 4096;
constexpr unsigned jpeg_min_extent = 16, jpeg_max_extent = 4096;

template<class F>
VAStatus protect(F &&run) noexcept
{
    try {
        return run();
    } catch (const std::bad_alloc &) {
        return VA_STATUS_ERROR_ALLOCATION_FAILED;
    } catch (const std::invalid_argument &) {
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    } catch (const std::system_error &error) {
        if (error.code() == std::errc::not_enough_memory)
            return VA_STATUS_ERROR_ALLOCATION_FAILED;
        if (error.code() == std::errc::device_or_resource_busy)
            return VA_STATUS_ERROR_HW_BUSY;
        return VA_STATUS_ERROR_OPERATION_FAILED;
    } catch (...) {
        return VA_STATUS_ERROR_OPERATION_FAILED;
    }
}

std::mutex admission;
std::condition_variable calls_drained;

// libva owns the VADisplay itself. The caller must stop starting VA calls
// before destroying that handle. Retain our Display through callbacks that
// reached the driver before termination began.
class Call {
public:
    explicit Call(VADriverContextP ctx)
    {
        std::lock_guard lock(admission);
        auto *state = static_cast<Display *>(ctx->pDriverData);
        if (state && !state->closing) {
            display_ = state;
            ++display_->calls;
        }
    }

    ~Call()
    {
        if (display_) {
            std::lock_guard lock(admission);
            if (--display_->calls == 0 && display_->closing)
                calls_drained.notify_all();
        }
    }

    explicit operator bool() const { return display_ != nullptr; }

private:
    Display *display_ = nullptr;
};

template<auto Function>
struct Guard;

template<class... Args, VAStatus (*Function)(VADriverContextP, Args...)>
struct Guard<Function> {
    static VAStatus call(VADriverContextP ctx, Args... args) noexcept
    {
        return protect([&] {
            const Call active(ctx);
            if (!active)
                return VA_STATUS_ERROR_INVALID_DISPLAY;
            return Function(ctx, args...);
        });
    }
};

template<class... Args>
VAStatus unsupported(Args...)
{
    return VA_STATUS_ERROR_UNIMPLEMENTED;
}

Display &display(VADriverContextP ctx)
{
    return *static_cast<Display *>(ctx->pDriverData);
}

bool valid_size(unsigned width, unsigned height, unsigned max_width = max_extent, unsigned max_height = max_extent)
{
    return width >= 16 && height >= 16 && width <= max_width && height <= max_height &&
           width % 2 == 0 && height % 2 == 0;
}

bool valid_storage_size(unsigned width, unsigned height, SurfaceFormat format)
{
    if (std::holds_alternative<Pixel420>(format))
        return valid_size(width, height, NvdecHevc::max_width, NvdecHevc::max_coded_height);
    return valid_size(width, height);
}

unsigned fourcc(SurfaceFormat pixels)
{
    if (const auto *full = std::get_if<Pixel444>(&pixels))
        return *full == Pixel444::p412 ? VA_FOURCC_Y412 :
               *full == Pixel444::p410 ? VA_FOURCC_Y410 : VA_FOURCC_444P;
    if (const auto *jpeg = std::get_if<PixelJpeg>(&pixels))
        return *jpeg == PixelJpeg::gray ? VA_FOURCC_Y800 :
            *jpeg == PixelJpeg::yuv422h ? VA_FOURCC_422H : VA_FOURCC_422V;
    const auto format = std::get<Pixel420>(pixels);
    return format == Pixel420::p012 ? VA_FOURCC_P012 :
           format == Pixel420::p010 ? VA_FOURCC_P010 : VA_FOURCC_NV12;
}

unsigned sample_bytes(SurfaceFormat format)
{
    if (const auto *full = std::get_if<Pixel444>(&format))
        return tegra::sample_bytes(*full);
    if (std::holds_alternative<PixelJpeg>(format))
        return 1;
    return std::get<Pixel420>(format) == Pixel420::nv12 ? 1 : 2;
}

std::optional<SurfaceFormat> pixel_format(unsigned format)
{
    switch (format) {
    case VA_FOURCC_NV12: return Pixel420::nv12;
    case VA_FOURCC_P010: return Pixel420::p010;
    case VA_FOURCC_P012: return Pixel420::p012;
    case VA_FOURCC_444P: return Pixel444::nv24;
    case VA_FOURCC_Y410: return Pixel444::p410;
    case VA_FOURCC_Y412: return Pixel444::p412;
    case VA_FOURCC_Y800: return PixelJpeg::gray;
    case VA_FOURCC_422H: return PixelJpeg::yuv422h;
    case VA_FOURCC_422V: return PixelJpeg::yuv422v;
    default: return std::nullopt;
    }
}

VAImageFormat image_format(SurfaceFormat pixels = Pixel420::nv12)
{
    VAImageFormat format{};
    format.fourcc = fourcc(pixels);
    format.byte_order = VA_LSB_FIRST;
    if (const auto *full = std::get_if<Pixel444>(&pixels))
        format.bits_per_pixel = *full == Pixel444::p412 ? 64 : *full == Pixel444::p410 ? 32 : 24;
    else if (const auto *jpeg = std::get_if<PixelJpeg>(&pixels))
        format.bits_per_pixel = *jpeg == PixelJpeg::gray ? 8 : 16;
    else
        format.bits_per_pixel = 12 * sample_bytes(pixels);
    return format;
}

VASurfaceAttrib attribute(VASurfaceAttribType type, unsigned flags, int value)
{
    VASurfaceAttrib attr{};
    attr.type = type;
    attr.flags = flags;
    attr.value.type = VAGenericValueTypeInteger;
    attr.value.value.i = value;
    return attr;
}

VAStatus terminate(VADriverContextP ctx)
{
    return protect([&] {
        std::unique_lock lock(admission);
        auto *state = static_cast<Display *>(ctx->pDriverData);
        if (!state || state->closing)
            return VA_STATUS_ERROR_INVALID_DISPLAY;
        state->closing = true;
        calls_drained.wait(lock, [&] { return state->calls == 0; });
        ctx->pDriverData = nullptr;
        lock.unlock();
        delete state;
        return VA_STATUS_SUCCESS;
    });
}

constexpr std::array h264_profiles{VAProfileH264ConstrainedBaseline, VAProfileH264Main,
                                   VAProfileH264High};

bool h264_profile(VAProfile profile)
{
    return std::find(h264_profiles.begin(), h264_profiles.end(), profile) != h264_profiles.end();
}

bool hevc_444_profile(VAProfile profile)
{
    return profile == VAProfileHEVCMain444 || profile == VAProfileHEVCMain444_10;
}

NvdecHevc::Extent hevc_decode_maximum(VAProfile profile)
{
    const bool full_chroma = hevc_444_profile(profile) || profile == VAProfileHEVCMain444_12;
    return NvdecHevc::maximum_extent(full_chroma ? 3 : 1);
}

bool hevc_uhd_profile(VAProfile profile)
{
    return profile == VAProfileHEVCMain || profile == VAProfileHEVCMain10;
}

bool hevc_profile(VAProfile profile)
{
    return hevc_uhd_profile(profile) || hevc_444_profile(profile);
}

#ifdef TEGRA_EXPERIMENTAL_VP8
constexpr bool vp8_exposed = true;
#else
constexpr bool vp8_exposed = false;
#endif

bool vp8_profile(VAProfile profile)
{
    return profile == VAProfileVP8Version0_3;
}

#ifdef TEGRA_EXPERIMENTAL_VP9
constexpr bool vp9_exposed = true;
#else
constexpr bool vp9_exposed = false;
#endif

bool vp9_profile(VAProfile profile)
{
    return profile == VAProfileVP9Profile0 || profile == VAProfileVP9Profile2;
}

#ifdef TEGRA_EXPERIMENTAL_MPEG2
constexpr bool mpeg2_exposed = true;
#else
constexpr bool mpeg2_exposed = false;
#endif

bool mpeg2_profile(VAProfile profile)
{
    return profile == VAProfileMPEG2Main;
}

#ifdef TEGRA_EXPERIMENTAL_MPEG4
constexpr bool mpeg4_exposed = true;
#else
constexpr bool mpeg4_exposed = false;
#endif

bool mpeg4_profile(VAProfile profile)
{
    return profile == VAProfileMPEG4Simple || profile == VAProfileMPEG4AdvancedSimple;
}

#ifdef TEGRA_EXPERIMENTAL_P012
constexpr bool p012_exposed = true;
#else
constexpr bool p012_exposed = false;
#endif

bool hevc_decode_profile(VAProfile profile)
{
    return hevc_profile(profile) ||
           (p012_exposed && (profile == VAProfileHEVCMain12 || profile == VAProfileHEVCMain444_12));
}

bool vc1_profile(VAProfile profile)
{
    return profile == VAProfileVC1Advanced || profile == VAProfileVC1Main || profile == VAProfileVC1Simple;
}

bool decode_profile(VAProfile profile)
{
    return h264_profile(profile) || profile == VAProfileH264StereoHigh || hevc_decode_profile(profile) ||
           vc1_profile(profile) ||
           (vp8_exposed && vp8_profile(profile)) || (vp9_exposed && vp9_profile(profile)) ||
           (mpeg2_exposed && mpeg2_profile(profile)) || (mpeg4_exposed && mpeg4_profile(profile));
}

bool encode_profile(VAProfile profile)
{
    return h264_profile(profile) || profile == h264_high444_profile || hevc_profile(profile) ||
           profile == VAProfileVP9Profile0;
}

unsigned rt_format(SurfaceFormat pixels)
{
    if (const auto *full = std::get_if<Pixel444>(&pixels))
        return *full == Pixel444::p412 ? VA_RT_FORMAT_YUV444_12 :
               *full == Pixel444::p410 ? VA_RT_FORMAT_YUV444_10 : VA_RT_FORMAT_YUV444;
    if (const auto *jpeg = std::get_if<PixelJpeg>(&pixels))
        return *jpeg == PixelJpeg::gray ? VA_RT_FORMAT_YUV400 : VA_RT_FORMAT_YUV422;
    const auto format = std::get<Pixel420>(pixels);
    return format == Pixel420::p012 ? VA_RT_FORMAT_YUV420_12 :
           format == Pixel420::p010 ? VA_RT_FORMAT_YUV420_10 : VA_RT_FORMAT_YUV420;
}

VAStatus supported_config(Display &state, VAProfile profile, VAEntrypoint entrypoint)
{
    if (profile == VAProfileJPEGBaseline)
        return state.jpeg_available && (entrypoint == VAEntrypointEncPicture || entrypoint == VAEntrypointVLD) ?
            VA_STATUS_SUCCESS : VA_STATUS_ERROR_UNSUPPORTED_ENTRYPOINT;
    if (profile != VAProfileNone && !decode_profile(profile) && !encode_profile(profile))
        return VA_STATUS_ERROR_UNSUPPORTED_PROFILE;
    if (entrypoint == VAEntrypointEncSlice && encode_profile(profile))
        return state.encode_available ? VA_STATUS_SUCCESS : VA_STATUS_ERROR_UNSUPPORTED_ENTRYPOINT;
    if (entrypoint == VAEntrypointVLD && decode_profile(profile))
        return state.h264_available ? VA_STATUS_SUCCESS : VA_STATUS_ERROR_UNSUPPORTED_PROFILE;
    if (entrypoint == VAEntrypointVideoProc && profile == VAProfileNone)
        return VA_STATUS_SUCCESS;
    return VA_STATUS_ERROR_UNSUPPORTED_ENTRYPOINT;
}

constexpr std::array config_types{VAConfigAttribRTFormat, VAConfigAttribDecSliceMode,
                                  VAConfigAttribRateControl, VAConfigAttribEncMaxRefFrames,
                                  VAConfigAttribEncPackedHeaders, VAConfigAttribEncMaxSlices,
                                  VAConfigAttribEncHEVCFeatures, VAConfigAttribEncHEVCBlockSizes, VAConfigAttribEncJPEG,
                                  VAConfigAttribProcessingRate};

bool packed_hevc_cqp_profile(VAProfile profile)
{
#ifdef TEGRA_EXPERIMENTAL_HEVC_PACKED_CQP
    return profile == VAProfileHEVCMain || profile == VAProfileHEVCMain10;
#else
    (void)profile;
    return false;
#endif
}

// Xavier NX data sheet DS-10184-001, tables 7 and 8. A VA configuration
// currently uses one codec engine. Encode uses the lower published HP rate.
unsigned processing_rate(VAProfile profile, VAEntrypoint entrypoint)
{
    static const bool xavier_nx = [] {
        std::ifstream file("/sys/firmware/devicetree/base/compatible");
        std::string id;
        while (std::getline(file, id, '\0'))
            if (id.rfind("nvidia,p3668-", 0) == 0 || id.find("+p3668-") != std::string::npos)
                return true;
        // Containers commonly mask the device tree. The Tegra SoC device
        // also publishes the board model through ordinary read-only sysfs.
        std::ifstream machine("/sys/devices/soc0/machine");
        std::getline(machine, id);
        const std::string model = "NVIDIA Jetson Xavier NX";
        return id == model || id.rfind(model + " ", 0) == 0;
    }();
    if (!xavier_nx)
        return 0;

    unsigned megapixels = 0;
    if (entrypoint == VAEntrypointVLD) {
        if (h264_profile(profile))
            megapixels = 740;
        else if (profile == VAProfileH264StereoHigh)
            megapixels = 370;
        else if (hevc_uhd_profile(profile) || profile == VAProfileHEVCMain12)
            megapixels = 1300;
        else if (profile == VAProfileHEVCMain444_12)
            megapixels = 650;
        else if (vp9_profile(profile))
            megapixels = 1000;
    } else if (entrypoint == VAEntrypointEncSlice) {
        if (h264_profile(profile))
            megapixels = 370;
        else if (hevc_uhd_profile(profile))
            megapixels = 350;
        else if (profile == VAProfileVP9Profile0)
            megapixels = 410;
    }
    // VA processing rates in 16x16 luma macroblock equivalents per second.
    return megapixels * 1000000U / 256;
}

VAStatus query_processing_rate(VADriverContextP ctx, VAConfigID id,
                               VAProcessingRateParameter *params, unsigned *rate)
{
    const auto config = display(ctx).configs.lookup(id);
    if (!config)
        return VA_STATUS_ERROR_INVALID_CONFIG;
    if (!rate)
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    const unsigned peak = processing_rate(config->profile, config->entrypoint);
    if (!peak)
        return VA_STATUS_ERROR_UNIMPLEMENTED;
    if (params) {
        if (config->entrypoint == VAEntrypointVLD) {
            if (params->proc_buf_dec.level_idc)
                return VA_STATUS_ERROR_UNIMPLEMENTED;
        } else {
            const auto &enc = params->proc_buf_enc;
            if (enc.level_idc || enc.quality_level || enc.intra_period || enc.ip_period)
                return VA_STATUS_ERROR_UNIMPLEMENTED;
        }
    }
    *rate = peak;
    return VA_STATUS_SUCCESS;
}

unsigned config_value(VAProfile profile, VAEntrypoint entrypoint, VAConfigAttribType type)
{
    if (type == VAConfigAttribProcessingRate) {
        if (!processing_rate(profile, entrypoint))
            return VA_ATTRIB_NOT_SUPPORTED;
        return entrypoint == VAEntrypointVLD ? VA_PROCESSING_RATE_DECODE : VA_PROCESSING_RATE_ENCODE;
    }
    if (type == VAConfigAttribRTFormat) {
        if (entrypoint == VAEntrypointVideoProc)
            return VA_RT_FORMAT_YUV420 | VA_RT_FORMAT_YUV420_10 | (p012_exposed ? VA_RT_FORMAT_YUV420_12 : 0);
        if (profile == VAProfileJPEGBaseline && entrypoint == VAEntrypointVLD)
            return VA_RT_FORMAT_YUV420 | VA_RT_FORMAT_YUV422 | VA_RT_FORMAT_YUV444 | VA_RT_FORMAT_YUV400;
        if (profile == VAProfileHEVCMain444 || profile == h264_high444_profile)
            return VA_RT_FORMAT_YUV444;
        if (profile == VAProfileHEVCMain444_10)
            return VA_RT_FORMAT_YUV444_10;
        if (profile == VAProfileHEVCMain444_12)
            return VA_RT_FORMAT_YUV444_12;
        if (profile == VAProfileHEVCMain12)
            return VA_RT_FORMAT_YUV420_12;
        if (profile == VAProfileVP9Profile2)
            return VA_RT_FORMAT_YUV420_10 | (p012_exposed ? VA_RT_FORMAT_YUV420_12 : 0);
        return profile == VAProfileHEVCMain10 ? VA_RT_FORMAT_YUV420_10 : VA_RT_FORMAT_YUV420;
    }
    if (entrypoint == VAEntrypointEncPicture && profile == VAProfileJPEGBaseline) {
        switch (type) {
        case VAConfigAttribRateControl: return VA_RC_NONE | VA_RC_CQP;
        case VAConfigAttribEncPackedHeaders: return VA_ENC_PACKED_HEADER_RAW_DATA;
        case VAConfigAttribEncMaxSlices: return 1;
        case VAConfigAttribEncJPEG: {
            VAConfigAttribValEncJPEG jpeg{};
            jpeg.bits.max_num_components = 3;
            jpeg.bits.max_num_scans = 1;
            jpeg.bits.max_num_huffman_tables = 2;
            jpeg.bits.max_num_quantization_tables = 2;
            return jpeg.value;
        }
        default: return VA_ATTRIB_NOT_SUPPORTED;
        }
    }
    if (entrypoint == VAEntrypointVLD && type == VAConfigAttribDecSliceMode)
        return VA_DEC_SLICE_MODE_NORMAL;
    if (entrypoint == VAEntrypointEncSlice) {
        if (hevc_profile(profile)) {
            if (type == VAConfigAttribEncHEVCFeatures) {
                VAConfigAttribValEncHEVCFeatures features{};
                features.bits.amp = VA_FEATURE_REQUIRED;
                features.bits.sao = VA_FEATURE_REQUIRED;
                features.bits.transform_skip = VA_FEATURE_REQUIRED;
                if (profile == VAProfileHEVCMain444 || profile == VAProfileHEVCMain444_10)
                    features.bits.transquant_bypass = VA_FEATURE_SUPPORTED;
                return features.value;
            }
            if (type == VAConfigAttribEncHEVCBlockSizes) {
                VAConfigAttribValEncHEVCBlockSizes blocks{};
                blocks.bits.log2_max_coding_tree_block_size_minus3 = 2;
                blocks.bits.log2_min_coding_tree_block_size_minus3 = 2;
                blocks.bits.log2_min_luma_coding_block_size_minus3 = packed_hevc_cqp_profile(profile) ? 1 : 0;
                blocks.bits.log2_max_luma_transform_block_size_minus2 = 3;
                blocks.bits.max_max_transform_hierarchy_depth_inter = 3;
                blocks.bits.min_max_transform_hierarchy_depth_inter = 3;
                blocks.bits.max_max_transform_hierarchy_depth_intra = 3;
                blocks.bits.min_max_transform_hierarchy_depth_intra = 3;
                return blocks.value;
            }
        }
        switch (type) {
        case VAConfigAttribRateControl:
            if (packed_hevc_cqp_profile(profile))
                return VA_RC_CQP;
            return h264_profile(profile) || hevc_profile(profile) ||
                   (profile == VAProfileVP9Profile0 && Vp9RateControl::available())
                ? VA_RC_CQP | VA_RC_CBR | VA_RC_VBR : VA_RC_CQP;
        case VAConfigAttribEncMaxRefFrames:
            if (packed_hevc_cqp_profile(profile))
                return 1;
#ifdef TEGRA_EXPERIMENTAL_HEVC_B
            if (hevc_profile(profile))
                return 1 | (1U << 16);
#endif
#ifdef TEGRA_EXPERIMENTAL_H264_B
            if (profile == VAProfileH264Main || profile == VAProfileH264High)
                return 1 | (1U << 16);
#endif
            return 1;
        case VAConfigAttribEncPackedHeaders:
            if (hevc_profile(profile))
                return VA_ENC_PACKED_HEADER_MISC | VA_ENC_PACKED_HEADER_RAW_DATA |
                    (packed_hevc_cqp_profile(profile) ? VA_ENC_PACKED_HEADER_SEQUENCE : 0);
            if (h264_profile(profile))
                return VA_ENC_PACKED_HEADER_SEQUENCE | VA_ENC_PACKED_HEADER_PICTURE |
                       VA_ENC_PACKED_HEADER_MISC | VA_ENC_PACKED_HEADER_RAW_DATA;
            return profile == h264_high444_profile
                ? VA_ENC_PACKED_HEADER_SEQUENCE | VA_ENC_PACKED_HEADER_PICTURE : 0;
        case VAConfigAttribEncMaxSlices: return 1;
        default: break;
        }
    }
    return VA_ATTRIB_NOT_SUPPORTED;
}

VAStatus profiles(VADriverContextP ctx, VAProfile *out, int *count)
{
    if (!out || !count)
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    out[0] = VAProfileNone;
    *count = 1;
    auto &state = display(ctx);
    for (const auto profile : h264_profiles)
        if (state.h264_available || (encode_profile(profile) && state.encode_available))
            out[(*count)++] = profile;
    if (state.h264_available) {
        out[(*count)++] = VAProfileH264StereoHigh;
        out[(*count)++] = VAProfileVC1Advanced;
        out[(*count)++] = VAProfileVC1Main;
        out[(*count)++] = VAProfileVC1Simple;
    }
    if (state.h264_available || state.encode_available) {
        out[(*count)++] = VAProfileHEVCMain;
        out[(*count)++] = VAProfileHEVCMain10;
    }
    if (state.encode_available)
        out[(*count)++] = h264_high444_profile;
    if (state.encode_available || state.h264_available) {
        out[(*count)++] = VAProfileHEVCMain444;
        out[(*count)++] = VAProfileHEVCMain444_10;
    }
    if (state.jpeg_available)
        out[(*count)++] = VAProfileJPEGBaseline;
    if (p012_exposed && state.h264_available) {
        out[(*count)++] = VAProfileHEVCMain12;
        out[(*count)++] = VAProfileHEVCMain444_12;
    }
    if (mpeg2_exposed && state.h264_available)
        out[(*count)++] = VAProfileMPEG2Main;
    if (mpeg4_exposed && state.h264_available) {
        out[(*count)++] = VAProfileMPEG4Simple;
        out[(*count)++] = VAProfileMPEG4AdvancedSimple;
    }
    if (vp8_exposed && state.h264_available)
        out[(*count)++] = VAProfileVP8Version0_3;
    if ((vp9_exposed && state.h264_available) || state.encode_available)
        out[(*count)++] = VAProfileVP9Profile0;
    if (vp9_exposed && state.h264_available)
        out[(*count)++] = VAProfileVP9Profile2;
    return VA_STATUS_SUCCESS;
}

VAStatus entrypoints(VADriverContextP ctx, VAProfile profile, VAEntrypoint *out, int *count)
{
    auto &state = display(ctx);
    if (profile != VAProfileNone && !(decode_profile(profile) && state.h264_available) &&
        !(encode_profile(profile) && state.encode_available) &&
        !(profile == VAProfileJPEGBaseline && state.jpeg_available))
        return VA_STATUS_ERROR_UNSUPPORTED_PROFILE;
    if (!out || !count)
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    *count = 0;
    if (profile == VAProfileNone)
        out[(*count)++] = VAEntrypointVideoProc;
    else if (decode_profile(profile) && state.h264_available)
        out[(*count)++] = VAEntrypointVLD;
    if (encode_profile(profile) && state.encode_available)
        out[(*count)++] = VAEntrypointEncSlice;
    if (profile == VAProfileJPEGBaseline && state.jpeg_available) {
        out[(*count)++] = VAEntrypointEncPicture;
        out[(*count)++] = VAEntrypointVLD;
    }
    return VA_STATUS_SUCCESS;
}

VAStatus config_attributes(VADriverContextP ctx, VAProfile profile, VAEntrypoint entrypoint,
                           VAConfigAttrib *attrs, int count)
{
    const auto result = supported_config(display(ctx), profile, entrypoint);
    if (result != VA_STATUS_SUCCESS)
        return result;
    if (count < 0 || (count && !attrs))
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    for (int index = 0; index < count; ++index)
        attrs[index].value = config_value(profile, entrypoint, attrs[index].type);
    return VA_STATUS_SUCCESS;
}

VAStatus create_config(VADriverContextP ctx, VAProfile profile, VAEntrypoint entrypoint,
                       VAConfigAttrib *attrs, int count, VAConfigID *id)
{
    const auto result = supported_config(display(ctx), profile, entrypoint);
    if (result != VA_STATUS_SUCCESS)
        return result;
    if (!id || count < 0 || (count && !attrs))
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    auto formats = config_value(profile, entrypoint, VAConfigAttribRTFormat);
    unsigned packed_headers = 0;
    unsigned rc_mode = entrypoint == VAEntrypointEncPicture ? VA_RC_NONE : VA_RC_CQP;
    for (int index = 0; index < count; ++index) {
        const auto &requested = attrs[index];
        if (requested.type == VAConfigAttribRTFormat) {
            if (!requested.value || (requested.value & ~formats))
                return VA_STATUS_ERROR_UNSUPPORTED_RT_FORMAT;
            formats = requested.value;
        } else if (requested.type == VAConfigAttribEncPackedHeaders) {
            const auto available = config_value(profile, entrypoint, requested.type);
            if (available == VA_ATTRIB_NOT_SUPPORTED || (requested.value & ~available))
                return VA_STATUS_ERROR_ATTR_NOT_SUPPORTED;
            packed_headers = requested.value;
        } else if (requested.type == VAConfigAttribRateControl) {
            const auto available = config_value(profile, entrypoint, requested.type);
            if (available == VA_ATTRIB_NOT_SUPPORTED || !requested.value ||
                (requested.value & (requested.value - 1)) || (requested.value & ~available))
                return VA_STATUS_ERROR_ATTR_NOT_SUPPORTED;
            rc_mode = requested.value;
        } else {
            const auto value = config_value(profile, entrypoint, requested.type);
            if (value == VA_ATTRIB_NOT_SUPPORTED || value != requested.value)
                return VA_STATUS_ERROR_ATTR_NOT_SUPPORTED;
        }
    }
    *id = display(ctx).configs.insert(std::make_shared<Config>(Config{profile, entrypoint, formats, packed_headers, rc_mode}));
    return VA_STATUS_SUCCESS;
}

VAStatus destroy_config(VADriverContextP ctx, VAConfigID id)
{
    return display(ctx).configs.remove(id) ? VA_STATUS_SUCCESS : VA_STATUS_ERROR_INVALID_CONFIG;
}

VAStatus query_config(VADriverContextP ctx, VAConfigID id, VAProfile *profile,
                      VAEntrypoint *entrypoint, VAConfigAttrib *attrs, int *count)
{
    const auto config = display(ctx).configs.lookup(id);
    if (!config)
        return VA_STATUS_ERROR_INVALID_CONFIG;
    if (!profile || !entrypoint || !attrs || !count)
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    *profile = config->profile;
    *entrypoint = config->entrypoint;
    *count = 0;
    const bool encoding = config->entrypoint == VAEntrypointEncSlice || config->entrypoint == VAEntrypointEncPicture;
    for (auto type : config_types) {
        unsigned value;
        if (type == VAConfigAttribRTFormat)
            value = config->formats;
        else if (encoding && type == VAConfigAttribEncPackedHeaders)
            value = config->packed_headers;
        else if (encoding && type == VAConfigAttribRateControl)
            value = config->rate_control;
        else
            value = config_value(config->profile, config->entrypoint, type);
        if (value != VA_ATTRIB_NOT_SUPPORTED)
            attrs[(*count)++] = {type, value};
    }
    return VA_STATUS_SUCCESS;
}

struct SurfaceLimits {
    unsigned min_width, min_height, max_width, max_height;
};

SurfaceLimits surface_limits(const Config &config)
{
    const auto profile = config.profile;
    if (profile == VAProfileJPEGBaseline)
        return {jpeg_min_extent, jpeg_min_extent, jpeg_max_extent, jpeg_max_extent};
    if (config.entrypoint == VAEntrypointEncSlice) {
        if (profile == VAProfileVP9Profile0)
            return {NvencVp9::min_width, NvencVp9::min_height, NvencVp9::max_width, NvencVp9::max_coded_height};
        if (hevc_profile(profile))
            return {NvencHevc::min_width, NvencHevc::min_height, NvencHevc::max_width, NvencHevc::max_coded_height};
        return {NvencH264::min_width, NvencH264::min_height, NvencH264::max_width, NvencH264::max_coded_height};
    }
    if (config.entrypoint == VAEntrypointVideoProc) {
        constexpr unsigned min_vpp_extent = 16;
        return {min_vpp_extent, min_vpp_extent, max_extent, max_extent};
    }
    if (hevc_decode_profile(profile)) {
        const auto maximum = hevc_decode_maximum(profile);
        return {NvdecHevc::min_width, NvdecHevc::min_height, maximum.width, maximum.height};
    }
    if (vp9_profile(profile))
        return {NvdecVp9::min_width, NvdecVp9::min_height, NvdecVp9::max_width, NvdecVp9::max_height};
    if (vp8_profile(profile))
        return {NvdecVp8::min_width, NvdecVp8::min_height, NvdecVp8::max_width, NvdecVp8::max_height};
    if (mpeg4_profile(profile))
        return {NvdecMpeg2::mpeg4_min_width, NvdecMpeg2::mpeg4_min_height, NvdecMpeg2::max_width, NvdecMpeg2::max_height};
    if (mpeg2_profile(profile))
        return {NvdecMpeg2::min_width, NvdecMpeg2::min_height, NvdecMpeg2::max_width, NvdecMpeg2::max_height};
    if (vc1_profile(profile))
        return {vc1_min_width, vc1_min_height, vc1_max_width, vc1_max_height};
    if (profile == VAProfileH264StereoHigh)
        return {h264_min_width, h264_min_height, h264_narrow_max_width, h264_narrow_max_height};
    return {h264_min_width, h264_min_height, h264_max_width, h264_max_height};
}

VAStatus query_surfaces(VADriverContextP ctx, VAConfigID id, VASurfaceAttrib *attrs,
                        unsigned *count)
{
    const auto config = display(ctx).configs.lookup(id);
    if (!config)
        return VA_STATUS_ERROR_INVALID_CONFIG;
    if (!count)
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    constexpr unsigned get = VA_SURFACE_ATTRIB_GETTABLE;
    constexpr unsigned set = get | VA_SURFACE_ATTRIB_SETTABLE;
    const auto limits = surface_limits(*config);
    const bool prime_layouts = config->formats & (VA_RT_FORMAT_YUV420 | VA_RT_FORMAT_YUV420_10 | VA_RT_FORMAT_YUV420_12);
    const VASurfaceAttrib available[] = {
        attribute(VASurfaceAttribMemoryType, set, VA_SURFACE_ATTRIB_MEM_TYPE_VA |
            ((prime_layouts || (config->formats & VA_RT_FORMAT_YUV444_12))
                ? VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2 : 0)),
        attribute(VASurfaceAttribUsageHint, set, VA_SURFACE_ATTRIB_USAGE_HINT_GENERIC),
        attribute(VASurfaceAttribMinWidth, get, limits.min_width),
        attribute(VASurfaceAttribMinHeight, get, limits.min_height),
        attribute(VASurfaceAttribMaxWidth, get, limits.max_width),
        attribute(VASurfaceAttribMaxHeight, get, limits.max_height),
    };
    constexpr std::array<SurfaceFormat, 9> candidates{
        Pixel420::nv12, Pixel420::p010, Pixel420::p012, Pixel444::nv24, Pixel444::p410, Pixel444::p412,
        PixelJpeg::gray, PixelJpeg::yuv422h, PixelJpeg::yuv422v};
    const auto allowed = [&](SurfaceFormat pixels) { return config->formats & rt_format(pixels); };
#if VA_CHECK_VERSION(1, 21, 0)
    const bool aligned_hevc = config->entrypoint == VAEntrypointEncSlice && packed_hevc_cqp_profile(config->profile);
#else
    constexpr bool aligned_hevc = false;
#endif
    const unsigned required = std::size(available) + prime_layouts + aligned_hevc +
        std::count_if(candidates.begin(), candidates.end(), allowed);
    const bool short_list = attrs && *count < required;
    *count = required;
    if (short_list)
        return VA_STATUS_ERROR_MAX_NUM_EXCEEDED;
    if (attrs) {
        for (auto pixels : candidates)
            if (allowed(pixels))
                *attrs++ = attribute(VASurfaceAttribPixelFormat, set, fourcc(pixels));
        attrs = std::copy(std::begin(available), std::end(available), attrs);
        if (prime_layouts) {
            VASurfaceAttrib modifier{VASurfaceAttribDRMFormatModifiers, VA_SURFACE_ATTRIB_SETTABLE, {}};
            modifier.value.type = VAGenericValueTypePointer;
            modifier.value.value.p = nullptr;
            *attrs++ = modifier;
        }
#if VA_CHECK_VERSION(1, 21, 0)
        if (aligned_hevc)
            *attrs = attribute(VASurfaceAttribAlignmentSize, get, 0x55); // log2(32) for both dimensions.
#endif
    }
    return VA_STATUS_SUCCESS;
}

bool prime_420_format(SurfaceFormat format)
{
    // The VA and DRM fourcc values match for these three semiplanar formats.
    return std::holds_alternative<Pixel420>(format);
}

constexpr std::uint64_t xavier_block_linear(unsigned block_height)
{
    // Uncompressed, Xavier sector order, 8-row GOB, generic page kind.
    return DRM_FORMAT_MOD_NVIDIA_BLOCK_LINEAR_2D(0, 1, 0, 0xfe, block_height);
}

void import_prime_surface(Surface &surface, const std::shared_ptr<const DrmDevice> &device,
                          const VADRMPRIMESurfaceDescriptor &metadata)
{
    const auto format = surface.format;
    const auto width = surface.layout.width;
    const auto height = surface.layout.height;
    if (format == SurfaceFormat{Pixel444::p412}) {
        const auto &object = metadata.objects[0];
        const auto &plane = metadata.layers[0];
        if (metadata.fourcc != VA_FOURCC_Y412 || metadata.width != width || metadata.height != height ||
            metadata.num_objects != 1 || metadata.num_layers != 1 ||
            plane.drm_format != DRM_FORMAT_Y412 || plane.num_planes != 1 || plane.object_index[0] ||
            object.drm_format_modifier != DRM_FORMAT_MOD_LINEAR)
            throw std::invalid_argument("unsupported Y412 PRIME2 descriptor");
        const auto row_bytes = 8 * width;
        const auto pitch = plane.pitch[0];
        const auto offset = plane.offset[0];
        const auto end = std::uint64_t(offset) + std::uint64_t(pitch) * (height - 1) + row_bytes;
        if (pitch < row_bytes || end > object.size)
            throw std::invalid_argument("Y412 PRIME2 plane exceeds its declared object");
        auto buffer = GemBuffer::import_dma_buf(device, object.fd, object.size);
        if (end > buffer->size())
            throw std::invalid_argument("Y412 PRIME2 plane exceeds its GEM mapping");
        surface.backing = std::move(buffer);
        surface.imported_y412 = Surface::PackedPlane{pitch, offset};
        surface.sharing = Surface::Sharing::imported;
        return;
    }
    const bool nv12 = format == SurfaceFormat{Pixel420::nv12};
    if (!prime_420_format(format) || metadata.fourcc != fourcc(format) ||
        metadata.width != width || metadata.height != height ||
        (metadata.num_objects != 1 && metadata.num_objects != 2) ||
        (metadata.num_layers != 1 && metadata.num_layers != 2))
        throw std::invalid_argument("unsupported PRIME2 surface descriptor");
    const auto &y = metadata.layers[0];
    const bool separate = metadata.num_layers == 2;
    const auto &uv = metadata.layers[separate ? 1 : 0];
    const unsigned uv_plane = separate ? 0 : 1;
    if (separate ? (y.num_planes != 1 || uv.num_planes != 1 ||
                    y.drm_format != (nv12 ? DRM_FORMAT_R8 : DRM_FORMAT_R16) ||
                    uv.drm_format != (nv12 ? DRM_FORMAT_GR88 : DRM_FORMAT_GR1616)) :
                   (y.num_planes != 2 || y.drm_format != fourcc(format)))
        throw std::invalid_argument("invalid PRIME2 plane formats");
    const auto yi = y.object_index[0];
    const auto uvi = uv.object_index[uv_plane];
    const bool split = metadata.num_objects == 2;
    if (yi >= metadata.num_objects || uvi >= metadata.num_objects || split == (yi == uvi))
        throw std::invalid_argument("invalid PRIME2 plane object indices");
    const auto import = [&](unsigned index, std::size_t extent) {
        const auto &obj = metadata.objects[index];
        if (extent > obj.size)
            throw std::invalid_argument("invalid PRIME2 object size");
        auto buffer = GemBuffer::import_dma_buf(device, obj.fd, obj.size);
        if (extent > buffer->size())
            throw std::invalid_argument("PRIME2 plane exceeds the existing GEM mapping");
        return buffer;
    };
    const auto y_pitch = y.pitch[0];
    const auto uv_pitch = uv.pitch[uv_plane];
    const auto y_offset = y.offset[0];
    const auto uv_offset = uv.offset[uv_plane];
    const auto row_bytes = width * sample_bytes(format);
    if (y_pitch < row_bytes || uv_pitch < row_bytes)
        throw std::invalid_argument("PRIME2 pitch is too short");
    const auto modifier = metadata.objects[yi].drm_format_modifier;
    if (metadata.objects[uvi].drm_format_modifier != modifier)
        throw std::invalid_argument("inconsistent PRIME2 plane modifiers");
    const Nv12Layout layout{width, height, y_pitch, y_offset, uv_offset};
    if (modifier != DRM_FORMAT_MOD_LINEAR) {
        const unsigned block_height = modifier & 15;
        if (block_height > 5 || modifier != xavier_block_linear(block_height) || split ||
            y_offset || y_pitch != uv_pitch || uv_offset % (512U << block_height))
            throw std::invalid_argument("unsupported Xavier block-linear PRIME2 layout");
        const BlockLinear420 tiled{width, height, y_pitch, block_height, uv_offset, false,
                                  std::get<Pixel420>(format)};
        surface.backing = import(yi, uv_offset + tiled.chroma_size());
        surface.native_layout = tiled;
    } else if (split) {
        // Reuse the VIC pitch and alignment checks for each independent plane.
        Nv12Layout{width, height, y_pitch, y_offset}.size();
        Nv12Layout{width, height, uv_pitch, uv_offset}.size();
        auto luma = import(yi, y_offset + std::size_t(y_pitch) * height);
        auto chroma = import(uvi, uv_offset + std::size_t(uv_pitch) * (height / 2));
        if (luma == chroma)
            throw std::invalid_argument("separate PRIME2 planes alias the same GEM");
        surface.backing = std::move(luma);
        surface.split = Surface::SplitPlanes{layout, uv_pitch, std::move(chroma)};
    } else {
        if (y_pitch != uv_pitch || !uv_offset)
            throw std::invalid_argument("invalid single-object PRIME2 layout");
        surface.backing = import(yi, layout.size());
        surface.layout = layout;
    }
    surface.imported_linear = modifier == DRM_FORMAT_MOD_LINEAR;
    surface.sharing = Surface::Sharing::imported;
}

VAStatus create_surfaces(VADriverContextP ctx, unsigned format, unsigned width, unsigned height,
                         VASurfaceID *ids, unsigned count, VASurfaceAttrib *attrs, unsigned attr_count)
{
    SurfaceFormat pixels;
    switch (format) {
    case VA_RT_FORMAT_YUV420: pixels = Pixel420::nv12; break;
    case VA_RT_FORMAT_YUV420_10: pixels = Pixel420::p010; break;
    case VA_RT_FORMAT_YUV420_12:
        if (!p012_exposed)
            return VA_STATUS_ERROR_UNSUPPORTED_RT_FORMAT;
        pixels = Pixel420::p012;
        break;
    case VA_RT_FORMAT_YUV400: pixels = PixelJpeg::gray; break;
    case VA_RT_FORMAT_YUV422: pixels = PixelJpeg::yuv422h; break;
    case VA_RT_FORMAT_YUV444: pixels = Pixel444::nv24; break;
    case VA_RT_FORMAT_YUV444_10: pixels = Pixel444::p410; break;
    case VA_RT_FORMAT_YUV444_12:
        if (!p012_exposed)
            return VA_STATUS_ERROR_UNSUPPORTED_RT_FORMAT;
        pixels = Pixel444::p412;
        break;
    default: return VA_STATUS_ERROR_UNSUPPORTED_RT_FORMAT;
    }
    if (!valid_storage_size(width, height, pixels) || !count || !ids || (attr_count && !attrs))
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    unsigned memory = VA_SURFACE_ATTRIB_MEM_TYPE_VA;
    bool memory_set = false;
    unsigned usage = 0;
    const VADRMPRIMESurfaceDescriptor *external = nullptr;
    const VADRMFormatModifierList *modifiers = nullptr;
    for (unsigned index = 0; index < attr_count; ++index) {
        const auto &attr = attrs[index];
        if (!(attr.flags & VA_SURFACE_ATTRIB_SETTABLE))
            continue;
        if (attr.type == VASurfaceAttribExternalBufferDescriptor) {
            if (external || attr.value.type != VAGenericValueTypePointer || !attr.value.value.p)
                return VA_STATUS_ERROR_INVALID_PARAMETER;
            external = static_cast<const VADRMPRIMESurfaceDescriptor *>(attr.value.value.p);
            continue;
        }
        if (attr.type == VASurfaceAttribDRMFormatModifiers) {
            if (modifiers || attr.value.type != VAGenericValueTypePointer || !attr.value.value.p)
                return VA_STATUS_ERROR_INVALID_PARAMETER;
            modifiers = static_cast<const VADRMFormatModifierList *>(attr.value.value.p);
            continue;
        }
        if (attr.value.type != VAGenericValueTypeInteger)
            return VA_STATUS_ERROR_ATTR_NOT_SUPPORTED;
        if (attr.type == VASurfaceAttribPixelFormat) {
            const auto selected = pixel_format(attr.value.value.i);
            if (selected && rt_format(*selected) == format) {
                pixels = *selected;
                continue;
            }
        }
        if (attr.type == VASurfaceAttribMemoryType) {
            if (memory_set)
                return VA_STATUS_ERROR_INVALID_PARAMETER;
            memory = attr.value.value.i;
            memory_set = true;
            continue;
        }
        if (attr.type == VASurfaceAttribUsageHint) {
            usage |= attr.value.value.i;
            continue;
        }
        return VA_STATUS_ERROR_ATTR_NOT_SUPPORTED;
    }
    const bool import = memory == VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2;
    if (memory != VA_SURFACE_ATTRIB_MEM_TYPE_VA && !import)
        return VA_STATUS_ERROR_UNSUPPORTED_MEMORY_TYPE;
    if (import != bool(external) || (import && modifiers))
        return VA_STATUS_ERROR_INVALID_PARAMETER;

    return protect([&] {
        auto &state = display(ctx);
        Nv12Layout layout{width, height, (width * sample_bytes(pixels) + 255) & ~255U};
        if (!import && (pixels == SurfaceFormat{Pixel420::p010} || pixels == SurfaceFormat{Pixel420::p012}))
            layout.align_plane_rows();
        // Keep the visible VIC plane heights and reserve room before UV for
        // a private upload or VPP output to serve as HEVC's coded input.
        if (!import && !modifiers && (pixels == SurfaceFormat{Pixel420::nv12} || pixels == SurfaceFormat{Pixel420::p010}) &&
            height % 32 && NvencHevc::valid_extent(width, height)) {
            const auto coded = NvencHevc::source_layout_420(width, height, std::get<Pixel420>(pixels));
            if (coded.uv_offset() != layout.uv_offset())
                layout.chroma_offset = coded.uv_offset();
        }
        unsigned created = 0;
        try {
            for (; created < count; ++created) {
                auto surface = std::make_shared<Surface>();
                surface->layout = layout;
                surface->format = pixels;
                surface->encoder_vpp_output = !modifiers && usage == (VA_SURFACE_ATTRIB_USAGE_HINT_ENCODER |
                                                        VA_SURFACE_ATTRIB_USAGE_HINT_VPP_WRITE);
                if (import)
                    import_prime_surface(*surface, state.device, external[created]);
                if (modifiers) {
                    const auto &list = modifiers[created];
                    if (!list.num_modifiers || !list.modifiers)
                        throw std::invalid_argument("empty VA DRM modifier list");
                    const auto last = list.modifiers + list.num_modifiers;
                    const auto selected = std::find_if(list.modifiers, last, [&](std::uint64_t value) {
                        const unsigned bh = value & 15;
                        return value == DRM_FORMAT_MOD_LINEAR || (prime_420_format(pixels) &&
                            bh <= 5 && value == xavier_block_linear(bh));
                    });
                    if (selected == last)
                        throw std::invalid_argument("unsupported VA DRM modifier list");
                    if (*selected != DRM_FORMAT_MOD_LINEAR) {
                        const unsigned bh = *selected & 15;
                        const unsigned block_rows = 8U << bh;
                        const unsigned pitch = (width * sample_bytes(pixels) + 63) & ~63U;
                        const auto offset = std::size_t(pitch) * ((height + block_rows - 1) & ~(block_rows - 1));
                        surface->native_layout = BlockLinear420{width, height, pitch, bh, offset, false,
                                                                 std::get<Pixel420>(pixels)};
                        surface->sharing = Surface::Sharing::native_allocation;
                    }
                }
                ids[created] = state.surfaces.insert(std::move(surface));
            }
        } catch (...) {
            while (created)
                state.surfaces.remove(ids[--created]);
            throw;
        }
        return VA_STATUS_SUCCESS;
    });
}

VAStatus export_surface(VADriverContextP ctx, VASurfaceID id, uint32_t memory, uint32_t flags, void *description)
{
    if (memory != VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2)
        return VA_STATUS_ERROR_UNSUPPORTED_MEMORY_TYPE;
    constexpr unsigned layer_flags = VA_EXPORT_SURFACE_SEPARATE_LAYERS | VA_EXPORT_SURFACE_COMPOSED_LAYERS;
    if (!description || (flags & ~(layer_flags | VA_EXPORT_SURFACE_READ_WRITE)) ||
        (flags & layer_flags) == layer_flags)
        return VA_STATUS_ERROR_INVALID_PARAMETER;

    return protect([&] {
        auto &state = display(ctx);
        std::unique_lock lock(state.mutex);
        const auto surface = state.surfaces.lookup(id);
        if (!surface)
            return VA_STATUS_ERROR_INVALID_SURFACE;
        const bool y412 = surface->format == SurfaceFormat{Pixel444::p412};
        if (!y412 && !prime_420_format(surface->format))
            return VA_STATUS_ERROR_INVALID_SURFACE;
        const auto status = state.wait(*surface, lock, VA_TIMEOUT_INFINITE);
        if (status != VA_STATUS_SUCCESS)
            return status;
        const bool native_allocation = surface->sharing == Surface::Sharing::native_allocation;
        // A prepared VPP image has no prediction references. A PRIME export
        // makes its linear backing authoritative, including for writable exports.
        const bool prepared_vpp = surface->tiled && surface->tiled->h264_prepared;
        const bool projection = y412 ? !surface->imported_y412 :
            native_allocation || surface->sharing == Surface::Sharing::exported_projection ||
            (surface->tiled && !prepared_vpp);
        if (projection && (flags & VA_EXPORT_SURFACE_READ_WRITE) != VA_EXPORT_SURFACE_READ_ONLY)
            return VA_STATUS_ERROR_INVALID_SURFACE;

        const auto view = surface->linear_view(surface->backing);
        const auto layout = view.layout;
        auto backing = view.luma;
        surface->cpu_busy = true;
        const auto sharing = surface->sharing;
        if (!y412) {
            if (projection && !native_allocation)
                surface->sharing = Surface::Sharing::exported_projection;
            else if (!surface->prime_shared())
                surface->sharing = Surface::Sharing::exported_linear;
        }
        lock.unlock();
        VADRMPRIMESurfaceDescriptor result{};
        result.num_objects = view.chroma ? 2 : 1;
        const auto export_object = [&](unsigned i, const std::shared_ptr<GemBuffer> &buffer) {
            auto &object = result.objects[i];
            object.fd = buffer->export_dma_buf();
            const auto size = lseek(object.fd, 0, SEEK_END);
            if (size <= 0 || std::uint64_t(size) > UINT32_MAX)
                throw std::invalid_argument("invalid exported PRIME2 object size");
            object.size = static_cast<uint32_t>(size);
            object.drm_format_modifier = surface->native_layout
                ? xavier_block_linear(surface->native_layout->block_height) : DRM_FORMAT_MOD_LINEAR;
        };
        for (unsigned i = 0; i < result.num_objects; ++i)
            result.objects[i].fd = -1;
        try {
            if (y412 && projection)
                backing = state.make_y412_projection(*surface);
            else if (!backing) {
                if (surface->native_layout)
                    backing = state.allocate_native(*surface->native_layout);
                else
                    backing = surface->tiled ? state.make_prime_projection(*surface) : state.allocate(layout);
            }
            export_object(0, backing);
            if (view.chroma)
                export_object(1, view.chroma);
        } catch (...) {
            for (unsigned i = 0; i < result.num_objects; ++i)
                if (result.objects[i].fd >= 0)
                    close(result.objects[i].fd);
            lock.lock();
            surface->sharing = sharing;
            surface->cpu_busy = false;
            state.completed_cpu_access();
            throw;
        }
        lock.lock();
        if (!y412) {
            surface->backing = std::move(backing);
            if (prepared_vpp)
                surface->tiled.reset();
        }
        surface->cpu_busy = false;
        state.completed_cpu_access();

        result.fourcc = fourcc(surface->format);
        result.width = layout.width;
        result.height = layout.height;
        if (y412) {
            result.num_layers = 1;
            result.layers[0].drm_format = DRM_FORMAT_Y412;
            result.layers[0].num_planes = 1;
            result.layers[0].pitch[0] = surface->imported_y412 ? surface->imported_y412->pitch : 8 * layout.width;
            result.layers[0].offset[0] = surface->imported_y412 ? surface->imported_y412->offset : 0;
            std::memcpy(description, &result, sizeof(result));
            return VA_STATUS_SUCCESS;
        }
        const bool nv12 = surface->format == SurfaceFormat{Pixel420::nv12};
        const bool separate = flags & VA_EXPORT_SURFACE_SEPARATE_LAYERS;
        result.num_layers = separate ? 2 : 1;
        auto &y = result.layers[0];
        auto &uv = result.layers[separate ? 1 : 0];
        const unsigned uv_plane = separate ? 0 : 1;
        y.drm_format = separate ? (nv12 ? DRM_FORMAT_R8 : DRM_FORMAT_R16) : result.fourcc;
        y.num_planes = separate ? 1 : 2;
        if (separate) {
            uv.drm_format = nv12 ? DRM_FORMAT_GR88 : DRM_FORMAT_GR1616;
            uv.num_planes = 1;
        }
        y.offset[0] = layout.luma_offset;
        y.pitch[0] = surface->native_layout ? surface->native_layout->stride : layout.stride;
        uv.object_index[uv_plane] = view.chroma ? 1 : 0;
        uv.offset[uv_plane] = surface->native_layout ? surface->native_layout->uv_offset
            : view.chroma ? layout.chroma_offset : layout.uv_offset();
        uv.pitch[uv_plane] = view.chroma ? view.chroma_pitch : y.pitch[0];
        std::memcpy(description, &result, sizeof(result));
        return VA_STATUS_SUCCESS;
    });
}

VAStatus create_legacy_surfaces(VADriverContextP ctx, int width, int height, int format,
                                int count, VASurfaceID *out)
{
    if (width < 0 || height < 0 || count <= 0)
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    return create_surfaces(ctx, format, width, height, out, count, nullptr, 0);
}

VAStatus destroy_surfaces(VADriverContextP ctx, VASurfaceID *ids, int count)
{
    if (count < 0 || (count && !ids))
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    auto &state = display(ctx);
    std::lock_guard lock(state.mutex);
    for (int index = 0; index < count; ++index) {
        if (!state.surfaces.lookup(ids[index]))
            return VA_STATUS_ERROR_INVALID_SURFACE;
        if (std::find(ids, ids + index, ids[index]) != ids + index)
            return VA_STATUS_ERROR_INVALID_PARAMETER;
    }
    for (int index = 0; index < count; ++index) {
        const auto surface = state.surfaces.remove(ids[index]);
        if (auto field = surface->pending_field.lock()) {
            field->destination.reset();
            std::visit([](auto &data) { data.stream = {}; }, field->data);
            field->references = {};
            surface->pending_field.reset();
        }
    }
    return VA_STATUS_SUCCESS;
}

VAStatus create_context(VADriverContextP ctx, VAConfigID config, int width, int height, int,
                        VASurfaceID *targets, int count, VAContextID *id)
{
    return protect([&] {
        auto &state = display(ctx);
        const auto selected = state.configs.lookup(config);
        if (!selected)
            return VA_STATUS_ERROR_INVALID_CONFIG;
        const bool decode = selected->entrypoint == VAEntrypointVLD;
        const bool jpeg = selected->profile == VAProfileJPEGBaseline;
        const bool encode = selected->entrypoint == VAEntrypointEncSlice;
        if (jpeg && !valid_size(width, height, jpeg_max_extent, jpeg_max_extent))
            return VA_STATUS_ERROR_INVALID_PARAMETER;
        const bool hevc = encode ? hevc_profile(selected->profile) : hevc_decode_profile(selected->profile);
        const bool vp9_decode = decode && vp9_profile(selected->profile);
        const bool vp9_encode = encode && selected->profile == VAProfileVP9Profile0;
        if (vp9_encode && !NvencVp9::supports_extent(width,
                height == static_cast<int>(NvencVp9::max_coded_height) ? NvencVp9::max_height : unsigned(height)))
            return VA_STATUS_ERROR_INVALID_PARAMETER;
        if (encode && !hevc && !vp9_encode && (width < static_cast<int>(NvencH264::min_width) ||
                       height < static_cast<int>(NvencH264::min_height) ||
                       width > static_cast<int>(NvencH264::max_width) ||
                       height > static_cast<int>(NvencH264::max_coded_height) ||
                       width % 16 || height % 16))
            return VA_STATUS_ERROR_INVALID_PARAMETER;
        if (encode && hevc) {
            const auto visible_height = std::min(height, static_cast<int>(NvencHevc::max_height));
            if (height > static_cast<int>(NvencHevc::max_coded_height) ||
                !NvencHevc::valid_extent(width, visible_height))
                return VA_STATUS_ERROR_INVALID_PARAMETER;
        }
        if (decode && hevc && !NvdecHevc::valid_extent(width, height, hevc_decode_maximum(selected->profile)))
            return VA_STATUS_ERROR_INVALID_PARAMETER;
        if (decode && !jpeg && !hevc) {
            const auto profile = selected->profile;
            if (width <= 0 || height <= 0)
                return VA_STATUS_ERROR_INVALID_PARAMETER;
            const bool valid = vp9_decode ? NvdecVp9::supports_extent(width, height)
                : vp8_profile(profile) ? NvdecVp8::supports_extent(width, height)
                : mpeg2_profile(profile) ? NvdecMpeg2::supports_extent(width, height)
                : mpeg4_profile(profile) ? NvdecMpeg2::supports_mpeg4_extent(width, height)
                : vc1_profile(profile) ? vc1_extent(width, height)
                                         : h264_extent(width, height, profile != VAProfileH264StereoHigh);
            if (!valid)
                return VA_STATUS_ERROR_INVALID_PARAMETER;
        }
        // VideoProc can declare no fixed dimensions or render targets.
        if ((width || height) && !(decode && hevc) && !vp9_decode && !valid_size(width, height))
            return VA_STATUS_ERROR_INVALID_PARAMETER;
        if (!id || count < 0 || (count && !targets))
            return VA_STATUS_ERROR_INVALID_PARAMETER;
        for (int index = 0; index < count; ++index) {
            const auto target = state.surfaces.lookup(targets[index]);
            if (!target)
                return VA_STATUS_ERROR_INVALID_SURFACE;
            if ((decode || (encode && !vp9_encode)) && (target->layout.width != static_cast<unsigned>(width) ||
                           target->layout.height != static_cast<unsigned>(height)))
                return VA_STATUS_ERROR_INVALID_PARAMETER;
            if (!(selected->formats & rt_format(target->format)))
                return VA_STATUS_ERROR_INVALID_SURFACE;
        }
        auto context = std::make_shared<Picture>();
        context->profile = selected->profile;
        context->formats = selected->formats;
        context->packed_headers = selected->packed_headers;
        if (decode)
            context->decode = std::make_shared<DecodeSession>(width, height);
        if (encode || (jpeg && !decode))
            context->encode = std::make_shared<EncodeSession>(width, height, selected->rate_control);
        *id = state.contexts.insert(std::move(context));
        return VA_STATUS_SUCCESS;
    });
}

VAStatus destroy_context(VADriverContextP ctx, VAContextID id)
{
    auto &state = display(ctx);
    std::lock_guard lock(state.mutex);
    const auto picture = state.contexts.lookup(id);
    if (!picture)
        return VA_STATUS_ERROR_INVALID_CONTEXT;
    if (picture->decode && picture->decode->vp9)
        picture->decode->vp9->context.reset();
    state.contexts.remove(id);
    return VA_STATUS_SUCCESS;
}

VAStatus create_buffer(VADriverContextP ctx, VAContextID id, VABufferType type, unsigned size,
                       unsigned elements, void *data, VABufferID *out)
{
    return protect([&] {
        auto &state = display(ctx);
        std::lock_guard lock(state.mutex);
        auto picture = state.contexts.lookup(id);
        if (!picture)
            return VA_STATUS_ERROR_INVALID_CONTEXT;
        std::uint64_t max_bytes = 4ULL * 1024 * 1024;
        if (picture->decode && type == VASliceDataBufferType) {
            if (hevc_decode_profile(picture->profile))
                max_bytes = hevc_max_access_unit_bytes;
            else if (vp9_profile(picture->profile))
                max_bytes = NvdecVp9::max_frame_bytes;
        } else if (picture->encode && type == VAEncCodedBufferType) {
            auto width = picture->encode->coded_width, height = picture->encode->coded_height;
            if (picture->profile == VAProfileVP9Profile0) {
                width = (width + 63) & ~63U;
                height = (height + 63) & ~63U;
            }
            if (hevc_profile(picture->profile)) {
                // The HEVC bitstream buffer covers the complete 32x32 CTU grid.
                width = (width + 31) & ~31U;
                height = (height + 31) & ~31U;
            }
            const unsigned bytes_per_pixel = picture->profile == VAProfileHEVCMain444 ||
                picture->profile == VAProfileHEVCMain444_10 ? 6 : 3;
            max_bytes = std::uint64_t(bytes_per_pixel) * width * height + 65536;
        }
        if (!out || !size || !elements || std::uint64_t(size) * elements > max_bytes)
            return VA_STATUS_ERROR_INVALID_PARAMETER;
        if (picture->decode) {
            if (type != VAPictureParameterBufferType && type != VAIQMatrixBufferType &&
                type != VASliceParameterBufferType && type != VASliceDataBufferType &&
                !(vp8_profile(picture->profile) && type == VAProbabilityBufferType) &&
                !(vc1_profile(picture->profile) && type == VABitPlaneBufferType) &&
                !(picture->profile == VAProfileJPEGBaseline && type == VAHuffmanTableBufferType))
                return VA_STATUS_ERROR_UNSUPPORTED_BUFFERTYPE;
        } else if (picture->encode) {
            switch (type) {
            case VAEncSequenceParameterBufferType:
            case VAEncPictureParameterBufferType:
            case VAEncSliceParameterBufferType:
            case VAEncMiscParameterBufferType:
                break;
            case VAQMatrixBufferType:
            case VAHuffmanTableBufferType:
                if (picture->profile != VAProfileJPEGBaseline || elements != 1)
                    return VA_STATUS_ERROR_UNSUPPORTED_BUFFERTYPE;
                break;
            case VAEncPackedHeaderParameterBufferType:
            case VAEncPackedHeaderDataBufferType:
                if (!picture->packed_headers)
                    return VA_STATUS_ERROR_UNSUPPORTED_BUFFERTYPE;
                if (elements != 1 || size > 8192)
                    return VA_STATUS_ERROR_INVALID_PARAMETER;
                break;
            case VAEncCodedBufferType:
                if (data || elements != 1)
                    return VA_STATUS_ERROR_INVALID_PARAMETER;
                break;
            default:
                return VA_STATUS_ERROR_UNSUPPORTED_BUFFERTYPE;
            }
        } else if (type != VAProcPipelineParameterBufferType ||
                   size != sizeof(VAProcPipelineParameterBuffer) || elements != 1) {
            return VA_STATUS_ERROR_INVALID_PARAMETER;
        }
        auto buffer = std::make_shared<Buffer>();
        buffer->owner = picture;
        buffer->element_size = size;
        buffer->type = type;
        // A coded buffer publishes the encoder's finished packet. Keep the
        // requested capacity in element_size until the packet arrives.
        const auto length = std::size_t(size) * elements;
        if (data) {
            const auto *first = static_cast<const std::byte *>(data);
            buffer->bytes.assign(first, first + length);
        } else if (type != VAEncCodedBufferType) {
            buffer->bytes.resize(length);
        }
        *out = state.buffers.insert(std::move(buffer));
        return VA_STATUS_SUCCESS;
    });
}

VAStatus buffer_info(VADriverContextP ctx, VABufferID id, VABufferType *type,
                     unsigned *size, unsigned *count)
{
    auto &state = display(ctx);
    std::lock_guard lock(state.mutex);
    const auto buffer = state.buffers.lookup(id);
    if (!buffer)
        return VA_STATUS_ERROR_INVALID_BUFFER;
    if (!type || !size || !count)
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    *type = buffer->type;
    *size = buffer->element_size;
    *count = buffer->type == VAEncCodedBufferType ? 1 : buffer->bytes.size() / buffer->element_size;
    return VA_STATUS_SUCCESS;
}

VAStatus sync_buffer(VADriverContextP ctx, VABufferID id, std::uint64_t timeout)
{
    auto &state = display(ctx);
    std::unique_lock lock(state.mutex);
    const auto buffer = state.buffers.lookup(id);
    if (!buffer || buffer->type != VAEncCodedBufferType)
        return VA_STATUS_ERROR_INVALID_BUFFER;
    const auto result = state.wait_coded(*buffer, lock, timeout);
    return state.buffers.lookup(id) == buffer ? result : VA_STATUS_ERROR_INVALID_BUFFER;
}

VAStatus map_buffer(VADriverContextP ctx, VABufferID id, void **out)
{
    auto &state = display(ctx);
    std::unique_lock lock(state.mutex);
    const auto buffer = state.buffers.lookup(id);
    if (!buffer)
        return VA_STATUS_ERROR_INVALID_BUFFER;
    if (!out)
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    if (buffer->type == VAEncCodedBufferType) {
        const auto result = state.wait_coded(*buffer, lock, VA_TIMEOUT_INFINITE);
        if (state.buffers.lookup(id) != buffer)
            return VA_STATUS_ERROR_INVALID_BUFFER;
        if (result != VA_STATUS_SUCCESS)
            return result;
    }
    if (buffer->maps || buffer->copying)
        return VA_STATUS_ERROR_SURFACE_BUSY;
    ++buffer->maps;
    if (buffer->type == VAEncCodedBufferType)
        *out = &buffer->segment;
    else
        *out = buffer->snapshot_map ? buffer->snapshot_map->data() : buffer->bytes.data();
    return VA_STATUS_SUCCESS;
}

VAStatus unmap_buffer(VADriverContextP ctx, VABufferID id)
{
    auto &state = display(ctx);
    std::lock_guard lock(state.mutex);
    const auto buffer = state.buffers.lookup(id);
    if (!buffer || !buffer->maps)
        return VA_STATUS_ERROR_INVALID_BUFFER;
    --buffer->maps;
    return VA_STATUS_SUCCESS;
}

VAStatus destroy_buffer(VADriverContextP ctx, VABufferID id)
{
    auto &state = display(ctx);
    std::lock_guard lock(state.mutex);
    const auto buffer = state.buffers.lookup(id);
    // Image buffer IDs are released together with their VAImage.
    if (!buffer || buffer->type == VAImageBufferType)
        return VA_STATUS_ERROR_INVALID_BUFFER;
    if (buffer->maps || buffer->copying)
        return VA_STATUS_ERROR_SURFACE_BUSY;
    state.buffers.remove(id);
    return VA_STATUS_SUCCESS;
}

VAStatus begin_picture(VADriverContextP ctx, VAContextID id, VASurfaceID target)
{
    auto &state = display(ctx);
    std::lock_guard lock(state.mutex);
    const auto picture = state.contexts.lookup(id);
    const auto destination = state.surfaces.lookup(target);
    if (!picture)
        return VA_STATUS_ERROR_INVALID_CONTEXT;
    if (!destination || !(picture->formats & rt_format(destination->format)))
        return VA_STATUS_ERROR_INVALID_SURFACE;
    if (picture->decode && !destination->codec_target())
        return VA_STATUS_ERROR_INVALID_SURFACE;
    if (picture->active || (picture->decode &&
        (destination->layout.width != picture->decode->width ||
         destination->layout.height != picture->decode->height)))
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    if (destination->awaiting_field() && destination->pending_field.lock() != picture->field)
        return VA_STATUS_ERROR_SURFACE_BUSY;
    if (picture->field && picture->field->destination != destination)
        picture->field.reset();
    if (picture->encode) {
        const auto &encoding = *picture->encode;
        if (destination->layout.width > encoding.coded_width ||
            destination->layout.height > encoding.coded_height)
            return VA_STATUS_ERROR_INVALID_PARAMETER;
        if (hevc_profile(picture->profile))
            picture->hevc_encode.emplace();
        else if (picture->profile == VAProfileVP9Profile0)
            picture->vp9_encode.emplace();
        else if (picture->profile == VAProfileJPEGBaseline)
            picture->jpeg_encode.emplace();
        else
            picture->h264_encode.emplace();
    }
    picture->active = true;
    picture->destination = destination;
    picture->destination_id = target;
    if (picture->decode) {
        if (picture->profile == VAProfileJPEGBaseline)
            picture->jpeg.emplace();
        else if (hevc_decode_profile(picture->profile))
            picture->hevc.emplace();
        else if (vp8_profile(picture->profile))
            picture->vp8.emplace();
        else if (mpeg2_profile(picture->profile))
            picture->mpeg2.emplace();
        else if (mpeg4_profile(picture->profile))
            picture->mpeg4.emplace();
        else if (vc1_profile(picture->profile)) {
            const auto profile = picture->profile;
            picture->vc1.emplace(profile == VAProfileVC1Advanced ? Vc1Profile::advanced
                : profile == VAProfileVC1Main ? Vc1Profile::main : Vc1Profile::simple);
        } else if (vp9_profile(picture->profile))
            picture->vp9.emplace();
        else
            picture->h264.emplace(picture->profile);
    }
    return VA_STATUS_SUCCESS;
}

bool full_region(const VARectangle *region, Nv12Layout layout)
{
    return !region || (region->x == 0 && region->y == 0 &&
                       region->width == layout.width && region->height == layout.height);
}

bool valid_region(const VARectangle *region, Nv12Layout layout)
{
    if (!region)
        return true;
    return region->x >= 0 && region->y >= 0 && region->width && region->height &&
           (region->x | region->y | region->width | region->height) % 2 == 0 &&
           static_cast<unsigned>(region->x) + region->width <= layout.width &&
           static_cast<unsigned>(region->y) + region->height <= layout.height;
}

VicRect vic_region(const VARectangle &rect)
{
    const auto x = static_cast<unsigned>(rect.x);
    const auto y = static_cast<unsigned>(rect.y);
    return {x, y, x + rect.width - 1, y + rect.height - 1};
}

VAStatus color_transform(const VAProcPipelineParameterBuffer &params, SurfaceFormat source, SurfaceFormat target,
                         std::optional<VicColor> &result)
{
    const auto &in = params.input_color_properties;
    const auto &out = params.output_color_properties;
    const auto differs = [](unsigned src, unsigned dst, unsigned unspecified) {
        return dst != unspecified && dst != src;
    };
    if (differs(in.chroma_sample_location, out.chroma_sample_location, 0) ||
        differs(in.colour_primaries, out.colour_primaries, 2) ||
        differs(in.transfer_characteristics, out.transfer_characteristics, 2))
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    const bool matrix_change = (params.output_color_standard != VAProcColorStandardNone &&
                                params.output_color_standard != params.surface_color_standard) ||
                               differs(in.matrix_coefficients, out.matrix_coefficients, 2);
    const bool range_change = differs(in.color_range, out.color_range, 0);
    if (!range_change && !matrix_change)
        return VA_STATUS_SUCCESS;
    if (target != SurfaceFormat{Pixel420::nv12} || std::holds_alternative<PixelJpeg>(source))
        return VA_STATUS_ERROR_UNSUPPORTED_RT_FORMAT;
    const auto matrix = [](VAProcColorStandardType standard, unsigned coefficients) -> std::optional<VicMatrix> {
        if (standard == VAProcColorStandardBT601)
            return VicMatrix::bt601;
        if (standard == VAProcColorStandardBT709)
            return VicMatrix::bt709;
        if (standard != VAProcColorStandardExplicit && standard != VAProcColorStandardNone)
            return std::nullopt;
        switch (coefficients) {
        case 1: return VicMatrix::bt709;
        case 5: case 6: return VicMatrix::bt601;
        default: return std::nullopt;
        }
    };
    const auto input_matrix = matrix(params.surface_color_standard, in.matrix_coefficients);
    const auto output_matrix = matrix(params.output_color_standard, out.matrix_coefficients);
    if (matrix_change && (!input_matrix || !output_matrix))
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    const auto valid_range = [](unsigned range) {
        return range == VA_SOURCE_RANGE_FULL || range == VA_SOURCE_RANGE_REDUCED;
    };
    if (!valid_range(in.color_range) || (range_change && !valid_range(out.color_range)))
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    const bool input_limited = in.color_range != VA_SOURCE_RANGE_FULL;
    result = VicColor{input_matrix.value_or(VicMatrix::bt601),
                      matrix_change ? *output_matrix : input_matrix.value_or(VicMatrix::bt601),
                      input_limited, range_change ? out.color_range == VA_SOURCE_RANGE_REDUCED : input_limited};
    return VA_STATUS_SUCCESS;
}

VAStatus render_picture(VADriverContextP ctx, VAContextID id, VABufferID *ids, int count)
{
    auto &state = display(ctx);
    std::lock_guard lock(state.mutex);
    const auto picture = state.contexts.lookup(id);
    if (!picture)
        return VA_STATUS_ERROR_INVALID_CONTEXT;
    if (!picture->active)
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    const auto reject = [&](VAStatus status) {
        picture->field.reset();
        picture->reset();
        return status;
    };
    if (count <= 0 || !ids)
        return reject(VA_STATUS_ERROR_INVALID_PARAMETER);
    if (picture->h264 || picture->hevc || picture->vp8 || picture->vp9 || picture->mpeg2 || picture->mpeg4 || picture->vc1 ||
        picture->jpeg || picture->h264_encode || picture->hevc_encode || picture->vp9_encode ||
        picture->jpeg_encode) {
        const auto append = [&](const Buffer &buffer) {
            if (picture->h264)
                return picture->h264->append(buffer.type, buffer.element_size, buffer.bytes);
            if (picture->hevc)
                return picture->hevc->append(buffer.type, buffer.element_size, buffer.bytes);
            if (picture->vp8)
                return picture->vp8->append(buffer.type, buffer.element_size, buffer.bytes);
            if (picture->mpeg2)
                return picture->mpeg2->append(buffer.type, buffer.element_size, buffer.bytes);
            if (picture->mpeg4)
                return picture->mpeg4->append(buffer.type, buffer.element_size, buffer.bytes);
            if (picture->vc1)
                return picture->vc1->append(buffer.type, buffer.element_size, buffer.bytes);
            if (picture->vp9)
                return picture->vp9->append(buffer.type, buffer.element_size, buffer.bytes);
            if (picture->jpeg)
                return picture->jpeg->append(buffer.type, buffer.element_size, buffer.bytes);
            if (picture->h264_encode)
                return picture->h264_encode->append(buffer.type, buffer.element_size, buffer.bytes,
                                                    picture->packed_headers, picture->encode->rc_mode);
            if (picture->vp9_encode)
                return picture->vp9_encode->append(buffer.type, buffer.element_size, buffer.bytes);
            if (picture->jpeg_encode)
                return picture->jpeg_encode->append(buffer.type, buffer.element_size, buffer.bytes);
            return picture->hevc_encode->append(buffer.type, buffer.element_size, buffer.bytes, picture->packed_headers);
        };
        try {
            for (int index = 0; index < count; ++index) {
                const auto buffer = state.buffers.lookup(ids[index]);
                if (!buffer || buffer->owner.lock() != picture || buffer->maps)
                    return reject(VA_STATUS_ERROR_INVALID_BUFFER);
                auto result = append(*buffer);
                if (result == VA_STATUS_SUCCESS && picture->decode && buffer->type == VAPictureParameterBufferType)
                    result = state.retain_decode_references(*picture);
                if (result != VA_STATUS_SUCCESS)
                    return reject(result);
            }
        } catch (...) {
            picture->field.reset();
            picture->reset();
            throw;
        }
        return VA_STATUS_SUCCESS;
    }
    if (picture->source || count != 1)
        return reject(VA_STATUS_ERROR_INVALID_PARAMETER);
    const auto buffer = state.buffers.lookup(ids[0]);
    if (!buffer || buffer->owner.lock() != picture || buffer->maps)
        return reject(VA_STATUS_ERROR_INVALID_BUFFER);
    VAProcPipelineParameterBuffer params{};
    std::memcpy(&params, buffer->bytes.data(), sizeof(params));
    const auto source = state.surfaces.lookup(params.surface);
    if (!source)
        return reject(VA_STATUS_ERROR_INVALID_SURFACE);
    const bool full_chroma = source->full_chroma();
    const auto target_format = picture->destination->format;
    const bool to_nv12 = target_format == SurfaceFormat{Pixel420::nv12} &&
        (full_chroma || source->format == SurfaceFormat{Pixel420::p010} ||
         source->format == SurfaceFormat{Pixel420::p012});
    const bool to_p012 = target_format == SurfaceFormat{Pixel420::p012} &&
        source->format == SurfaceFormat{Pixel444::p412};
    if ((source->format != target_format || full_chroma) && !to_nv12 && !to_p012)
        return reject(VA_STATUS_ERROR_UNSUPPORTED_RT_FORMAT);
    const auto &target = picture->destination->layout;
    if (!valid_storage_size(source->layout.width, source->layout.height, source->format) ||
        !valid_size(target.width, target.height))
        return reject(VA_STATUS_ERROR_INVALID_PARAMETER);
    // VIC uses the same scaler for the default, fast, and high-quality hints.
    if (source == picture->destination || params.num_filters || params.blend_state ||
        params.num_forward_references || params.num_backward_references ||
        params.num_additional_outputs || params.rotation_state > VA_ROTATION_270 ||
        params.mirror_state > VA_MIRROR_VERTICAL || params.output_hdr_metadata ||
        (params.filter_flags != VA_FILTER_SCALING_DEFAULT &&
         params.filter_flags != VA_FILTER_SCALING_FAST &&
         params.filter_flags != VA_FILTER_SCALING_HQ) ||
        params.input_surface_flag || params.output_surface_flag || params.pipeline_flags ||
        !valid_region(params.surface_region, source->layout) ||
        !valid_region(params.output_region, target))
        return reject(VA_STATUS_ERROR_INVALID_PARAMETER);
    std::optional<VicColor> color;
    const auto color_status = color_transform(params, source->format, picture->destination->format, color);
    if (color_status != VA_STATUS_SUCCESS)
        return reject(color_status);
    std::optional<VicPadding> padding;
    if (!full_region(params.output_region, target)) {
        const auto range = params.output_color_properties.color_range
            ? params.output_color_properties.color_range : params.input_color_properties.color_range;
        if (source->format != SurfaceFormat{Pixel420::nv12} || target_format != SurfaceFormat{Pixel420::nv12} ||
            source->prime_shared() || picture->destination->prime_shared() ||
            params.rotation_state || params.mirror_state || color ||
            params.output_background_color != 0xff000000 ||
            (range && range != VA_SOURCE_RANGE_FULL && range != VA_SOURCE_RANGE_REDUCED))
            return reject(VA_STATUS_ERROR_INVALID_PARAMETER);
        padding = VicPadding{vic_region(*params.output_region), range != VA_SOURCE_RANGE_FULL};
    }
    // Consume only supported fields now. No pointers into client buffers
    // are held by the queued processing job.
    picture->source = source;
    const auto angle = params.rotation_state;
    const bool transpose = angle == VA_ROTATION_90 || angle == VA_ROTATION_270;
    const bool mirror_pre_x = params.mirror_state == (transpose ? VA_MIRROR_VERTICAL : VA_MIRROR_HORIZONTAL);
    const bool mirror_pre_y = params.mirror_state == (transpose ? VA_MIRROR_HORIZONTAL : VA_MIRROR_VERTICAL);
    // VIC flips before transposing. VA mirrors after rotating.
    picture->transform = {(angle == VA_ROTATION_180 || angle == VA_ROTATION_270) != mirror_pre_x,
                          (angle == VA_ROTATION_180 || angle == VA_ROTATION_90) != mirror_pre_y,
                          transpose, color, padding};
    if (params.surface_region)
        picture->source_region = vic_region(*params.surface_region);
    return VA_STATUS_SUCCESS;
}

VAStatus end_picture(VADriverContextP ctx, VAContextID id)
{
    return protect([&] {
        auto &state = display(ctx);
        std::lock_guard lock(state.mutex);
        const auto picture = state.contexts.lookup(id);
        if (!picture)
            return VA_STATUS_ERROR_INVALID_CONTEXT;
        VAStatus result = VA_STATUS_ERROR_INVALID_PARAMETER;
        try {
            if (picture->decode && picture->destination && !picture->destination->codec_target())
                result = VA_STATUS_ERROR_INVALID_SURFACE;
            else if (picture->h264)
                result = state.enqueue_h264(*picture, picture->h264->finish(picture->destination_id,
                                          picture->destination->layout));
            else if (picture->hevc)
                result = state.enqueue_hevc(*picture, picture->hevc->finish(picture->destination_id));
            else if (picture->vp8)
                result = state.enqueue_vp8(*picture, picture->vp8->finish(picture->decode->width,
                                                                          picture->decode->height));
            else if (picture->mpeg2)
                result = state.enqueue_mpeg2(*picture, picture->mpeg2->finish(picture->decode->width,
                                                                             picture->decode->height));
            else if (picture->mpeg4)
                result = state.enqueue_mpeg4(*picture, picture->mpeg4->finish(picture->decode->width,
                                                                             picture->decode->height));
            else if (picture->vc1)
                result = state.enqueue_vc1(*picture, picture->vc1->finish(picture->decode->width,
                                                                         picture->decode->height));
            else if (picture->vp9)
                result = state.enqueue_vp9(*picture, picture->vp9->finish(picture->profile,
                                           picture->decode->width, picture->decode->height));
            else if (picture->h264_encode)
                result = state.enqueue_encode(*picture);
            else if (picture->hevc_encode)
                result = state.enqueue_hevc_encode(*picture);
            else if (picture->vp9_encode)
                result = state.enqueue_vp9_encode(*picture);
            else if (picture->jpeg_encode)
                result = state.enqueue_jpeg_encode(*picture);
            else if (picture->jpeg)
                result = state.enqueue_jpeg_decode(*picture);
            else if (picture->active && picture->source)
                result = state.enqueue(*picture);
        } catch (...) {
            picture->field.reset();
            picture->reset();
            throw;
        }
        if (result != VA_STATUS_SUCCESS)
            picture->field.reset();
        picture->reset();
        return result;
    });
}

VAStatus sync_surface2(VADriverContextP ctx, VASurfaceID id, std::uint64_t timeout)
{
    return protect([&] {
        auto &state = display(ctx);
        std::unique_lock lock(state.mutex);
        const auto surface = state.surfaces.lookup(id);
        return surface ? state.wait(*surface, lock, timeout) : VA_STATUS_ERROR_INVALID_SURFACE;
    });
}

VAStatus sync_surface(VADriverContextP ctx, VASurfaceID id)
{
    return sync_surface2(ctx, id, VA_TIMEOUT_INFINITE);
}

VAStatus surface_status(VADriverContextP ctx, VASurfaceID id, VASurfaceStatus *out)
{
    auto &state = display(ctx);
    std::lock_guard lock(state.mutex);
    const auto surface = state.surfaces.lookup(id);
    if (!surface)
        return VA_STATUS_ERROR_INVALID_SURFACE;
    if (!out)
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    return surface->query_status(*out);
}

VAStatus image_formats(VADriverContextP, VAImageFormat *formats, int *count)
{
    if (!formats || !count)
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    formats[0] = image_format();
    formats[1] = image_format(Pixel420::p010);
    formats[2] = image_format(Pixel444::nv24);
    formats[3] = image_format(Pixel444::p410);
    formats[4] = image_format(PixelJpeg::gray);
    formats[5] = image_format(PixelJpeg::yuv422h);
    formats[6] = image_format(PixelJpeg::yuv422v);
    *count = 7;
    if (p012_exposed) {
        formats[(*count)++] = image_format(Pixel420::p012);
        formats[(*count)++] = image_format(Pixel444::p412);
    }
    return VA_STATUS_SUCCESS;
}

// Prepopulate only whole pages owned by the vector. On older kernels the
// advisory call can fail and value-initialization faults the pages normally.
void resize_image_storage(std::vector<std::byte> &bytes, std::size_t size)
{
#ifdef MADV_POPULATE_WRITE
    if (bytes.capacity() < size) {
        bytes.reserve(size);
        static const long page = sysconf(_SC_PAGESIZE);
        if (page > 0) {
            const auto address = reinterpret_cast<std::uintptr_t>(bytes.data());
            const auto skip = (page - address % page) % page;
            if (size > skip) {
                const auto length = (size - skip) / page * page;
                if (length)
                    madvise(reinterpret_cast<void *>(address + skip), length, MADV_POPULATE_WRITE);
            }
        }
    }
#endif
    bytes.resize(size);
}

VAStatus create_image(VADriverContextP ctx, VAImageFormat *format, int width, int height, VAImage *out)
{
    if (!format || !out)
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    const auto pixels = pixel_format(format->fourcc);
    if (!pixels || !valid_storage_size(width, height, *pixels) ||
        (!p012_exposed && (*pixels == SurfaceFormat{Pixel420::p012} || *pixels == SurfaceFormat{Pixel444::p412})))
        return VA_STATUS_ERROR_INVALID_IMAGE_FORMAT;
    const unsigned pitch = width * sample_bytes(*pixels);
    return protect([&] {
        auto &state = display(ctx);
        std::lock_guard lock(state.mutex);
        auto image = std::make_shared<Image>();
        image->layout.format = image_format(*pixels);
        image->layout.width = width;
        image->layout.height = height;
        if (format->fourcc == VA_FOURCC_Y410 || format->fourcc == VA_FOURCC_Y412) {
            image->layout.num_planes = 1;
            image->layout.pitches[0] = (format->fourcc == VA_FOURCC_Y412 ? 8 : 4) * width;
            image->layout.data_size = image->layout.pitches[0] * height;
        } else if (format->fourcc == VA_FOURCC_Y800) {
            image->layout.num_planes = 1;
            image->layout.pitches[0] = pitch;
            image->layout.data_size = pitch * height;
        } else if (format->fourcc == VA_FOURCC_444P || format->fourcc == VA_FOURCC_422H ||
                   format->fourcc == VA_FOURCC_422V) {
            const auto chroma_pitch = format->fourcc == VA_FOURCC_422H ? pitch / 2 : pitch;
            const auto chroma_height = format->fourcc == VA_FOURCC_422V ? height / 2 : height;
            image->layout.num_planes = 3;
            image->layout.pitches[0] = pitch;
            image->layout.pitches[1] = image->layout.pitches[2] = chroma_pitch;
            image->layout.offsets[1] = pitch * height;
            image->layout.offsets[2] = image->layout.offsets[1] + chroma_pitch * chroma_height;
            image->layout.data_size = image->layout.offsets[2] + chroma_pitch * chroma_height;
        } else {
            image->layout.num_planes = 2;
            image->layout.pitches[0] = pitch;
            image->layout.pitches[1] = pitch;
            image->layout.offsets[1] = pitch * height;
            image->layout.data_size = pitch * height * 3 / 2;
        }
        image->buffer = std::make_shared<Buffer>();
        if (state.image_storage.capacity() == image->layout.data_size)
            image->buffer->bytes.swap(state.image_storage);
        else
            std::vector<std::byte>().swap(state.image_storage);
        resize_image_storage(image->buffer->bytes, image->layout.data_size);
        image->buffer->element_size = image->layout.data_size;
        image->buffer->type = VAImageBufferType;
        image->layout.buf = state.buffers.insert(image->buffer);
        try {
            image->layout.image_id = state.images.insert(image);
        } catch (...) {
            state.buffers.remove(image->layout.buf);
            throw;
        }
        *out = image->layout;
        return VA_STATUS_SUCCESS;
    });
}

VAStatus destroy_image(VADriverContextP ctx, VAImageID id)
{
    auto &state = display(ctx);
    std::lock_guard lock(state.mutex);
    const auto image = state.images.lookup(id);
    if (!image)
        return VA_STATUS_ERROR_INVALID_IMAGE;
    if (image->buffer->maps || image->buffer->copying)
        return VA_STATUS_ERROR_SURFACE_BUSY;
    state.release_snapshot(*image->buffer, false);
    state.images.remove(id);
    state.buffers.remove(image->layout.buf);
    // Clear before reuse so resize value-initializes every byte of the new image.
    image->buffer->bytes.clear();
    state.image_storage = std::move(image->buffer->bytes);
    return VA_STATUS_SUCCESS;
}

VAStatus transfer_image(VADriverContextP ctx, VASurfaceID sid, VAImageID iid, unsigned width,
                        unsigned height, bool upload)
{
    return protect([&] {
        auto &state = display(ctx);
        std::unique_lock lock(state.mutex);
        const auto surface = state.surfaces.lookup(sid);
        const auto image = state.images.lookup(iid);
        if (!surface)
            return VA_STATUS_ERROR_INVALID_SURFACE;
        if (!image)
            return VA_STATUS_ERROR_INVALID_IMAGE;
        if (surface->layout.width != width || surface->layout.height != height ||
            image->layout.width != width || image->layout.height != height ||
            image->layout.format.fourcc != fourcc(surface->format))
            return VA_STATUS_ERROR_INVALID_PARAMETER;
        if (upload && std::holds_alternative<PixelJpeg>(surface->format))
            return VA_STATUS_ERROR_UNIMPLEMENTED;
        const auto result = state.wait(*surface, lock, VA_TIMEOUT_INFINITE);
        if (result != VA_STATUS_SUCCESS && (!upload || surface->awaiting_field()))
            return result;
        if (image->buffer->maps || image->buffer->copying)
            return VA_STATUS_ERROR_SURFACE_BUSY;
        surface->cpu_busy = true;
        image->buffer->copying = true;
        const auto old_id = surface->scheduled;
        const auto old_owner = surface->scheduled_owner;
        const auto old_stream = surface->scheduled_vp9;
        auto upload_epoch = surface->write_epoch;
        if (upload) {
            surface->hevc_edges_ready = false;
            upload_epoch = ++surface->write_epoch;
            surface->scheduled = 0;
            surface->scheduled_owner.reset();
            surface->scheduled_vp9.reset();
        }
        lock.unlock();

        std::shared_ptr<GemBuffer> linear;
        bool edges_ready = false;
        try {
            state.release_snapshot(*image->buffer, true);
            const auto row_bytes = width * sample_bytes(surface->format);
            if (!upload && (std::holds_alternative<PixelJpeg>(surface->format) ||
                            (surface->tiled && surface->tiled->jpeg))) {
                state.download_jpeg(*surface, *image);
            } else if (surface->full_chroma()) {
                linear = state.transfer_444(*surface, *image, upload);
            } else if (upload) {
                linear = surface->backing;
                if ((linear && linear->poisoned()) || (surface->split && surface->split->chroma->poisoned())) {
                    if (surface->prime_shared())
                        throw std::runtime_error("DMA-BUF upload target has unresolved work");
                    linear.reset();
                }
                if (surface->native_layout) {
                    auto staging = state.allocate(surface->layout);
                    state.transfer_linear_image({surface->layout, staging}, *image->buffer, row_bytes, true);
                    linear = state.store_native(*surface, staging);
                } else if (const auto coded = surface->private_hevc_encode_layout()) {
                    if (!linear || linear->size() < coded->size())
                        linear = state.allocate(*coded, GemBuffer::Usage::cpu_read);
                    auto output = linear->map_cpu(GemBuffer::CpuAccess::write);
                    // The input image is tightly packed. Copy straight to the
                    // coded layout and repeat edge samples before unmapping.
                    const auto &bytes = image->buffer->bytes;
                    copy_hevc_420_upload(bytes.data(), row_bytes, width, height, output.data(), *coded,
                                         surface->format == SurfaceFormat{Pixel420::p010});
                    output.finish();
                    edges_ready = true;
                } else {
                    if (!linear) {
                        if (surface->prime_shared())
                            throw std::runtime_error("DMA-BUF upload target has no backing");
                        const auto usage = surface->format == SurfaceFormat{Pixel420::p010} && height % 32
                            ? GemBuffer::Usage::cpu_read : GemBuffer::Usage::general;
                        linear = state.allocate(surface->layout, usage);
                    }
                    state.transfer_linear_image(surface->linear_view(linear), *image->buffer, row_bytes, true);
                }
            } else {
                state.download_image(*surface, *image->buffer, row_bytes);
            }
        } catch (...) {
            lock.lock();
            if (upload && surface->write_epoch == upload_epoch) {
                surface->scheduled = old_id;
                surface->scheduled_owner = old_owner;
                surface->scheduled_vp9 = old_stream;
                --surface->write_epoch;
            }
            surface->cpu_busy = false;
            image->buffer->copying = false;
            state.completed_cpu_access();
            throw;
        }
        lock.lock();
        if (upload) {
            surface->padded_444_upload = surface->can_pad_444_upload();
            surface->backing = std::move(linear);
            surface->hevc_edges_ready = edges_ready;
            surface->tiled.reset();
            surface->resident = 0;
            surface->failure = VA_STATUS_SUCCESS;
            surface->field_incomplete = false;
        }
        surface->cpu_busy = false;
        image->buffer->copying = false;
        state.completed_cpu_access();
        return VA_STATUS_SUCCESS;
    });
}

VAStatus get_image(VADriverContextP ctx, VASurfaceID surface, int x, int y,
                   unsigned w, unsigned h, VAImageID image)
{
    if (x || y)
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    return transfer_image(ctx, surface, image, w, h, false);
}

VAStatus put_image(VADriverContextP ctx, VASurfaceID surface, VAImageID image, int sx, int sy,
                   unsigned sw, unsigned sh, int dx, int dy, unsigned dw, unsigned dh)
{
    if (sx || sy || dx || dy || sw != dw || sh != dh)
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    return transfer_image(ctx, surface, image, dw, dh, true);
}

VAStatus filters(VADriverContextP ctx, VAContextID id, VAProcFilterType *, unsigned *count)
{
    const auto picture = display(ctx).contexts.lookup(id);
    if (!picture || picture->profile != VAProfileNone)
        return VA_STATUS_ERROR_INVALID_CONTEXT;
    if (!count)
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    *count = 0;
    return VA_STATUS_SUCCESS;
}

VAStatus pipeline_caps(VADriverContextP ctx, VAContextID id, VABufferID *, unsigned count,
                       VAProcPipelineCaps *out)
{
    const auto picture = display(ctx).contexts.lookup(id);
    if (!picture || picture->profile != VAProfileNone)
        return VA_STATUS_ERROR_INVALID_CONTEXT;
    if (count)
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    if (!out)
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    // FFmpeg supplies an uninitialized output struct. Use driver-owned
    // arrays and expose pixel formats through vaQuerySurfaceAttributes.
    static VAProcColorStandardType standards[] = {
        VAProcColorStandardExplicit, VAProcColorStandardBT601, VAProcColorStandardBT709,
    };
    *out = {};
    out->input_color_standards = out->output_color_standards = standards;
    out->num_input_color_standards = out->num_output_color_standards = std::size(standards);
    out->min_input_width = out->min_input_height = out->min_output_width = out->min_output_height = 16;
    out->max_input_width = NvdecHevc::max_width;
    out->max_input_height = NvdecHevc::max_coded_height;
    out->max_output_width = out->max_output_height = max_extent;
    out->rotation_flags = (1U << VA_ROTATION_NONE) | (1U << VA_ROTATION_90) |
                          (1U << VA_ROTATION_180) | (1U << VA_ROTATION_270);
    out->mirror_flags = VA_MIRROR_HORIZONTAL | VA_MIRROR_VERTICAL;
    return VA_STATUS_SUCCESS;
}

}  // namespace
}  // namespace tegra::va

#ifdef TEGRA_EXPERIMENTAL_MV_HEVC
extern "C" __attribute__((visibility("default")))
VAStatus vaTegraSubmitHevcMultiviewV1(VADisplay dpy, VAContextID id,
                                     const VATegraHEVCMultiviewPairV1 *pair)
{
    using namespace tegra::va;
    return protect([&] {
        const auto va = static_cast<VADisplayContextP>(dpy);
        if (!va || va->vadpy_magic != VA_DISPLAY_MAGIC || !va->pDriverContext ||
            !va->pDriverContext->vtable ||
            va->pDriverContext->vtable->vaBeginPicture != Guard<begin_picture>::call)
            return VA_STATUS_ERROR_INVALID_DISPLAY;
        const Call active(va->pDriverContext);
        if (!active)
            return VA_STATUS_ERROR_INVALID_DISPLAY;

        constexpr unsigned supported_flags = VA_TEGRA_HEVC_MV_DEFAULT_REFS |
            VA_TEGRA_HEVC_MV_ONE_ACTIVE_REF | VA_TEGRA_HEVC_MV_POC_LSB_ABSENT;
        if (!pair || pair->flags & ~supported_flags ||
            !pair->enhancement_layer_id || pair->enhancement_layer_id > 63 || pair->enhancement_pps_id > 63)
            return VA_STATUS_ERROR_INVALID_PARAMETER;

        auto &state = display(va->pDriverContext);
        std::lock_guard lock(state.mutex);
        const auto context = state.contexts.lookup(id);
        if (!context || !context->decode || context->active || context->profile != VAProfileHEVCMain10)
            return VA_STATUS_ERROR_INVALID_CONTEXT;

        HevcMultiviewData data{};
        std::array<VASurfaceID, 2> targets;
        std::array<std::vector<VASurfaceID>, 2> references;
        for (unsigned eye = 0; eye < 2; ++eye) {
            const auto &input = pair->eyes[eye];
            const auto &p = input.picture;
            const auto &f = p.pic_fields.bits;
            const auto &h = p.slice_parsing_fields.bits;
            if (!input.annex_b || input.annex_b_size < 8 || input.annex_b_size > tegra::hevc_max_access_unit_bytes ||
                p.bit_depth_luma_minus8 != 2 || p.bit_depth_chroma_minus8 != 2 || f.chroma_format_idc != 1 ||
                bool(f.scaling_list_enabled_flag) != bool(input.scaling_lists) ||
                p.CurrPic.flags || f.separate_colour_plane_flag || f.constrained_intra_pred_flag ||
                f.transquant_bypass_enabled_flag || f.tiles_enabled_flag ||
                h.dependent_slice_segments_enabled_flag || h.slice_segment_header_extension_present_flag ||
                h.long_term_ref_pics_present_flag || p.num_short_term_ref_pic_sets)
                return VA_STATUS_ERROR_INVALID_PARAMETER;
            targets[eye] = p.CurrPic.picture_id;
            for (const auto &reference : p.ReferenceFrames) {
                if (reference.picture_id == VA_INVALID_SURFACE || reference.flags & VA_PICTURE_HEVC_INVALID)
                    continue;
                if (reference.flags & (VA_PICTURE_HEVC_FIELD_PIC | VA_PICTURE_HEVC_BOTTOM_FIELD |
                                       VA_PICTURE_HEVC_LONG_TERM_REFERENCE))
                    return VA_STATUS_ERROR_INVALID_PARAMETER;
                references[eye].push_back(reference.picture_id);
            }
            auto &picture = data.pictures[eye];
            const unsigned kind = (input.annex_b[4] >> 1) & 63;
            picture.idr = kind == 19 || kind == 20;
            picture.cra = kind == 21;
            if (bool(h.IdrPicFlag) != picture.idr || bool(h.RapPicFlag) != (picture.idr || picture.cra) ||
                (!eye && h.output_flag_present_flag))
                return VA_STATUS_ERROR_INVALID_PARAMETER;
            picture.reference = picture.idr || picture.cra || (kind & 1);
            picture.poc = p.CurrPic.pic_order_cnt;
            data.sequences[eye] = hevc_sequence(p, input.scaling_lists);
            if (p.st_rps_bits)
                data.sequences[eye].rps.inline_bits = p.st_rps_bits;
            const auto *bytes = reinterpret_cast<const std::byte *>(input.annex_b);
            data.streams[eye].assign(bytes, bytes + input.annex_b_size);
        }
        data.enhancement = {
            pair->enhancement_layer_id, pair->enhancement_pps_id,
            bool(pair->flags & VA_TEGRA_HEVC_MV_DEFAULT_REFS),
            bool(pair->flags & VA_TEGRA_HEVC_MV_POC_LSB_ABSENT),
            bool(pair->eyes[1].picture.slice_parsing_fields.bits.output_flag_present_flag)
        };
        data.max_one_active_ref_layer = pair->flags & VA_TEGRA_HEVC_MV_ONE_ACTIVE_REF;
        return state.enqueue_hevc_multiview(context->decode, targets, references, std::move(data));
    });
}
#endif

#define TEGRA_VA_INIT_SYMBOL_IMPL(major, minor) __vaDriverInit_##major##_##minor
#define TEGRA_VA_INIT_SYMBOL(major, minor) TEGRA_VA_INIT_SYMBOL_IMPL(major, minor)

extern "C" __attribute__((visibility("default")))
VAStatus TEGRA_VA_INIT_SYMBOL(VA_MAJOR_VERSION, VA_MINOR_VERSION)(VADriverContextP ctx)
{
    using namespace tegra::va;
    return protect([&] {
        const auto *drm = static_cast<const drm_state *>(ctx->drm_state);
        if (!drm || !ctx->vtable || !ctx->vtable_vpp)
            return VA_STATUS_ERROR_INVALID_DISPLAY;
        auto state = std::make_unique<Display>(drm->fd);
        ctx->version_major = VA_MAJOR_VERSION;
        ctx->version_minor = VA_MINOR_VERSION;
        ctx->max_profiles = 12 + h264_profiles.size() + (vp8_exposed ? 1 : 0) + (vp9_exposed ? 1 : 0) + (mpeg2_exposed ? 1 : 0) + (mpeg4_exposed ? 2 : 0) + (p012_exposed ? 2 : 0);
        ctx->max_entrypoints = 2;
        ctx->max_attributes = config_types.size();
        ctx->max_image_formats = 7 + (p012_exposed ? 2 : 0);
        ctx->max_subpic_formats = 1;
        ctx->max_display_attributes = 1;
        ctx->str_vendor = "Tegra194 Direct VIC/NVDEC/NVENC";
        auto &table = *ctx->vtable;
        table.vaTerminate = terminate;
        table.vaQueryConfigProfiles = Guard<profiles>::call;
        table.vaQueryConfigEntrypoints = Guard<entrypoints>::call;
        table.vaGetConfigAttributes = Guard<config_attributes>::call;
        table.vaCreateConfig = Guard<create_config>::call;
        table.vaDestroyConfig = Guard<destroy_config>::call;
        table.vaQueryConfigAttributes = Guard<query_config>::call;
        table.vaQueryProcessingRate = Guard<query_processing_rate>::call;
        table.vaCreateSurfaces = Guard<create_legacy_surfaces>::call;
        table.vaCreateSurfaces2 = Guard<create_surfaces>::call;
        table.vaQuerySurfaceAttributes = Guard<query_surfaces>::call;
        table.vaDestroySurfaces = Guard<destroy_surfaces>::call;
        table.vaCreateContext = Guard<create_context>::call;
        table.vaDestroyContext = Guard<destroy_context>::call;
        table.vaCreateBuffer = Guard<create_buffer>::call;
        table.vaBufferSetNumElements = unsupported;
        table.vaBufferInfo = Guard<buffer_info>::call;
        table.vaSyncBuffer = Guard<sync_buffer>::call;
        table.vaMapBuffer = Guard<map_buffer>::call;
        table.vaUnmapBuffer = Guard<unmap_buffer>::call;
        table.vaDestroyBuffer = Guard<destroy_buffer>::call;
        table.vaBeginPicture = Guard<begin_picture>::call;
        table.vaRenderPicture = Guard<render_picture>::call;
        table.vaEndPicture = Guard<end_picture>::call;
        table.vaSyncSurface = Guard<sync_surface>::call;
        table.vaSyncSurface2 = Guard<sync_surface2>::call;
        table.vaExportSurfaceHandle = Guard<export_surface>::call;
        table.vaQuerySurfaceStatus = Guard<surface_status>::call;
        table.vaQuerySurfaceError = unsupported;
        table.vaPutSurface = unsupported;
        table.vaQueryImageFormats = Guard<image_formats>::call;
        table.vaCreateImage = Guard<create_image>::call;
        table.vaDeriveImage = unsupported;
        table.vaDestroyImage = Guard<destroy_image>::call;
        table.vaGetImage = Guard<get_image>::call;
        table.vaPutImage = Guard<put_image>::call;
        table.vaSetImagePalette = unsupported;
        table.vaQuerySubpictureFormats = unsupported;
        table.vaCreateSubpicture = unsupported;
        table.vaDestroySubpicture = unsupported;
        table.vaSetSubpictureImage = unsupported;
        table.vaSetSubpictureChromakey = unsupported;
        table.vaSetSubpictureGlobalAlpha = unsupported;
        table.vaAssociateSubpicture = unsupported;
        table.vaDeassociateSubpicture = unsupported;
        table.vaQueryDisplayAttributes = unsupported;
        table.vaGetDisplayAttributes = unsupported;
        table.vaSetDisplayAttributes = unsupported;
        table.vaLockSurface = unsupported;
        table.vaUnlockSurface = unsupported;
        ctx->vtable_vpp->version = VA_DRIVER_VTABLE_VPP_VERSION;
        ctx->vtable_vpp->vaQueryVideoProcFilters = Guard<filters>::call;
        ctx->vtable_vpp->vaQueryVideoProcFilterCaps = unsupported;
        ctx->vtable_vpp->vaQueryVideoProcPipelineCaps = Guard<pipeline_caps>::call;
        {
            std::lock_guard lock(admission);
            ctx->pDriverData = state.release();
        }
        return VA_STATUS_SUCCESS;
    });
}
