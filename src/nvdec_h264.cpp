#include "nvdec_h264.hpp"
#include "nvdec_status.hpp"

#include <algorithm>
#include <cerrno>
#include <exception>
#include <stdexcept>
#include <system_error>

namespace tegra {
namespace {

constexpr unsigned config_size = std::tuple_size<H264Setup>::value;

constexpr unsigned align(unsigned value, unsigned boundary)
{
    return (value + boundary - 1) & ~(boundary - 1);
}

BlockLinear420 decode_layout(unsigned width, unsigned height, bool frame_mbs_only, bool mvc)
{
    if (!h264_extent(width, height, frame_mbs_only && !mvc))
        throw std::invalid_argument("unsupported Tegra194 H.264 extent");
    constexpr unsigned chroma_alignment = 128 * 1024;
    const unsigned coded_width = h264_macroblocks(width) * 16;
    const unsigned coded_height = h264_frame_rows(height, frame_mbs_only) * 16;
    const unsigned stride = align(coded_width, 64);
    const unsigned block_height = coded_height <= 128 ? 3 : 4;
    const unsigned luma_bytes = stride * align(coded_height, 8U << block_height);
    return {coded_width, coded_height, stride, block_height, align(luma_bytes, chroma_alignment), false};
}

unsigned mbhist_bytes(const BlockLinear420 &layout)
{
    return align(h264_macroblocks(layout.width) * 104, 256);
}

unsigned history_bytes(const BlockLinear420 &layout)
{
    return align(h264_macroblocks(layout.width) * 512 + 0x1100, 512);
}

// Firmware indexes persistent colocated motion data by picture slot.
unsigned colocated_slot_bytes(const BlockLinear420 &layout)
{
    const auto rows = align(h264_macroblocks(layout.height), 2);
    return align(rows * h264_macroblocks(layout.width) * 64 - 63, 256);
}
constexpr unsigned scratch_alignment = 4096;
constexpr unsigned max_stream = 4 * 1024 * 1024;

void store(std::byte *out, unsigned offset, std::uint32_t value)
{
    for (unsigned index = 0; index < 4; ++index)
        out[offset + index] = static_cast<std::byte>(value >> (index * 8));
}

void validate(const H264SliceStream &stream, const H264Picture &picture)
{
    const auto &p = picture.controls;
    if (picture.idr && (!picture.reference || picture.frame_number != 0 || !picture.refs.empty()))
        throw std::invalid_argument("invalid H.264 IDR picture state");
    if (std::find(picture.scaling.begin(), picture.scaling.end(), 0) != picture.scaling.end())
        throw std::invalid_argument("invalid zero H.264 scaling-list coefficient");
    if (stream.bytes.empty() || stream.bytes.size() > max_stream ||
        stream.offsets.size() < 2 || stream.offsets.size() > 256 ||
        stream.offsets.front() != 0 || stream.bytes.size() < h264_stream_end.size() ||
        stream.offsets.back() != stream.bytes.size() - h264_stream_end.size() ||
        !std::equal(h264_stream_end.begin(), h264_stream_end.end(),
                    stream.bytes.end() - h264_stream_end.size()) ||
        !std::is_sorted(stream.offsets.begin(), stream.offsets.end()) ||
        std::adjacent_find(stream.offsets.begin(), stream.offsets.end()) != stream.offsets.end())
        throw std::invalid_argument("invalid NVDEC H.264 slice stream");
    for (std::size_t index = 0; index + 1 < stream.offsets.size(); ++index) {
        const auto pos = stream.offsets[index];
        if (stream.offsets[index + 1] - pos < 5)
            throw std::invalid_argument("short H.264 slice");
        const auto nal = std::to_integer<unsigned>(stream.bytes[pos + 3]);
        if (stream.bytes[pos] != std::byte{0} || stream.bytes[pos + 1] != std::byte{0} ||
            stream.bytes[pos + 2] != std::byte{1} || (nal & 0x80) ||
            ((nal & 0x60) != 0) != picture.reference)
            throw std::invalid_argument("H.264 slice NAL contradicts its picture parameters");
        const auto type = nal & 31;
        if (picture.mvc && picture.mvc->view_id) {
            const auto view = h264_mvc_view(stream.bytes.data() + pos + 3,
                                            stream.offsets[index + 1] - pos - 3);
            if (!view || *view != picture.mvc->view_id || picture.idr)
                throw std::invalid_argument("unsupported H.264 MVC extension header");
        } else if (type != (picture.idr ? 5U : 1U)) {
            throw std::invalid_argument("H.264 slice NAL contradicts its picture type");
        }
    }
    if (p.log2_frame_number_minus4 > 12 || p.log2_poc_minus4 > 12 || p.poc_type > 2 ||
        p.poc_type == 1 || p.ref_l0_minus1 > 15 || p.ref_l1_minus1 > 15 ||
        p.initial_qp_minus26 < -26 || p.initial_qp_minus26 > 25 ||
        p.chroma_qp_offset < -12 || p.chroma_qp_offset > 12 ||
        p.second_chroma_qp_offset < -12 || p.second_chroma_qp_offset > 12 ||
        p.weighted_bipred > 2)
        throw std::invalid_argument("unsupported NVDEC H.264 IDR parameters");
}

void pack(std::byte *config, const H264SliceStream &stream, const H264Picture &picture,
          const H264Slots::Plan &plan, const BlockLinear420 &layout, bool second_field,
          const std::array<unsigned, H264Slots::reference_count> &ref_plan_index)
{
    const auto &p = picture.controls;
    std::fill_n(config, config_size, std::byte{0});
    store(config, 72, stream.bytes.size());
    store(config, 76, stream.offsets.size() - 1);
    store(config, 80, mbhist_bytes(layout));
    store(config, 88, p.log2_poc_minus4);
    store(config, 96, p.frame_mbs_only);
    store(config, 100, h264_macroblocks(layout.width));
    store(config, 104, h264_macroblocks(layout.height));
    // NVDEC and VIC use different encodings for the number of GOB rows.
    store(config, 108, (layout.block_height - 1) << 2);
    store(config, 112, p.cabac);
    store(config, 116, p.bottom_field_order_in_frame);
    store(config, 120, p.ref_l0_minus1);
    store(config, 124, p.ref_l1_minus1);
    store(config, 128, p.deblock_control);
    store(config, 132, p.redundant_pic_count);
    store(config, 136, p.transform8x8);
    store(config, 140, layout.stride);
    store(config, 144, layout.stride);
    store(config, 172, history_bytes(layout) / 256);
    store(config, 176,
          std::uint32_t(p.mbaff) | (std::uint32_t(p.direct8x8) << 1) | (std::uint32_t(p.weighted_pred) << 2) |
          (std::uint32_t(p.constrained_intra) << 3) | (std::uint32_t(picture.reference) << 4) |
          (std::uint32_t(picture.field != 0) << 5) | (std::uint32_t(picture.field == 2) << 6) |
          (std::uint32_t(second_field) << 7) | (p.log2_frame_number_minus4 << 8) | (1U << 12) | (p.poc_type << 14) |
          ((std::uint32_t(p.initial_qp_minus26) & 63) << 16) |
          ((std::uint32_t(p.chroma_qp_offset) & 31) << 22) |
          ((std::uint32_t(p.second_chroma_qp_offset) & 31) << 27));
    const unsigned current = plan.destination();
    store(config, 180, p.weighted_bipred | (current << 2) | (current << 9) |
                       (std::uint32_t(picture.frame_number) << 14));
    store(config, 184, static_cast<std::uint32_t>(picture.top_order));
    store(config, 188, static_cast<std::uint32_t>(picture.bottom_order));
    for (unsigned index = 0; index < picture.refs.size(); ++index) {
        const auto &ref = picture.refs[index];
        const auto slot = plan.reference_slots()[ref_plan_index[index]];
        const auto entry = !p.frame_mbs_only ? plan.reference_entries()[index] : index;
        const unsigned dpb = 192 + 16 * entry;
        const unsigned marking = ref.long_term ? 2 : 1;
        store(config, dpb, slot | (slot << 7) | (ref.fields << 12) |
              (static_cast<unsigned>(ref.long_term) << 14) | (static_cast<unsigned>(ref.field_coded) << 16) |
              ((ref.fields & 1 ? marking : 0) << 17) | ((ref.fields & 2 ? marking : 0) << 21));
        store(config, dpb + 4, static_cast<std::uint32_t>(ref.top_order));
        store(config, dpb + 8, static_cast<std::uint32_t>(ref.bottom_order));
        store(config, dpb + 12, ref.frame_index);
    }
    std::transform(picture.scaling.begin(), picture.scaling.end(), config + 448,
                   [](std::uint8_t element) { return static_cast<std::byte>(element); });
    if (picture.mvc) {
        for (unsigned list = 0; list < 2; ++list) {
            const auto &references = picture.mvc->inter_view[list];
            config[672 + list] = static_cast<std::byte>(references.size());
            for (unsigned index = 0; index < references.size(); ++index)
                config[688 + 16 * list + index] = static_cast<std::byte>(references[index]);
        }
    }
    store(config, 720, 1); // lossless_ipred8x8_filter_enable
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

struct JobBuffer {
    std::shared_ptr<GemBuffer> buffer;
    ChannelMapping mapping;

    JobBuffer(const std::shared_ptr<const EngineChannel> &channel,
              const std::shared_ptr<const DrmDevice> &device, std::size_t size,
              std::uint32_t permissions, std::shared_ptr<GemBuffer> reuse = {})
        : buffer(reuse ? std::move(reuse) : std::make_shared<GemBuffer>(device, size)),
          mapping(channel, buffer, permissions) {}

    BufferRange whole() const { return mapping.range(0, buffer->size()); }
};

constexpr auto input = DRM_TEGRA_CHANNEL_MAP_READ;
constexpr auto scratch = DRM_TEGRA_CHANNEL_MAP_READ_WRITE;

}  // namespace

struct NvdecH264::Workspace {
    JobBuffer colocated, history, mbhist, histogram, config, slices, status;
    std::unique_ptr<JobBuffer> bitstream;

