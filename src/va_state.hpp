#pragma once

#include "objects.hpp"
#include "va_h264.hpp"
#include "va_h264_encode.hpp"
#include "va_hevc.hpp"
#include "va_hevc_encode.hpp"
#include "va_mpeg2.hpp"
#include "va_mpeg4.hpp"
#include "va_vc1.hpp"
#include "va_vp8.hpp"
#include "va_vp9.hpp"
#include "va_vp9_encode.hpp"
#include "va_jpeg_encode.hpp"
#include "va_jpeg_decode.hpp"

#include <va/va_backend.h>

#include <condition_variable>
#include <deque>
#include <thread>
#include <variant>
#include <vector>

namespace tegra::va {

struct DecodeSession;
struct PendingField;

struct Vp9DecodeStream {
    // The metadata mutex protects attachment, and the display worker owns
    // the decoder and error state.
    std::weak_ptr<DecodeSession> context;
    std::unique_ptr<NvdecVp9> decoder;
    bool failed = false;
};

enum class PixelJpeg { gray, yuv422h, yuv422v };
using SurfaceFormat = std::variant<Pixel420, Pixel444, PixelJpeg>;

struct TiledSurface {
    std::shared_ptr<GemBuffer> pixels;
    BlockLinear420 layout;
    std::shared_ptr<const NvencHevcSurface> hevc_reconstruction{};
    std::shared_ptr<const Vp9Decoded> vp9{};
    std::shared_ptr<const Vp8Decoded> vp8{};
    std::shared_ptr<const Mpeg2Decoded> mpeg2{};
    std::optional<BlockLinear444> video_444{};
    std::shared_ptr<GemBuffer> vp9_encode_chroma{};
    std::shared_ptr<const NvjpgDecoded> jpeg{};
    bool h264_field_pair = false;
    bool h264_progressive = false;
    bool h264_prepared = false;
    std::optional<unsigned> h264_view{};

    bool poisoned() const
    {
        if (jpeg)
            return jpeg->y->poisoned() || (jpeg->u && (jpeg->u->poisoned() || jpeg->v->poisoned()));
        if (vp9)
            return vp9->poisoned();
        if (vp8)
            return vp8->poisoned();
        if (mpeg2)
            return mpeg2->poisoned();
        return hevc_reconstruction ? hevc_reconstruction->poisoned() :
            pixels->poisoned() || (vp9_encode_chroma && vp9_encode_chroma->poisoned());
    }
};

struct Surface {
    Nv12Layout layout;
    SurfaceFormat format = Pixel420::nv12;
    NvencHevcFormat hevc_format() const
    {
        if (const auto *full = std::get_if<Pixel444>(&format))
            return *full;
        return std::get<Pixel420>(format);
    }

