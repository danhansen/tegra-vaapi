#include "nvdec_hevc.hpp"
#include "nvdec_status.hpp"
#include "hevc_slice.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <stdexcept>
#include <string>
#include <system_error>

namespace tegra {
namespace {

constexpr unsigned picture_slots = H264Slots::slot_count, page = 4096;
constexpr unsigned rd = DRM_TEGRA_CHANNEL_MAP_READ;
constexpr unsigned rw = DRM_TEGRA_CHANNEL_MAP_READ_WRITE;
constexpr auto sector = DRM_TEGRA_SUBMIT_RELOC_SECTOR_LAYOUT;

unsigned align(unsigned value, unsigned boundary)
{
    return (value + boundary - 1) & ~(boundary - 1);
}

// Xavier HEVC filter regions derived from the Main/Main10 geometry captures.
// All offsets use one contiguous address space and 256-byte firmware units.
struct HevcScratch {
    explicit HevcScratch(const BlockLinear420 &layout)
    {
        const auto w = align(layout.width, 64);
        const auto h = align(layout.height, 64);
        motion_slot = w * h / 16;
        sao = 608 * h;
        bsd = sao + 4864 * h;
        filter_above = bsd + 76 * h;
        // Vendor traces switch the above-filter regions once the
        // 64-aligned picture exceeds the HEVC Level 4 luma area.
        const bool partitioned = w * h > 2'228'224;
        const auto above_rows = partitioned ? h / 4 : h;
        sao_above = filter_above + above_rows * (11 * w + (partitioned ? 352 : 176));
        slice_edge = sao_above + 3 * w * above_rows;
        filter_bytes = align(slice_edge + 4 * h, page);
    }

    unsigned motion_slot, sao, bsd, filter_above, sao_above, slice_edge, filter_bytes;
};

struct Buffer {
    std::shared_ptr<GemBuffer> pixels;
    ChannelMapping mapping;

    Buffer(const std::shared_ptr<const DrmDevice> &device,
           const std::shared_ptr<EngineChannel> &channel, unsigned bytes, unsigned flags,
           GemBuffer::Usage usage = GemBuffer::Usage::general)
        : pixels(std::make_shared<GemBuffer>(device, bytes, usage)), mapping(channel, pixels, flags) {}