    Workspace(const std::shared_ptr<const EngineChannel> &channel,
              const std::shared_ptr<const DrmDevice> &device, const BlockLinear420 &layout,
              unsigned reference_slots)
        : colocated(channel, device, colocated_slot_bytes(layout) * reference_slots, scratch),
          history(channel, device, history_bytes(layout), scratch),
          mbhist(channel, device, mbhist_bytes(layout), scratch),
          histogram(channel, device, scratch_alignment, scratch),
          config(channel, device, scratch_alignment, input),
          slices(channel, device, scratch_alignment, input),
          status(channel, device, scratch_alignment, scratch) {}
};

struct NvdecH264::Job {
    JobBuffer pixels;
    std::array<std::unique_ptr<ChannelMapping>, H264Slots::slot_count> refs;

    Job(const std::shared_ptr<const EngineChannel> &channel,
        const std::shared_ptr<const DrmDevice> &device, const BlockLinear420 &layout,
        std::shared_ptr<GemBuffer> reuse)
        : pixels(channel, device, layout.uv_offset + layout.chroma_size(), scratch, std::move(reuse)) {}
};

NvdecH264::NvdecH264(std::shared_ptr<const DrmDevice> device, unsigned max_references,
                     unsigned width, unsigned height, bool frame_mbs_only, bool mvc)
    : device_(std::move(device)), channel_(std::make_shared<EngineChannel>(device_, 0xf0)),
      syncpoint_(std::make_shared<Syncpoint>(device_->ioctl())), max_references_(max_references), frame_mbs_only_(frame_mbs_only), mvc_(mvc),
      layout_(decode_layout(width, height, frame_mbs_only, mvc))
{
    if (channel_->channel().version() != 0x19 ||
        !(channel_->channel().capabilities() & DRM_TEGRA_CHANNEL_CAP_CACHE_COHERENT) ||
        syncpoint_->id() >= (1U << 10))
        throw std::invalid_argument("NVDEC is not the qualified Tegra194 channel");
    if (max_references_ >= H264Slots::slot_count)
        throw std::invalid_argument("H.264 reference limit exceeds decoder slots");
    workspace_ = std::make_unique<Workspace>(channel_, device_, layout_, max_references_ + 1);
}

NvdecH264::~NvdecH264() = default;

bool NvdecH264::requires_reset() const
{
    std::lock_guard lock(mutex_);
    return pending_ != nullptr || failed_pair_;
}

void NvdecH264::validate_picture(const H264SliceStream &stream, const H264Picture &picture,
                                 bool second_field) const
{
    validate(stream, picture);
    const auto &controls = picture.controls;
    if (controls.frame_mbs_only != frame_mbs_only_ || picture.field > 2 ||
        (picture.field && controls.frame_mbs_only) ||
        (controls.mbaff && (controls.frame_mbs_only || !controls.direct8x8 || picture.field)))
        throw std::invalid_argument("H.264 picture does not match the session frame geometry");
    if (picture.mvc.has_value() != mvc_ || (mvc_ && (!controls.frame_mbs_only || picture.field)))
        throw std::invalid_argument("H.264 MVC picture does not match the session");
    if (picture.mvc) {
        for (const auto &list : picture.mvc->inter_view)
            if (list.size() > H264Slots::reference_count || (!picture.mvc->view_id && !list.empty()) ||
                std::any_of(list.begin(), list.end(), [&](unsigned index) { return index >= picture.refs.size(); }))
                throw std::invalid_argument("invalid H.264 MVC inter-view list");
    }
    const auto external_references = std::count_if(picture.refs.begin(), picture.refs.end(), [&](const auto &ref) {
        return !second_field || ref.id != picture.id;
    });
    if ((!mvc_ && static_cast<unsigned>(external_references) > max_references_) ||
        picture.refs.size() > H264Slots::reference_count ||
        std::any_of(picture.refs.begin(), picture.refs.end(), [](const auto &ref) {
            return ref.fields == 0 || ref.fields > 3 || (ref.fields != 3 && !ref.field_coded);
        }))
        throw std::invalid_argument("invalid H.264 session reference set");
}

NvdecH264Result NvdecH264::decode(const H264SliceStream &stream, const H264Picture &picture,
                                  const H264SetupObserver &observer, const H264MotionObserver &motion,
                                  const H264EarlyDetileSelector &select_detile)
{
    validate_picture(stream, picture);
    if (picture.field)
        throw std::invalid_argument("H.264 field pictures must be submitted as a pair");
    std::lock_guard lock(mutex_);
    return submit_picture(stream, picture, observer, motion, {}, H264Slots::slot_count, false, select_detile).first;
}

NvdecH264Result NvdecH264::decode_fields(const H264SliceStream &first_stream, const H264Picture &first,
                                         const H264SliceStream &second_stream, const H264Picture &second,
                                         const H264SetupObserver &observer)
{
    validate_picture(first_stream, first);
    validate_picture(second_stream, second, true);
    if (!first.field || !second.field || first.field == second.field || first.id != second.id ||
        first.frame_number != second.frame_number || (second.idr && !first.idr))
        throw std::invalid_argument("invalid H.264 complementary field pair");
    for (const auto &ref : second.refs)
        if (ref.id == first.id && (!first.reference || ref.fields != first.field || ref.pixels))
            throw std::invalid_argument("invalid H.264 first-field reference");

    std::lock_guard lock(mutex_);
    auto [half, slot] = submit_picture(first_stream, first, observer, {});
    try {
        auto result = submit_picture(second_stream, second, observer, {}, std::move(half.pixels),
                                     slot, first.reference).first;
        result.macroblocks += half.macroblocks;
        return result;
    } catch (...) {
        failed_pair_ = true;
        throw;
    }
}

std::pair<NvdecH264Result, unsigned> NvdecH264::submit_picture(
    const H264SliceStream &stream, const H264Picture &picture, const H264SetupObserver &observer,
    const H264MotionObserver &motion, std::shared_ptr<GemBuffer> paired_pixels, unsigned paired_slot,
    bool first_reference, const H264EarlyDetileSelector &select_detile)
{
    if (pending_ || failed_pair_)
        throw std::logic_error("NVDEC session requires reset");
    const bool second_field = bool(paired_pixels);
    const bool mvc_base = picture.mvc && !picture.mvc->view_id;
    // The base view can be needed by its dependent even when it is not a
    // temporal reference. Keep its slot through the current access unit.
    const bool retain = picture.reference || first_reference || mvc_base;
    std::vector<H264Slots::PictureId> reference_ids;
    reference_ids.reserve(picture.refs.size());
    std::array<unsigned, H264Slots::reference_count> ref_plan_index{};
    for (unsigned index = 0; index < picture.refs.size(); ++index) {
        const auto id = picture.refs[index].id;
        const auto existing = std::find(reference_ids.begin(), reference_ids.end(), id);
        ref_plan_index[index] = static_cast<unsigned>(existing - reference_ids.begin());
        if (!picture.mvc || existing == reference_ids.end())
            reference_ids.push_back(id);
    }

    unsigned view = 0;
    std::vector<H264Slots::PictureId> mvc_retained;
    if (picture.mvc) {
        view = picture.mvc->view_id != 0;
        if (view && !awaiting_dependent_view_)
            throw std::invalid_argument("H.264 MVC pictures must arrive in base/dependent order");
        if (view && dependent_view_id_ && dependent_view_id_ != picture.mvc->view_id)
            throw std::invalid_argument("H.264 MVC dependent view changed without an IDR");
        for (const auto &list : picture.mvc->inter_view)
            for (const auto index : list)
                if (picture.refs[index].id != mvc_base_id_)
                    throw std::invalid_argument("H.264 MVC inter-view reference is not the current base view");
        for (unsigned index = 0; index < picture.refs.size(); ++index) {
            const auto &lists = picture.mvc->inter_view;
            if (std::any_of(lists.begin(), lists.end(), [&](const auto &list) {
                    return std::find(list.begin(), list.end(), index) != list.end();
                }))
                continue;
            const auto id = picture.refs[index].id;
            if (std::find(mvc_retained.begin(), mvc_retained.end(), id) == mvc_retained.end())
                mvc_retained.push_back(id);
        }
        if (picture.reference)
            mvc_retained.push_back(picture.id);
        if (!picture.idr && (view || !awaiting_dependent_view_))
            for (const auto id : mvc_live_[1 - view])
                if (std::find(reference_ids.begin(), reference_ids.end(), id) == reference_ids.end())
                    reference_ids.push_back(id);
    }
    if (reference_ids.size() > max_references_ + unsigned(second_field))
        throw std::invalid_argument("H.264 retained backings exceed the session reference limit");
    const auto plan = slots_.plan(picture.id, reference_ids, picture.idr, retain, paired_slot);

    // The previous OP_DONE was verified before pending_ was cleared. Reuse
    // these mappings only while this session has no unresolved submission.
    auto &workspace = *workspace_;
    const auto required = stream.bytes.size() + scratch_alignment;
    if (!workspace.bitstream || workspace.bitstream->buffer->size() < required) {
        const auto capacity = align(required, scratch_alignment);
        workspace.bitstream.reset();
        workspace.bitstream = std::make_unique<JobBuffer>(channel_, device_, capacity, input);
    }

    auto job = std::make_unique<Job>(channel_, device_, layout_, std::move(paired_pixels));
    std::vector<BackingAccess::Reservation> reference_uses;
    reference_uses.reserve(picture.refs.size());
    for (std::size_t index = 0; index < picture.refs.size(); ++index) {
        const auto slot = plan.reference_slots()[ref_plan_index[index]];
        const auto &ref = picture.refs[index];
        if (second_field && ref.id == picture.id)
            continue; // The destination mapping also binds the decoded first field.
        const auto &pixels = ref.pixels;
        if (!pixels || slot_pixels_[slot].lock() != pixels)
            throw std::invalid_argument("H.264 reference backing does not match the decoded slot");
        if (job->refs[slot])
            continue; // MVC can bind one backing in both inter-view lists.
        reference_uses.push_back(pixels->access_.reserve());
        job->refs[slot] = std::make_unique<ChannelMapping>(channel_, pixels, input);
    }
    {
        H264Setup setup;
        pack(setup.data(), stream, picture, plan, layout_, second_field, ref_plan_index);
        if (observer)
            observer(setup);
        auto map = workspace.config.buffer->map_cpu();
        std::copy(setup.begin(), setup.end(), map.data());
    }
    {
        auto map = workspace.bitstream->buffer->map_cpu();
        std::copy(stream.bytes.begin(), stream.bytes.end(), map.data());
        std::fill_n(map.data() + stream.bytes.size(), scratch_alignment, std::byte{0});
    }
    {
        auto map = workspace.slices.buffer->map_cpu();
        // Firmware consumes slice_count offsets. Keep the validation-only
        // end marker out of the table, as in the observed Tegra194 submission.
        std::fill_n(map.data(), workspace.slices.buffer->size(), std::byte{0});
        for (unsigned index = 0; index + 1 < stream.offsets.size(); ++index)
            store(map.data(), index * 4, stream.offsets[index]);
    }

    {
        auto status = workspace.status.buffer->map_cpu();
        std::fill_n(status.data(), workspace.status.buffer->size(), std::byte{0});
    }

    Gather gather(160);
    // The order and method numbers agree with the qualified Baseline IDR
    // gather. The only reference slot used by an IDR is its destination.
    method(gather, 0x400, 0x2053);
    // The engine submission ordinal is distinct from the H.264 frame_num,
    // which can repeat for a B-picture and its successor.
    method(gather, 0x40c, picture_index_);
    method(gather, 0x200, 3);
    address(gather, 0x404, workspace.config.whole());
    address(gather, 0x500, workspace_->mbhist.whole());
    address(gather, 0x408, workspace.bitstream->whole());
    address(gather, 0x410, workspace.slices.whole());
    address(gather, 0x424, workspace.status.whole());
    address(gather, 0x414, workspace_->colocated.whole());
    address(gather, 0x418, workspace_->history.whole());
    address(gather, 0x420, workspace_->histogram.whole());
    for (unsigned slot = 0; slot < H264Slots::slot_count; ++slot) {
        const auto &mapping = job->refs[slot] ? *job->refs[slot] : job->pixels.mapping;
        const auto y = mapping.range(0, layout_.luma_size());
        const auto uv = mapping.range(layout_.uv_offset, layout_.chroma_size());
        address(gather, 0x430 + 4 * slot, y, DRM_TEGRA_SUBMIT_RELOC_SECTOR_LAYOUT);
        address(gather, 0x474 + 4 * slot, uv, DRM_TEGRA_SUBMIT_RELOC_SECTOR_LAYOUT);
    }
    method(gather, 0x300, 0x100);
    gather.append(0x20000001);
    gather.append((1U << 10) | syncpoint_->id());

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
    submit.syncpt.id = syncpoint_->id();
    submit.syncpt.increments = 1;

    // All storage is private and retained on ambiguity. Publish only the
    // completed, verified output backing after the OP_DONE increment.
    pending_ = std::move(job);
    const auto expected = h264_macroblocks(layout_.width) * h264_macroblocks(layout_.height) /
        (picture.field ? 2 : 1);
    NvdecStatus report{};
    std::exception_ptr consumer_error;
    std::exception_ptr *detile_failure = nullptr;
    try {
        if (device_->ioctl()(DRM_IOCTL_TEGRA_CHANNEL_SUBMIT, &submit) < 0)
            throw std::system_error(errno, std::generic_category(), "submit NVDEC H.264 picture");
        if (select_detile) {
            try {
                if (const auto detile = select_detile()) {
                    detile_failure = detile->failure;
                    const VicInputDependency dependency(device_, syncpoint_, submit.syncpt.value,
                                                        detile->pending_after_submit);
                    detile->vic.detile_420(pending_->pixels.buffer, layout_, detile->destination,
                                          detile->layout, detile->source_region, &dependency);
                }
            } catch (...) {
                // Always finish the producer's own wait and status readback.
                consumer_error = std::current_exception();
            }
        }
        if (!syncpoint_->wait(submit.syncpt.value, std::chrono::seconds(2)))
            throw std::runtime_error("NVDEC H.264 completion timed out");
        const auto status = workspace.status.buffer->map_cpu();
        report = NvdecStatus::read(status.data());
        report.require_writeback();
        // A statistics write alone does not establish picture completion.
        if (!report.failed() && report.macroblocks != expected)
            throw std::runtime_error("incomplete NVDEC H.264 picture status: macroblocks=" +
                                     std::to_string(report.macroblocks) + " expected=" + std::to_string(expected));
    } catch (...) {
        for (auto &reservation : reference_uses)
            reservation.poison();
        throw;
    }

    ++picture_index_;
    // Do not clear pending until status is accepted. A failed picture may
    // have changed the destination COLOC slot, so this session cannot
    // continue with the previous reference state.
    if (report.failed())
        throw std::runtime_error("NVDEC H.264 status: macroblocks=" + std::to_string(report.macroblocks) +
                                 " mb_errors=" + std::to_string(report.macroblock_errors) +
                                 " firmware_error=" + std::to_string(report.error) +
                                 " slice_error=" + std::to_string(report.slice_error) +
                                 " cycles=" + std::to_string(report.cycles));
    if (consumer_error && (!detile_failure || pending_->pixels.buffer->poisoned()))
        std::rethrow_exception(consumer_error);
    if (detile_failure)
        *detile_failure = consumer_error;
    auto done = std::move(pending_);
    slots_.commit(plan);
    if (picture.mvc) {
        if (picture.idr || (mvc_base && awaiting_dependent_view_)) {
            mvc_live_[1].clear();
            dependent_view_id_ = 0;
        }
        if (view)
            dependent_view_id_ = picture.mvc->view_id;
        else
            mvc_base_id_ = picture.id;
        mvc_live_[view] = std::move(mvc_retained);
        awaiting_dependent_view_ = !view;
    }
    auto &slot_pixels = slot_pixels_[plan.destination()];
    if (retain)
        slot_pixels = done->pixels.buffer;
    else
        slot_pixels.reset();
    if (motion) {
        const auto map = workspace_->colocated.buffer->map_cpu();
        const auto bytes = colocated_slot_bytes(layout_);
        motion(map.data() + plan.destination() * bytes, bytes);
    }
    return {{done->pixels.buffer, layout_, report.macroblocks}, plan.destination()};
}

}  // namespace tegra