    bool full_chroma() const { return std::holds_alternative<Pixel444>(format); }
    bool padded_444_upload = false;
    bool can_pad_444_upload() const
    {
        return (format == SurfaceFormat{Pixel444::nv24} || format == SurfaceFormat{Pixel444::p410}) &&
            NvencHevc::valid_extent(layout.width, layout.height);
    }
    Linear444 linear_444(bool prepare_upload = false) const
    {
        if (padded_444_upload || (prepare_upload && can_pad_444_upload())) {
            const auto pixels = std::get<Pixel444>(format);
            return {layout.width, layout.height, layout.stride,
                    (2 * layout.width * sample_bytes(pixels) + 255U) & ~255U, pixels,
                    (layout.height + 31U) & ~31U};
        }
        return {layout.width, layout.height, layout.stride, 2 * layout.stride, std::get<Pixel444>(format)};
    }
    std::shared_ptr<GemBuffer> backing;
    struct SplitPlanes {
        Nv12Layout layout;
        unsigned chroma_pitch;
        std::shared_ptr<GemBuffer> chroma;
    };
    std::optional<SplitPlanes> split;
    // Provenance is independent of later PRIME export policy.
    bool imported_linear = false;
    bool encoder_vpp_output = false;
    // Only the display worker records or consults observed AVC use.
    bool used_by_avc_encoder = false;
    bool prefer_tiled_vpp_output() const { return encoder_vpp_output || used_by_avc_encoder; }
    // True only after a private CPU upload initialized the full coded extent.
    bool hevc_edges_ready = false;
    struct PackedPlane {
        unsigned pitch, offset;
    };
    std::optional<PackedPlane> imported_y412;
    // Imported block-linear storage keeps its own geometry alongside the
    // pitch-linear staging layout used by codec and image entry points.
    std::optional<BlockLinear420> native_layout;
    Linear420View linear_view(const std::shared_ptr<GemBuffer> &luma) const
    {
        return split ? Linear420View{split->layout, luma, split->chroma, split->chroma_pitch}
                     : Linear420View{layout, luma};
    }
    enum class Sharing { private_surface, exported_linear, imported, exported_projection, native_allocation };
    Sharing sharing = Sharing::private_surface;
    bool prime_shared() const { return sharing != Sharing::private_surface; }
    std::optional<Nv12Layout> private_hevc_encode_layout() const
    {
        const auto *pixels = std::get_if<Pixel420>(&format);
        if (prime_shared() || native_layout || split || !pixels || *pixels == Pixel420::p012 ||
            (layout.height % 32 == 0 && (*pixels == Pixel420::p010 || layout.width % 32 == 0)) ||
            !NvencHevc::valid_extent(layout.width, layout.height))
            return {};
        const auto coded = NvencHevc::source_layout_420(layout.width, layout.height, *pixels);
        if (layout.luma_offset || layout.stride != coded.stride || layout.uv_offset() != coded.uv_offset())
            return {};
        return coded;
    }
    bool codec_target() const { return sharing != Sharing::exported_linear; }
    std::optional<TiledSurface> tiled;
    H264Slots::PictureId scheduled = 0, resident = 0;
    std::weak_ptr<DecodeSession> scheduled_owner;
    std::shared_ptr<Vp9DecodeStream> scheduled_vp9;
    std::uint64_t write_epoch = 0;
    unsigned pending = 0;
    bool cpu_busy = false;
    bool field_incomplete = false;
    std::weak_ptr<PendingField> pending_field;
    bool awaiting_field() const { return !pending_field.expired(); }
    VAStatus failure = VA_STATUS_SUCCESS;

    bool poisoned() const
    {
        return (backing && backing->poisoned()) || (split && split->chroma->poisoned()) ||
               (tiled && tiled->poisoned());
    }

    // Query while the display metadata mutex is held.
    VAStatus backing_status() const
    {
        if (failure != VA_STATUS_SUCCESS)
            return failure;
        return poisoned() ? VA_STATUS_ERROR_OPERATION_FAILED : VA_STATUS_SUCCESS;
    }

    VAStatus completed_status() const
    {
        if (field_incomplete)
            return awaiting_field() ? VA_STATUS_ERROR_SURFACE_BUSY : VA_STATUS_ERROR_DECODING_ERROR;
        return backing_status();
    }

    VAStatus query_status(VASurfaceStatus &status) const
    {
        if (pending || cpu_busy || awaiting_field()) {
            status = VASurfaceRendering;
            return VA_STATUS_SUCCESS;
        }
        status = VASurfaceReady;
        return completed_status();
    }
};

struct Config {
    VAProfile profile;
    VAEntrypoint entrypoint;
    unsigned formats;
    unsigned packed_headers;
    unsigned rate_control;
};

struct DecodeSession {
    DecodeSession(unsigned width, unsigned height) : width(width), height(height) {}
    const unsigned width, height;
    const std::shared_ptr<CodecPlacement> placement = std::make_shared<CodecPlacement>();
    std::shared_ptr<Vp9DecodeStream> vp9;
    // Access restricted to the display worker.
    std::unique_ptr<NvdecH264> decoder;
    std::unique_ptr<NvdecHevc> hevc;
    std::unique_ptr<NvdecVp8> vp8;
    std::unique_ptr<NvdecMpeg2> mpeg2;
    std::optional<JpegDecodeTables> jpeg_tables;
    enum class HevcMode { unused, single_layer, multiview };
    HevcMode hevc_mode = HevcMode::unused; // Protected by Display::mutex.
    unsigned max_references = 0;
    bool h264_frame_mbs_only = true;
    bool failed = false;
};

struct EncodeSession {
    EncodeSession(unsigned width, unsigned height, unsigned rc = VA_RC_CQP)
        : coded_width(width), coded_height(height), rc_mode(rc) {}
    const unsigned coded_width, coded_height, rc_mode;