    BufferRange all() const { return mapping.range(0, pixels->size()); }
};

void put(std::byte *bytes, unsigned offset, unsigned value)
{
    for (unsigned b = 0; b < 4; ++b)
        bytes[offset + b] = static_cast<std::byte>(value >> (b * 8));
}

void method(Gather &gather, unsigned reg, unsigned value)
{
    gather.append(0x10100002);
    gather.append(reg / 4);
    gather.append(value);
}

void address(Gather &gather, unsigned reg, BufferRange range, unsigned flags = 0)
{
    gather.append(0x10100002);
    gather.append(reg / 4);
    gather.address(0, range, 8, flags);
}

void validate(const HevcSequence &p, const HevcPicture &picture, const HevcSlice &slice)
{
    if (!NvdecHevc::valid_extent(p.width, p.height, NvdecHevc::maximum_extent(p.chroma_format)) || (p.depth != 8 && p.depth != 10 && p.depth != 12) ||
        (p.chroma_format != 1 && p.chroma_format != 3) ||
        p.min_cb < 3 || (p.max_cb != 5 && p.max_cb != 6) || p.min_cb > p.max_cb ||
        p.width % (1U << p.min_cb) || p.height % (1U << p.min_cb) || p.min_tb < 2 || p.max_tb > 5 ||
        p.min_tb > p.max_tb || p.min_tb > p.min_cb ||
        p.transform_depth_inter > p.max_cb - p.min_tb || p.transform_depth_intra > p.max_cb - p.min_tb ||
        p.initial_qp < -6 * (static_cast<int>(p.depth) - 8) || p.initial_qp > 51 ||
        p.cb_qp_offset < -12 || p.cb_qp_offset > 12 || p.cr_qp_offset < -12 || p.cr_qp_offset > 12 ||
        p.beta_offset_div2 < -6 || p.beta_offset_div2 > 6 || p.tc_offset_div2 < -6 || p.tc_offset_div2 > 6 ||
        (!p.deblocking_control && (p.deblocking_override || p.deblocking_disabled ||
                                   p.beta_offset_div2 || p.tc_offset_div2)) ||
        !p.default_l0 || p.default_l0 > 15 || !p.default_l1 || p.default_l1 > 15 ||
        p.extra_header_bits > 7 || p.qp_delta_depth > p.max_cb - p.min_cb || p.parallel_merge_log2 < 2 || p.parallel_merge_log2 > 4)
        throw std::invalid_argument("unsupported Xavier HEVC sequence settings");
    if (p.pcm && (!p.pcm->luma_depth || p.pcm->luma_depth > p.depth ||
                  !p.pcm->chroma_depth || p.pcm->chroma_depth > p.depth ||
                  p.pcm->min_cb < std::min(5U, p.min_cb) || p.pcm->min_cb > p.pcm->max_cb ||
                  p.pcm->max_cb > std::min(5U, p.max_cb)))
        throw std::invalid_argument("unsupported HEVC PCM settings");
    if (p.rext.log2_max_transform_skip < 2 || p.rext.log2_max_transform_skip > p.max_tb ||
        (p.rext.cross_component_prediction && p.chroma_format != 3))
        throw std::invalid_argument("unsupported HEVC Range Extensions settings");
    if (picture.idr != slice.idr || picture.cra != slice.cra || picture.reference != slice.reference ||
        (picture.idr ? picture.poc != 0 || !picture.references.empty()
                     : picture.references.size() > slice.short_term.size() + slice.long_term.size() ||
                       (static_cast<unsigned>(picture.poc) & ((1U << p.poc_bits) - 1)) != slice.poc_lsb))
        throw std::invalid_argument("HEVC client picture does not match the slice reference set");
}

void pack(std::byte *out, const HevcSequence &p, const HevcPicture &picture,
          const H264Slots::Plan &plan, const HevcSlice &slice,
          const BlockLinear420 &layout, const HevcScratch &scratch, unsigned stream_bytes,
          unsigned long_term_mask, bool inter_layer_reference)
{
    // C5B0 nvdec_hevc_pic_s. Encryption is disabled.
    put(out, 0x30, stream_bytes);
    // Selector one preserves both Main10 and Main12 samples.
    put(out, 0x40, (3U << 2) | (1U << 8) | (unsigned(p.depth > 8) << 16));
    const unsigned pitch = layout.stride / (p.depth > 8 ? 2 : 1);
    put(out, 0x44, pitch);
    put(out, 0x48, p.chroma_format == 3 ? 2 * pitch : pitch);
    put(out, 0x4c, scratch.motion_slot / 256);
    put(out, 0x50, scratch.sao / 256);
    put(out, 0x54, scratch.bsd / 256);
    put(out, 0x58, p.width | (p.height << 16));
    put(out, 0x5c, p.chroma_format | (p.depth << 4) | (p.depth << 8) | (p.min_cb << 12) | (p.max_cb << 16) |
                   (p.min_tb << 20) | (p.max_tb << 24));
    const unsigned pcm = p.pcm ? (1U << 9) | (p.pcm->luma_depth << 10) | (p.pcm->chroma_depth << 14) |
                                 (p.pcm->min_cb << 18) | (p.pcm->max_cb << 22) |
                                 (unsigned(p.pcm->disable_filter) << 26) : 0;
    put(out, 0x60, p.transform_depth_inter | (p.transform_depth_intra << 3) |
                   (unsigned(p.scaling_lists.has_value()) << 6) | (unsigned(p.amp) << 7) |
                   (unsigned(p.sao) << 8) | pcm | (unsigned(p.temporal_mvp) << 27) |
                   (unsigned(p.smooth_intra) << 28));
    put(out, 0x64, unsigned(p.dependent_segments) | (p.extra_header_bits << 2) | (unsigned(p.sign_data_hiding) << 5) | (unsigned(p.cabac_init) << 6) |
                   (p.default_l0 << 7) |
                   (p.default_l1 << 11) | (static_cast<unsigned>(p.initial_qp + (static_cast<int>(p.depth) - 8) * 6) << 15) |
                   (unsigned(p.transform_skip) << 23) | (unsigned(p.qp_delta) << 24) | (p.qp_delta_depth << 25));
    // The firmware uses the actual filter offsets, twice the coded PPS values.
    put(out, 0x68, static_cast<std::uint8_t>(p.cb_qp_offset) |
                   (unsigned(static_cast<std::uint8_t>(p.cr_qp_offset)) << 8) |
                   (unsigned(static_cast<std::uint8_t>(2 * p.beta_offset_div2)) << 16) |
                   (unsigned(static_cast<std::uint8_t>(2 * p.tc_offset_div2)) << 24));
    put(out, 0x6c, unsigned(p.slice_chroma_qp_offsets) | (unsigned(p.weighted_pred) << 1) | (unsigned(p.weighted_bipred) << 2) |
                   (unsigned(!p.tiles.widths.empty()) << 4) |
                   (unsigned(p.entropy_sync) << 5) | (p.tiles.widths.size() << 6) | (p.tiles.heights.size() << 11) |
                   (unsigned(p.loop_filter_across_tiles) << 16) | (unsigned(p.loop_filter_across_slices) << 17) | (unsigned(p.deblocking_control) << 18) |
                   (unsigned(p.deblocking_override) << 19) | (unsigned(p.deblocking_disabled) << 20) |
                   (unsigned(p.list_modification) << 21) |
                   (p.parallel_merge_log2 << 22));
    const auto used = [](const auto &ref) { return ref.used; };
    const auto active = std::count_if(slice.short_term.begin(), slice.short_term.end(), used) +
                        std::count_if(slice.long_term.begin(), slice.long_term.end(), used);
    // For a mixed temporal/inter-layer list, Xavier uses the combined
    // candidate count to parse the slice's list modification flags.
    const auto count = active + (active > 0 && inter_layer_reference);
    put(out, 0x70, static_cast<unsigned>(count) | (long_term_mask << 16));
    put(out, 0xb4, unsigned(picture.idr) | (unsigned(picture.idr || picture.cra) << 8) |
                   (plan.destination() << 16) | (2U << 24));
    put(out, 0xb8, slice.skip_bits);
    // Xavier reference setup uses these extra above-region offsets even
    // for ordinary 4:2:0 picture data.
    const auto &rext = p.rext;
    put(out, 0xdc, unsigned(rext.rotate_transform_skip) | (unsigned(rext.transform_skip_context) << 1) |
                   (unsigned(rext.implicit_rdpcm) << 3) | (unsigned(rext.explicit_rdpcm) << 4) |
                   (unsigned(rext.disable_intra_smoothing) << 6) | (unsigned(rext.high_precision_offsets) << 7) |
                   (unsigned(rext.persistent_rice) << 8));
    put(out, 0xe0, rext.log2_max_transform_skip | (unsigned(rext.cross_component_prediction) << 4));
    put(out, 0xf0, scratch.filter_above / 256);
    put(out, 0xf4, scratch.sao_above / 256);
    put(out, 0xf8, 1U << 16); // Firmware error-recovery start position.
    // The firmware slice selector encodes P=0, B=1, I=2.
    const unsigned slice_selector = slice.type == HevcSliceType::i ? 2 : slice.type == HevcSliceType::b ? 1 : 0;
    put(out, 0x100, slice_selector << 5);
    put(out, 0x104, scratch.slice_edge / 256);
}

BlockLinear420 hevc_layout(unsigned depth, unsigned width, unsigned height, unsigned chroma_format)
{
    if ((depth != 8 && depth != 10 && depth != 12) || !NvdecHevc::valid_extent(width, height, NvdecHevc::maximum_extent(chroma_format)))
        throw std::invalid_argument("invalid Xavier HEVC dimensions or bit depth");
    const auto format = depth == 8 ? Pixel420::nv12 : depth == 10 ? Pixel420::p010 : Pixel420::p012;
    const unsigned pitch = align(width * (depth == 8 ? 1 : 2), 64);
    return {width, height, pitch, 4, align(pitch * align(height, 128), 128 * 1024), false, format};
}

std::optional<BlockLinear444> hevc_full_chroma_layout(unsigned chroma, unsigned depth, const BlockLinear420 &luma)
{
    if (chroma == 1)
        return std::nullopt;
    if (chroma != 3)
        throw std::invalid_argument("unsupported Xavier HEVC chroma layout");
    return BlockLinear444{luma.width, luma.height, luma.stride, 2 * luma.stride,
                          luma.block_height, luma.uv_offset,
                          depth == 8 ? Pixel444::nv24 : depth == 10 ? Pixel444::p410 : Pixel444::p412};
}

}  // namespace

struct NvdecHevc::Workspace {
    const HevcScratch sizes;
    Buffer setup, scaling, tiles, filter, motion, status;
    std::unique_ptr<Buffer> stream;