    // These fields are used only by the display worker.
    const std::shared_ptr<CodecPlacement> placement = std::make_shared<CodecPlacement>();
    std::unique_ptr<NvencH264> encoder;
    std::unique_ptr<NvencHevc> hevc_encoder;
    std::unique_ptr<NvencVp9> vp9_encoder;
    std::unique_ptr<Vp9RateControl> vp9_rate_control;
    std::weak_ptr<GemBuffer> vp9_encode_reference;
    std::shared_ptr<GemBuffer> encode_upload;
    unsigned hevc_level = 0, hevc_intra_period = 0;
    NvencHevcCoding hevc_coding = NvencHevcCoding::cu8;
    std::weak_ptr<const NvencHevcSurface> hevc_reference, hevc_past_reference;
    bool needs_idr = false;
    unsigned encoder_width = 0, encoder_height = 0;
    std::weak_ptr<Surface> scheduled_reference;
    std::uint64_t reference_epoch = 0;
    unsigned frame_num = 0;
    std::weak_ptr<Surface> scheduled_past_anchor;
    std::uint64_t past_anchor_epoch = 0;
    unsigned anchor_poc = 0, past_anchor_poc = 0, last_b_poc = 0;
};

struct HevcMultiviewData {
    std::array<HevcSequence, 2> sequences;
    std::array<HevcPicture, 2> pictures;
    std::array<std::vector<std::byte>, 2> streams;
    HevcLayerSyntax enhancement;
    bool max_one_active_ref_layer;
};

struct DecodeReference {
    std::shared_ptr<Surface> surface;
    H264Slots::PictureId identity;
    VASurfaceID surface_id = VA_INVALID_SURFACE;
};

struct PendingField {
    std::variant<H264DecodeData, Mpeg2DecodeData, Vc1DecodeData> data;
    std::shared_ptr<Surface> destination;
    std::vector<DecodeReference> references;
};

struct Picture {
    VAProfile profile = VAProfileNone;
    unsigned formats = 0;
    unsigned packed_headers = 0;
    bool active = false;
    std::shared_ptr<Surface> destination;
    std::shared_ptr<Surface> source;
    std::optional<VicRect> source_region;
    VicTransform transform;
    VASurfaceID destination_id = VA_INVALID_SURFACE;
    std::shared_ptr<DecodeSession> decode;
    std::optional<H264Input> h264;
    std::optional<HevcInput> hevc;
    std::optional<Vp9Input> vp9;
    std::optional<JpegDecodeInput> jpeg;
    std::optional<Vp8Input> vp8;
    std::optional<Mpeg2Input> mpeg2;
    // Copied parameters survive vaEndPicture and destruction of the first field's VA buffers.
    std::shared_ptr<PendingField> field;
    std::optional<Mpeg4Input> mpeg4;
    std::optional<Vc1Input> vc1;
    std::shared_ptr<EncodeSession> encode;
    std::optional<H264EncodeInput> h264_encode;
    std::optional<HevcEncodeInput> hevc_encode;
    std::optional<Vp9EncodeInput> vp9_encode;
    std::optional<JpegEncodeInput> jpeg_encode;
    std::optional<VAEncSequenceParameterBufferVP9> vp9_encode_sequence;
    std::optional<VAEncSequenceParameterBufferHEVC> hevc_encode_sequence;
    NvencHevcCoding hevc_encode_coding = NvencHevcCoding::cu8;
    std::shared_ptr<const HevcCqpClientHeaders> hevc_client_headers;
    std::optional<VAEncSequenceParameterBufferH264> encode_sequence;
    H264PackedHeaders encode_headers;
    std::vector<std::byte> encode_header_bytes;
    std::optional<std::uint32_t> encode_frame_rate;
    std::optional<VAEncMiscParameterRateControl> encode_rate;
    std::optional<VAEncMiscParameterHRD> encode_hrd;
    std::vector<DecodeReference> retained;

    void reset()
    {
        active = false;
        destination.reset();
        destination_id = VA_INVALID_SURFACE;
        source.reset();
        source_region.reset();
        transform = {};
        h264.reset();
        hevc.reset();
        vp9.reset();
        jpeg.reset();
        vp8.reset();
        mpeg2.reset();
        mpeg4.reset();
        vc1.reset();
        h264_encode.reset();
        hevc_encode.reset();
        vp9_encode.reset();
        jpeg_encode.reset();
        retained.clear();
    }
};

struct Buffer {
    std::vector<std::byte> bytes;
    // A completed, tightly packed VAImage snapshot has its own DMA backing.
    std::shared_ptr<GemBuffer> snapshot;
    std::optional<GemBuffer::CpuMap> snapshot_map;
    std::weak_ptr<Picture> owner;
    unsigned maps = 0;
    bool copying = false;
    unsigned element_size = 0;
    VABufferType type = VABufferTypeMax;
    bool queued = false;
    unsigned coded_waiters = 0;
    VAStatus coded_result = VA_STATUS_ERROR_INVALID_BUFFER;
    VACodedBufferSegment segment{};
};

struct Image {
    VAImage layout{};
    std::shared_ptr<Buffer> buffer;
};

class Display {
public:
    explicit Display(int fd);
    explicit Display(std::shared_ptr<DrmDevice> device);
    ~Display();

    // Queue admission and VA object metadata are serialized by this mutex.
    // The worker releases it before issuing commands or waiting on hardware.
    std::mutex mutex;
    ObjectRegistry<Config, ObjectKind::config> configs;
    ObjectRegistry<Picture, ObjectKind::context> contexts;
    ObjectRegistry<Surface, ObjectKind::surface> surfaces;
    ObjectRegistry<Buffer, ObjectKind::buffer> buffers;
    ObjectRegistry<Image, ObjectKind::image> images;
    // FFmpeg creates and destroys a VAImage per transfer. Reuse at most
    // one allocation on this display, under mutex, across equal sizes.
    std::vector<std::byte> image_storage;

    std::shared_ptr<DrmDevice> device;
    const bool h264_available;
    const bool encode_available;
    const bool jpeg_available;
    // These two fields are protected by the libva callback admission lock.
    unsigned calls = 0;
    bool closing = false;