    Workspace(const std::shared_ptr<const DrmDevice> &device,
              const std::shared_ptr<EngineChannel> &channel, const BlockLinear420 &layout)
        : sizes(layout), setup(device, channel, page, rd), scaling(device, channel, page, rd),
          tiles(device, channel, page, rd), filter(device, channel, sizes.filter_bytes, rw),
          motion(device, channel, sizes.motion_slot * picture_slots, rw),
          status(device, channel, page, rw) {}
};

struct NvdecHevc::Output {
    Buffer buffer;
    std::array<std::unique_ptr<ChannelMapping>, picture_slots> references;

    Output(const std::shared_ptr<const DrmDevice> &device,
           const std::shared_ptr<EngineChannel> &channel, unsigned size, GemBuffer::Usage usage)
        : buffer(device, channel, size, rw, usage) {}
};

struct NvdecHevc::InitialEnhancement {
    HevcSequence sequence;
    HevcPicture picture;
    std::vector<std::byte> annex_b;
    HevcSlice slice;
    unsigned view_setup;
    H264Slots::PictureId base_reference;
};

bool NvdecHevc::valid_extent(unsigned width, unsigned height, Extent maximum)
{
    return width >= min_width && width <= maximum.width &&
           height >= min_height && height <= maximum.height &&
           width % 8 == 0 && height % 8 == 0;
}

NvdecHevc::NvdecHevc(std::shared_ptr<const DrmDevice> device, unsigned depth,
                     unsigned width, unsigned height, unsigned chroma_format)
    : device_(std::move(device)), channel_(std::make_shared<EngineChannel>(device_, 0xf0)),
      sync_(device_->ioctl()), depth_(depth), layout_(hevc_layout(depth, width, height, chroma_format)),
      layout_444_(hevc_full_chroma_layout(chroma_format, depth, layout_))
{
    if (channel_->channel().version() != 0x19 ||
        !(channel_->channel().capabilities() & DRM_TEGRA_CHANNEL_CAP_CACHE_COHERENT) ||
        sync_.id() >= (1U << 10))
        throw std::invalid_argument("NVDEC channel does not match the Xavier HEVC ABI");
    workspace_ = std::make_unique<Workspace>(device_, channel_, layout_);
}

NvdecHevc::~NvdecHevc() = default;

bool NvdecHevc::requires_reset() const
{
    std::lock_guard lock(mutex_);
    return needs_reset_;
}

HevcDecoded NvdecHevc::decode_idr(const HevcSequence &sequence, const std::vector<std::byte> &annex_b)
{
    return decode(sequence, HevcPicture{}, annex_b);
}

HevcDecoded NvdecHevc::decode(const HevcSequence &sequence, const HevcPicture &picture,
                             const std::vector<std::byte> &annex_b)
{
    const auto slice = prepare(sequence, picture, annex_b);
    std::lock_guard lock(mutex_);
    if (multiview_start_)
        throw std::logic_error("single-layer submission cannot use the multiview workspace");
    return submit(sequence, picture, annex_b, slice);
}

HevcDecoded NvdecHevc::decode_multiview_base(
    const std::array<HevcSequence, 2> &sequences,
    const std::array<std::vector<std::byte>, 2> &annex_b,
    const HevcLayerSyntax &enhancement, bool max_one_active_ref_layer,
    const std::array<HevcPicture, 2> &pictures)
{
    const auto &[base, dependent] = pictures;
    const bool initial = base.idr;
    if (!base.id || dependent.id <= base.id || dependent.poc != base.poc ||
        dependent.idr || dependent.cra != (initial || base.cra))
        throw std::invalid_argument("invalid HEVC multiview pair identity or random-access flags");
    const auto base_slice = prepare(sequences[0], base, annex_b[0]);
    auto enhancement_slice = prepare(sequences[1], dependent, annex_b[1], &enhancement);
    if (initial && (enhancement_slice.type != HevcSliceType::p || !enhancement_slice.inter_layer_prediction ||
                    !enhancement_slice.short_term.empty() || !enhancement_slice.long_term.empty() ||
                    enhancement_slice.active[0] != 1))
        throw std::invalid_argument("HEVC initial enhancement picture requires just the base view in L0");
    const unsigned base_setup = 1U | (unsigned(enhancement.default_ref_layers_active) << 7) |
                                (unsigned(max_one_active_ref_layer) << 14);
    const auto inter_layer = enhancement_slice.inter_layer_prediction ? base.id : 0;
    const unsigned new_layer = base_setup | (enhancement.layer_id << 1) | (1U << 8) |
                               (unsigned(enhancement_slice.inter_layer_prediction) << 15) |
                               (unsigned(enhancement.poc_lsb_absent) << 21);
    auto pending = std::make_unique<InitialEnhancement>(InitialEnhancement{
        sequences[1], dependent, annex_b[1], std::move(enhancement_slice), new_layer, inter_layer});
    std::lock_guard lock(mutex_);
    if (initial ? multiview_start_ || workspace_->stream
                : !last_multiview_picture_ || initial_enhancement_ || base.id <= last_multiview_picture_ ||
                      enhancement.layer_id != enhancement_layer_)
        throw std::logic_error("HEVC multiview pair is outside the committed sequence");
    const auto check_temporal = [&](unsigned layer, const HevcPicture &picture, const HevcSlice &slice) {
        const auto find = [&](H264Slots::PictureId id) {
            return std::find_if(references_.begin(), references_.end(), [&](const auto &entry) {
                return entry.id == id && entry.layer == layer;
            });
        };
        const auto short_poc = [&](const HevcShortRef &ref) { return std::int64_t(picture.poc) + ref.delta_poc; };
        for (const auto id : picture.references) {
            const auto ref = find(id);
            if (!id || ref == references_.end() || ref->pixels->poisoned() ||
                (std::none_of(slice.short_term.begin(), slice.short_term.end(),
                              [&](const auto &entry) { return short_poc(entry) == ref->poc; }) &&
                 std::none_of(slice.long_term.begin(), slice.long_term.end(),
                              [&](const auto &entry) { return entry.poc == ref->poc; })))
                throw std::invalid_argument("HEVC temporal reference does not belong to the picture's layer and RPS");
        }
        const auto active = [&](std::int64_t poc) {
            if (std::none_of(picture.references.begin(), picture.references.end(),
                             [&](auto id) { return find(id)->poc == poc; }))
                throw std::invalid_argument("HEVC multiview picture is missing an active temporal reference");
        };
        for (const auto &ref : slice.short_term)
            if (ref.used)
                active(short_poc(ref));
        for (const auto &ref : slice.long_term)
            if (ref.used)
                active(ref.poc);
    };
    check_temporal(0, base, base_slice);
    check_temporal(enhancement.layer_id, dependent, pending->slice);
    multiview_start_ = true;
    enhancement_layer_ = enhancement.layer_id;
    auto retained_base = base;
    // A non-reference base picture can still be the current access unit's
    // inter-layer source. The next base picture retires it through its RPS.
    retained_base.reference |= inter_layer != 0;
    auto first = submit(sequences[0], retained_base, annex_b[0], base_slice, base_setup);
    initial_enhancement_ = std::move(pending);
    return first;
}

HevcDecoded NvdecHevc::decode_multiview_dependent()
{
    std::lock_guard lock(mutex_);
    if (!initial_enhancement_)
        throw std::logic_error("HEVC initial enhancement requires a completed base picture");
    const auto pending = std::move(initial_enhancement_);
    try {
        auto result = submit(pending->sequence, pending->picture, pending->annex_b, pending->slice,
                             pending->view_setup, pending->base_reference);
        last_multiview_picture_ = pending->picture.id;
        return result;
    } catch (...) {
        // The base was already committed for this access unit.
        needs_reset_ = true;
        throw;
    }
}

HevcSlice NvdecHevc::prepare(const HevcSequence &sequence, const HevcPicture &picture,
                            const std::vector<std::byte> &annex_b, const HevcLayerSyntax *layer) const
{
    if (sequence.max_cb != 5 && sequence.max_cb != 6)
        throw std::invalid_argument("unsupported HEVC coding block size");
    const auto ctb = 1U << sequence.max_cb;
    const auto columns = align(layout_.width, ctb) / ctb;
    const auto rows = align(layout_.height, ctb) / ctb;
    const auto tile_scan = sequence.tiles.scan_order(columns, rows);
    const HevcListSyntax list_syntax{{sequence.default_l0, sequence.default_l1},
                                    sequence.temporal_mvp, sequence.sao, sequence.list_modification};
    auto slices = parse_hevc_access_unit(annex_b, columns * rows, sequence.rps,
                                              sequence.extra_header_bits, sequence.poc_bits, tile_scan,
                                              sequence.dependent_segments,
                                              layer || sequence.list_modification ? &list_syntax : nullptr,
                                              layer);
    if (layer && slices.size() != 1)
        throw std::invalid_argument("HEVC enhancement picture requires one slice");
    const auto &slice = slices.front();
    if (slice.type != HevcSliceType::i && slice.active_sps_long_term > 1 &&
        sequence.rps.active_sps_long_term_order.empty())
        throw std::invalid_argument("HEVC SPS long-term order requires resolved slice references");
    validate(sequence, picture, slice);
    if (sequence.depth != depth_ || sequence.width != layout_.width || sequence.height != layout_.height ||
        sequence.chroma_format != (layout_444_ ? 3U : 1U))
        throw std::invalid_argument("HEVC output layout changed within the session");
    return std::move(slices.front());
}

HevcDecoded NvdecHevc::submit(const HevcSequence &sequence, const HevcPicture &picture,
                             const std::vector<std::byte> &annex_b, const HevcSlice &slice,
                             unsigned view_setup, H264Slots::PictureId base_reference)
{
    if (needs_reset_)
        throw std::logic_error("NVDEC HEVC session requires reset");
    const auto ctb = 1U << sequence.max_cb;
    const auto columns = align(layout_.width, ctb) / ctb;
    const auto rows = align(layout_.height, ctb) / ctb;

    const unsigned layer = (view_setup >> 1) & 63;
    std::vector<H264Slots::PictureId> multiview_references;
    if (view_setup && !picture.idr) {
        multiview_references = picture.references;
        for (const auto &ref : references_)
            if (ref.id && ref.layer != layer)
                multiview_references.push_back(ref.id);
    }
    const auto &references = view_setup ? multiview_references : picture.references;
    const auto plan = slots_.plan(picture.id, references, picture.idr, picture.reference);
    std::array<Reference, picture_slots> next{};
    for (const auto slot : plan.reference_slots())
        next[slot] = references_[slot];
    std::vector<unsigned> before, after, long_term;
    unsigned long_term_mask = 0;
    std::size_t retained = 0;
    const auto bind_reference = [&](std::int64_t poc, bool used, bool is_long_term) {
        const auto slot = std::find_if(plan.reference_slots().begin(), plan.reference_slots().end(),
                                       [&](unsigned s) { return next[s].layer == layer && next[s].poc == poc; });
        if (slot == plan.reference_slots().end()) {
            if (used)
                throw std::invalid_argument("active HEVC reference POC is no longer retained");
            return;
        }
        ++retained;
        if (is_long_term)
            long_term_mask |= 0x8000U >> *slot;
        if (used)
            (is_long_term ? long_term : poc < picture.poc ? before : after).push_back(*slot);
    };
    for (const auto &ref : slice.short_term)
        bind_reference(std::int64_t(picture.poc) + ref.delta_poc, ref.used, false);
    for (const auto &ref : slice.long_term)
        bind_reference(ref.poc, ref.used, true);
    if (retained != picture.references.size())
        throw std::invalid_argument("HEVC retained reference is outside the coded RPS");
    std::optional<unsigned> inter_layer_slot;
    if (base_reference) {
        const auto found = std::find_if(plan.reference_slots().begin(), plan.reference_slots().end(),
                                      [&](unsigned slot) { return next[slot].id == base_reference; });
        if (found == plan.reference_slots().end() || next[*found].layer || next[*found].poc != picture.poc)
            throw std::logic_error("HEVC enhancement picture lacks its matching base picture");
        inter_layer_slot = *found;
        long_term_mask |= 0x8000U >> *inter_layer_slot;
    }
    std::array<std::byte, 32> lists{};
    unsigned scratch = plan.destination();
    if (slice.type != HevcSliceType::i) {
        auto l0 = before;
        auto l1 = after;
        if (inter_layer_slot)
            l0.push_back(*inter_layer_slot);
        l0.insert(l0.end(), after.begin(), after.end());
        l1.insert(l1.end(), before.begin(), before.end());
        l0.insert(l0.end(), long_term.begin(), long_term.end());
        l1.insert(l1.end(), long_term.begin(), long_term.end());
        if (inter_layer_slot)
            l1.push_back(*inter_layer_slot);
        if (l0.empty())
            throw std::invalid_argument("HEVC predictive picture has an empty active reference list");
        scratch = *std::min_element(l0.begin(), l0.end());
        for (unsigned n = 0; n < 16; ++n) {
            lists[n] = static_cast<std::byte>(l0[n % l0.size()]);
            lists[n + 16] = static_cast<std::byte>(l1[n % l1.size()]);
        }
    }
    const auto delta = [&](unsigned slot) {
        const auto distance = std::int64_t(picture.poc) - next[slot].poc;
        return static_cast<std::uint16_t>(std::clamp<std::int64_t>(distance, -128, 127));
    };

    auto &work = *workspace_;
    const auto required = annex_b.size() + page;
    if (!work.stream || work.stream->pixels->size() < required) {
        work.stream.reset();
        work.stream = std::make_unique<Buffer>(device_, channel_, (required + page - 1) & ~(page - 1), rd);
    }
    const auto chroma_bytes = layout_444_ ? layout_444_->chroma_size() : layout_.chroma_size();
    const auto allocation = layout_.uv_offset + align(chroma_bytes, 128 * 1024);
    const bool cpu_readback = layout_444_ && layout_444_->format == Pixel444::p412;
    const auto usage = cpu_readback ? GemBuffer::Usage::cpu_read : GemBuffer::Usage::general;
    auto output = std::make_unique<Output>(device_, channel_, allocation, usage);
    std::vector<BackingAccess::Reservation> reference_uses;
    reference_uses.reserve(references.size());
    for (const auto slot : plan.reference_slots()) {
        if (next[slot].layer != layer && inter_layer_slot != slot)
            continue;
        reference_uses.push_back(next[slot].pixels->access_.reserve());
        output->references[slot] = std::make_unique<ChannelMapping>(channel_, next[slot].pixels, rd);
    }
    {
        const auto memory = work.setup.pixels->map_cpu();
        std::fill_n(memory.data(), page, std::byte{0});
        pack(memory.data(), sequence, picture, plan, slice, layout_, work.sizes, annex_b.size(),
             long_term_mask, inter_layer_slot.has_value());
        put(memory.data(), 0xfc, view_setup);
        std::copy(lists.begin(), lists.end(), memory.data() + 0x74);
        if (!picture.idr)
            for (unsigned slot = 0; slot < 16; ++slot) {
                const auto poc = slot == plan.destination() ? 0 : output->references[slot] ? delta(slot)
                    : slice.type == HevcSliceType::i ? 0 : delta(scratch);
                memory.data()[0x94 + slot * 2] = static_cast<std::byte>(poc);
                memory.data()[0x95 + slot * 2] = static_cast<std::byte>(poc >> 8);
            }
    }
    {
        const auto memory = work.stream->pixels->map_cpu();
        std::copy(annex_b.begin(), annex_b.end(), memory.data());
        std::fill_n(memory.data() + annex_b.size(), page, std::byte{0});
    }
    {
        const auto memory = work.status.pixels->map_cpu();
        std::fill_n(memory.data(), page, std::byte{0});
    }

    {
        const auto memory = work.tiles.pixels->map_cpu();
        std::fill_n(memory.data(), page, std::byte{0});
        if (sequence.tiles.widths.empty()) {
            put(memory.data(), 0, columns | (rows << 16));
        } else {
            unsigned offset = 0;
            for (const auto height : sequence.tiles.heights)
                for (const auto width : sequence.tiles.widths) {
                    put(memory.data(), offset, width | (height << 16));
                    offset += 4;
                }
        }
    }

    if (sequence.scaling_lists) {
        static_assert(sizeof(HevcSequence::ScalingLists) == 1008, "NVDEC HEVC scaling-list payload");
        const auto memory = work.scaling.pixels->map_cpu();
        std::memcpy(memory.data(), &*sequence.scaling_lists, sizeof(*sequence.scaling_lists));
    }

    Gather gather(140);
    method(gather, 0x400, 0x2057);
    method(gather, 0x200, 7);
    address(gather, 0x404, work.setup.all());
    address(gather, 0x408, work.stream->all());
    address(gather, 0x580, work.scaling.all());
    address(gather, 0x584, work.tiles.all());
    address(gather, 0x588, work.filter.all());
    address(gather, 0x414, work.motion.all());
    address(gather, 0x424, work.status.all());
    for (unsigned i = 0; i < picture_slots; ++i) {
        const auto binding = i == plan.destination() || picture.idr ? plan.destination()
            : output->references[i] ? i : scratch;
        const auto &map = binding == plan.destination() ? output->buffer.mapping
                                                        : *output->references[binding];
        address(gather, 0x430 + i * 4, map.range(0, layout_.luma_size()), sector);
        address(gather, 0x474 + i * 4, map.range(layout_.uv_offset, chroma_bytes), sector);
    }
    method(gather, 0x300, 0x100);
    gather.append(0x20000001);
    gather.append((1U << 10) | sync_.id());

    drm_tegra_submit_cmd command{};
    command.type = DRM_TEGRA_SUBMIT_CMD_GATHER_UPTR;
    command.gather_uptr.words = gather.words().size();
    drm_tegra_channel_submit submit{};
    submit.context = channel_->channel().id();
    submit.num_bufs = gather.relocations().size();
    submit.num_cmds = 1;
    submit.gather_data_words = command.gather_uptr.words;
    submit.bufs_ptr = reinterpret_cast<std::uintptr_t>(gather.relocations().data());
    submit.cmds_ptr = reinterpret_cast<std::uintptr_t>(&command);
    submit.gather_data_ptr = reinterpret_cast<std::uintptr_t>(gather.words().data());
    submit.syncpt.id = sync_.id();
    submit.syncpt.increments = 1;
    // An unsuccessful submission invalidates the prediction state. Keep
    // mappings separately until the fence and firmware status confirm retirement.
    pending_ = std::move(output);
    needs_reset_ = true;
    NvdecStatus report{};
    try {
        if (device_->ioctl()(DRM_IOCTL_TEGRA_CHANNEL_SUBMIT, &submit) < 0)
            throw std::system_error(errno, std::generic_category(), "submit NVDEC HEVC picture");
        if (!sync_.wait(submit.syncpt.value, std::chrono::seconds(2)))
            throw std::runtime_error("NVDEC HEVC picture timed out");
        {
            const auto status = work.status.pixels->map_cpu();
            report = NvdecStatus::read(status.data());
            report.require_writeback();
        }
        const auto intra = report.intra_blocks;
        const auto inter = report.inter_blocks;
        const auto expected = (sequence.width / 8) * (sequence.height / 8);
        const bool counted_picture = std::uint64_t(intra) + inter == expected;
        if (report.failed() || !counted_picture || (picture.idr && inter)) {
            // An explicit firmware error or full picture count confirms
            // writeback. Statistics alone do not establish completion.
            if (report.failed() || counted_picture)
                pending_.reset();
            throw std::runtime_error("NVDEC HEVC status: intra=" + std::to_string(intra) +
                                     " inter=" + std::to_string(inter) +
                                     " mb_errors=" + std::to_string(report.macroblock_errors) +
                                     " error=" + std::to_string(report.error) +
                                     " slice_error=" + std::to_string(report.slice_error) +
                                     " cycles=" + std::to_string(report.cycles));
        }
    } catch (...) {
        if (pending_)
            for (auto &reservation : reference_uses)
                reservation.poison();
        throw;
    }

    slots_.commit(plan);
    auto completed = std::move(pending_);
    if (picture.reference)
        next[plan.destination()] = {completed->buffer.pixels, picture.poc, picture.id, layer};
    references_ = std::move(next);
    needs_reset_ = false;
    return {completed->buffer.pixels, layout_, report.intra_blocks, report.inter_blocks, layout_444_};
}

}  // namespace tegra