    VAStatus enqueue(Picture &picture);
    VAStatus enqueue_encode(Picture &picture);
    VAStatus enqueue_hevc_encode(Picture &picture);
    VAStatus enqueue_vp9_encode(Picture &picture);
    VAStatus enqueue_jpeg_encode(Picture &picture);
    VAStatus enqueue_jpeg_decode(Picture &picture);
    VAStatus wait_coded(Buffer &buffer, std::unique_lock<std::mutex> &lock, std::uint64_t timeout_ns);
    VAStatus retain_decode_references(Picture &picture);
    VAStatus enqueue_h264(Picture &picture, H264DecodeData data);
    VAStatus enqueue_hevc(Picture &picture, HevcDecodeData data);
    VAStatus enqueue_hevc_multiview(std::shared_ptr<DecodeSession> session,
                                   const std::array<VASurfaceID, 2> &destinations,
                                   const std::array<std::vector<VASurfaceID>, 2> &references,
                                   HevcMultiviewData data);
    VAStatus enqueue_vp9(Picture &picture, Vp9DecodeData data);
    VAStatus enqueue_vp8(Picture &picture, Vp8DecodeData data);
    VAStatus enqueue_mpeg2(Picture &picture, Mpeg2DecodeData data);
    VAStatus enqueue_mpeg4(Picture &picture, Mpeg4DecodeData data);
    VAStatus enqueue_vc1(Picture &picture, Vc1DecodeData data);
    std::shared_ptr<GemBuffer> transfer_444(const Surface &surface, Image &image, bool upload);
    void download_jpeg(const Surface &surface, Image &image);
    void release_snapshot(Buffer &image, bool preserve);
    void download_image(const Surface &surface, Buffer &image, unsigned row_bytes);
    std::shared_ptr<GemBuffer> allocate_native(const BlockLinear420 &layout);
    std::shared_ptr<GemBuffer> store_native(const Surface &surface, const std::shared_ptr<GemBuffer> &linear);
    static void transfer_linear_image(const Linear420View &view, Buffer &image,
                                      unsigned row_bytes, bool upload);
    std::shared_ptr<GemBuffer> allocate(Nv12Layout layout, GemBuffer::Usage usage = GemBuffer::Usage::general);
    std::shared_ptr<GemBuffer> make_prime_projection(const Surface &surface);
    std::shared_ptr<GemBuffer> make_y412_projection(const Surface &surface);
    void completed_cpu_access() { ready_.notify_all(); }
    VAStatus wait(Surface &surface, std::unique_lock<std::mutex> &lock, std::uint64_t timeout_ns);

private:
    struct Decode {
        std::shared_ptr<DecodeSession> session;
        std::variant<H264DecodeData, HevcDecodeData, Vp9DecodeData, Vp8DecodeData, Mpeg2DecodeData, Mpeg4DecodeData, Vc1DecodeData, JpegDecodeData,
                     HevcMultiviewData> data;
        std::vector<DecodeReference> refs;
        std::shared_ptr<Vp9DecodeStream> vp9{};
        H264Slots::PictureId id() const
        {
            if (std::holds_alternative<JpegDecodeData>(data))
                return 0;
            if (const auto *vp9 = std::get_if<Vp9DecodeData>(&data))
                return vp9->id;
            if (const auto *vp8 = std::get_if<Vp8DecodeData>(&data))
                return vp8->id;
            if (const auto *mpeg2 = std::get_if<Mpeg2DecodeData>(&data))
                return mpeg2->id;
            if (const auto *mpeg4 = std::get_if<Mpeg4DecodeData>(&data))
                return mpeg4->id;
            if (const auto *vc1 = std::get_if<Vc1DecodeData>(&data))
                return vc1->id;
            if (const auto *hevc = std::get_if<HevcDecodeData>(&data))
                return hevc->picture.id;
            if (const auto *pair = std::get_if<HevcMultiviewData>(&data))
                return pair->pictures[0].id;
            return std::get<H264DecodeData>(data).picture.id;
        }
    };
    struct Encode {
        std::shared_ptr<EncodeSession> session;
        std::shared_ptr<Buffer> coded;
        std::variant<NvencIdrParameters, HevcEncodeParameters, Vp9EncodeParameters, JpegEncodeParameters> parameters;
        std::shared_ptr<Surface> reference;
        std::shared_ptr<Surface> past_anchor{};
    };
    struct Job {
        std::shared_ptr<Surface> source;
        std::shared_ptr<Surface> destination;
        std::optional<Decode> decode;
        std::optional<VicRect> source_region;
        std::optional<Encode> encode;
        VicTransform transform{};
        std::shared_ptr<GemBuffer> early_vpp_output{};
        VAStatus early_vpp_status = VA_STATUS_SUCCESS;
        std::shared_ptr<Surface> second_view{};
        NvencInputPreparation nvenc_input{};
    };
    VAStatus queue(Job job);
    VAStatus reserve_field(Picture &picture, decltype(PendingField::data) data);
    static bool can_overlap(const Job &encode, const Job &other);
    void process(bool encode_worker);
    NvencNextInput next_nvenc_input(const Job &job);
    std::optional<TiledSurface> prepare_vpp_encoder_input(const Job &job);
    TiledSurface decode(const Decode &job, const H264EarlyDetileSelector &select_detile);
    template<class Data>
    VAStatus enqueue_referenced(Picture &picture, Data data);
    H264Slots::PictureId next_picture_id_ = 0;

    std::shared_ptr<GemBuffer> pad_444_source(const Surface &source, Linear444 coded,
                                               std::shared_ptr<GemBuffer> &staging);
    std::shared_ptr<GemBuffer> linear_pixels(const Surface &surface);
    std::shared_ptr<GemBuffer> pad_hevc_source(const Surface &source, Nv12Layout coded,
                                                std::shared_ptr<GemBuffer> &staging);
    void detile_444(const TiledSurface &tiled, const std::shared_ptr<GemBuffer> &linear, Linear444 layout);
    void detile(const TiledSurface &tiled, SurfaceFormat format, const std::shared_ptr<GemBuffer> &linear,
                Nv12Layout layout, std::optional<VicRect> region);
    void detile(const TiledSurface &tiled, Linear420View target, Pixel420 format,
                std::optional<VicRect> region, VicTransform transform);
    void detile(const Surface &surface, const std::shared_ptr<GemBuffer> &linear,
                Nv12Layout layout, std::optional<VicRect> region);

    Vic42 vic_;
    std::mutex readback_mutex_;
    std::shared_ptr<GemBuffer> readback_;
    std::condition_variable ready_;
    std::deque<Job> jobs_;
    bool stopping_ = false;
    bool seen_decode_ = false, seen_encode_ = false, split_workers_ = false;
    // Accessed under mutex. Each job lives on its worker until publication.
    const Job *active_media_ = nullptr, *active_encode_ = nullptr;
    std::thread encode_worker_, worker_;
};

}  // namespace tegra::va
