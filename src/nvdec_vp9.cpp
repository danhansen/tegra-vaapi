#include "nvdec_vp9.hpp"
#include "nvdec_status.hpp"
#include "vp9_probability.hpp"

#include <algorithm>
#include <cerrno>
#include <optional>
#include <stdexcept>
#include <string>
#include <system_error>

namespace tegra {
namespace {

constexpr unsigned page = 4096, plane_alignment = 128 * 1024;
constexpr unsigned read = DRM_TEGRA_CHANNEL_MAP_READ;
constexpr unsigned rw = DRM_TEGRA_CHANNEL_MAP_READ_WRITE;
constexpr unsigned sector = DRM_TEGRA_SUBMIT_RELOC_SECTOR_LAYOUT;

constexpr unsigned probability_bytes = 3744, count_bytes = 16384, tile_bytes = 1792;

std::size_t align(std::size_t value, unsigned boundary)
{
    return (value + boundary - 1) & ~(static_cast<std::size_t>(boundary) - 1);
}

struct Geometry {
    unsigned width, height, aligned_height, sb_count, filter_bytes;

    Geometry(unsigned width, unsigned height)
        : width(width), height(height), aligned_height(align(height, 64)),
          sb_count(align(width, 64) / 64 * (aligned_height / 64)),
          filter_bytes(align(aligned_height * 988 + align(width, 64) * 92, page)) {}

    explicit Geometry(const Vp9Frame &frame) : Geometry(frame.width, frame.height)
    {
        if (!NvdecVp9::supports_extent(width, height) ||
            (frame.depth != 8 && frame.depth != 10 && frame.depth != 12) ||
            frame.uv_ac != frame.uv_dc)
            throw std::invalid_argument("VP9 picture outside the observed Xavier transport geometry");
    }

    unsigned pitch_samples(unsigned depth) const
    {
        const unsigned bytes_per_sample = depth == 8 ? 1 : 2;
        return align(width * bytes_per_sample, 64) / bytes_per_sample;
    }

    BlockLinear420 layout(unsigned depth, unsigned pitch) const
    {
        const auto format = depth == 8 ? Pixel420::nv12 : depth == 10 ? Pixel420::p010 : Pixel420::p012;
        return {width, height, pitch, 4, align(pitch * align(height, 128), plane_alignment), false, format};
    }
};

bool same_extent(const Vp9ReferenceGeometry &a, const Vp9ReferenceGeometry &b)
{
    return a.width == b.width && a.height == b.height;
}

bool within_storage(const Vp9ReferenceGeometry &picture, const Vp9ReferenceGeometry &storage)
{
    return picture.depth == storage.depth &&
        picture.width <= storage.width && picture.height <= storage.height;
}

void validate_picture(const Vp9Frame &frame, const Vp9ReferenceMap &references,
                      const Vp9ReferenceGeometry &storage)
{
    if (frame.display_reference)
        return;
    const Geometry geometry(frame);
    if (frame.is_intra())
        return;
    const auto current = vp9_reference_geometry(frame);
    if (!within_storage(current, storage))
        throw std::invalid_argument("VP9 inter extent is outside the reconstruction backing");
    for (const auto index : frame.references) {
        const auto &reference = references[index];
        if (!within_storage(reference, storage))
            throw std::invalid_argument("VP9 reference extent is outside the reconstruction backing");
        // The firmware receives all three references. Keep every binding
        // within the qualified VP9 scaling ratios, even for unused slots.
        if (reference.width > 2 * frame.width || reference.height > 2 * frame.height ||
            frame.width > 16 * reference.width || frame.height > 16 * reference.height)
            throw std::invalid_argument("VP9 reference scale is outside the qualified range");
    }
}

struct Buffer {
    std::shared_ptr<GemBuffer> pixels;
    ChannelMapping map;

    Buffer(const std::shared_ptr<const DrmDevice> &device,
           const std::shared_ptr<EngineChannel> &channel, std::size_t bytes, unsigned flags)
        : pixels(std::make_shared<GemBuffer>(device, bytes)), map(channel, pixels, flags) {}

    BufferRange range() const { return map.range(0, pixels->size()); }

    void clear()
    {
        const auto data = pixels->map_cpu();
        std::fill_n(data.data(), pixels->size(), std::byte{0});
    }
};

void put(std::byte *data, unsigned offset, unsigned bytes, unsigned value)
{
    for (unsigned i = 0; i < bytes; ++i)
        data[offset + i] = static_cast<std::byte>(value >> (8 * i));
}

void method(Gather &gather, unsigned reg, unsigned value)
{
    gather.append(0x10100002);
    gather.append(reg / 4);
    gather.append(value);
}

void bind(Gather &gather, unsigned reg, BufferRange range, unsigned flags = 0)
{
    gather.append(0x10100002);
    gather.append(reg / 4);
    gather.address(0, range, 8, flags);
}

}  // namespace

Vp9ReferenceGeometry vp9_xavier_storage(const Vp9Frame &frame, Vp9ReferenceGeometry previous)
{
    return frame.is_intra() ? vp9_reference_geometry(frame) : previous;
}

Vp9PictureSetup vp9_xavier_picture_setup(const Vp9Frame &frame, const Vp9Frame *previous,
                                         const Vp9ForwardProbabilities &probabilities,
                                         std::size_t tile_bytes, const Vp9ReferenceMap &references,
                                         const Vp9ReferenceGeometry &storage)
{
    const Geometry geometry(storage.width, storage.height);
    Vp9PictureSetup setup{};
    auto *data = setup.data();
    put(data, 0x30, 4, tile_bytes);
    put(data, 0x40, 1, 3U << 2); // Tiled GOB16 selector.
    put(data, 0x44, 4, geometry.aligned_height * 912 / 256); // BSD control region.
    if (!frame.is_intra())
        for (unsigned ref = 0; ref < frame.references.size(); ++ref) {
            const auto offset = 0x48 + ref * 8;
            const auto &reference = references[frame.references[ref]];
            put(data, offset, 2, reference.width);
            put(data, offset + 2, 2, reference.height);
            put(data, offset + 4, 2, geometry.pitch_samples(frame.depth));
            put(data, offset + 6, 2, geometry.pitch_samples(frame.depth));
            put(data, 0x6d + ref, 1, frame.sign_bias[ref]);
        }
    put(data, 0x60, 2, frame.width);
    put(data, 0x62, 2, frame.height);
    put(data, 0x64, 2, geometry.pitch_samples(frame.depth)); // Both firmware pitches count samples.
    put(data, 0x66, 2, geometry.pitch_samples(frame.depth));
    const auto prev = frame.key ? nullptr : previous;
    const bool resized = !frame.is_intra() && prev &&
        (prev->width != frame.width || prev->height != frame.height);
    put(data, 0x68, 1, unsigned(frame.key) | (unsigned(prev && prev->key) << 1) |
                       (unsigned(resized) << 2) | (unsigned(frame.error_resilient) << 3) |
                       (unsigned(prev && prev->show_frame) << 4) |
                       (unsigned(frame.intra_only) << 5));
    put(data, 0x70, 1, frame.filter_level);
    put(data, 0x71, 1, frame.filter_sharpness);
    put(data, 0x72, 1, frame.quantizer);
    put(data, 0x73, 1, frame.y_dc);
    put(data, 0x74, 1, frame.uv_ac);
    put(data, 0x75, 1, frame.uv_dc);
    put(data, 0x76, 1, !frame.quantizer && !frame.y_dc && !frame.uv_dc && !frame.uv_ac);
    put(data, 0x77, 1, frame.transform_mode);
    put(data, 0x78, 1, frame.high_precision_mv);
    put(data, 0x79, 1, frame.interpolation_filter);
    put(data, 0x7a, 1, static_cast<unsigned>(probabilities.reference_mode));
    put(data, 0x7b, 1, probabilities.fixed_reference);
    put(data, 0x7c, 1, probabilities.variable_references[0]);
    put(data, 0x7d, 1, probabilities.variable_references[1]);
    put(data, 0x7e, 1, frame.tile_columns_log2);
    put(data, 0x7f, 1, frame.tile_rows_log2);
    if (frame.segmented) {
        put(data, 0x80, 1, 1);
        put(data, 0x81, 1, frame.segment_map);
        put(data, 0x82, 1, frame.segment_temporal);
        put(data, 0x83, 1, frame.segment_absolute);
        for (unsigned segment = 0; segment < frame.segments.size(); ++segment) {
            const auto &features = frame.segments[segment];
            for (unsigned feature = 0; feature < features.enabled.size(); ++feature) {
                const auto index = 4 * segment + feature;
                put(data, 0x84 + index, 1, features.enabled[feature]);
                put(data, 0xa4 + 2 * index, 2, features.value[feature]);
            }
        }
    }
    put(data, 0xe4, 1, frame.filter_deltas);
    for (unsigned i = 0; i < frame.ref_filter.size(); ++i)
        put(data, 0xe5 + i, 1, frame.ref_filter[i]);
    for (unsigned i = 0; i < frame.mode_filter.size(); ++i)
        put(data, 0xe9 + i, 1, frame.mode_filter[i]);
    put(data, 0xec, 4, geometry.aligned_height * 988 / 256); // Above-filter region.
    put(data, 0xf0, 4, frame.depth << 1);
    return setup;
}

void Vp9Decoded::detile(Vic42 &vic, const std::shared_ptr<GemBuffer> &destination, Nv12Layout target,
                        std::optional<VicRect> region) const
{
    if (layout.format == Pixel420::p012)
        vic.detile_p012(pixels_, layout, destination, {target.width, target.height, target.stride}, region);
    else if (layout.format == Pixel420::p010)
        vic.detile_p010(pixels_, layout, destination, {target.width, target.height, target.stride}, region);
    else
        vic.detile_420(pixels_, layout, destination, target, region);
}

bool NvdecVp9::supports_extent(unsigned width, unsigned height)
{
    return width >= min_width && width <= max_width &&
           height >= min_height && height <= max_height &&
           width % 2 == 0 && height % 2 == 0;
}

struct NvdecVp9::Workspace {
    const Vp9ReferenceGeometry storage;
    const Geometry geometry;
    Buffer setup, probabilities, counters, tiles, status;
    std::array<Buffer, 2> motion;
    unsigned motion_destination = 0;
    Buffer empty_segments;
    std::array<Buffer, 2> segment_maps;
    std::optional<unsigned> current_segments;
    Buffer filter;
    std::unique_ptr<Buffer> stream;

    Workspace(const std::shared_ptr<const DrmDevice> &device, const std::shared_ptr<EngineChannel> &channel,
              Vp9ReferenceGeometry config)
        : storage(config), geometry(config.width, config.height),
          setup(device, channel, page, read), probabilities(device, channel, page, rw), counters(device, channel, count_bytes, rw), tiles(device, channel, page, rw),
          status(device, channel, page, rw),
          motion{{{device, channel, geometry.sb_count * 1024, rw},
                  {device, channel, geometry.sb_count * 1024, rw}}},
          empty_segments(device, channel, align(geometry.sb_count * 32, page), rw),
          segment_maps{{{device, channel, empty_segments.pixels->size(), rw},
                        {device, channel, empty_segments.pixels->size(), rw}}},
          filter(device, channel, geometry.filter_bytes, rw)
    {
        for (auto &buffer : motion)
            buffer.clear();
        empty_segments.clear();
        for (auto &map : segment_maps)
            map.clear();
    }
};

struct NvdecVp9::Output {
    const BlockLinear420 layout;
    Buffer picture;

    Output(const std::shared_ptr<const DrmDevice> &device, const std::shared_ptr<EngineChannel> &channel,
           BlockLinear420 layout)
        : layout(layout),
          picture(device, channel, layout.uv_offset + align(layout.chroma_size(), plane_alignment), rw) {}
};

struct NvdecVp9::StreamState {
    std::optional<Vp9Frame> previous;
    Vp9ForwardContexts contexts;
    Vp9ReferenceMap geometry;
    std::array<std::shared_ptr<Output>, 8> pictures;
};

NvdecVp9::NvdecVp9(std::shared_ptr<const DrmDevice> device)
    : device_(std::move(device)), channel_(std::make_shared<EngineChannel>(device_, 0xf0)),
      sync_(device_->ioctl()), state_(std::make_unique<StreamState>())
{
    if (channel_->channel().version() != 0x19 ||
        !(channel_->channel().capabilities() & DRM_TEGRA_CHANNEL_CAP_CACHE_COHERENT) ||
        sync_.id() >= (1U << 10))
        throw std::invalid_argument("NVDEC channel does not match Xavier VP9 ABI");
}

NvdecVp9::~NvdecVp9() = default;

Vp9Decoded NvdecVp9::decode_keyframe(const std::vector<std::byte> &packet)
{
    if (packet.size() > max_frame_bytes)
        throw std::invalid_argument("VP9 input exceeds the calibrated stream allocation");
    std::lock_guard lock(mutex_);
    if (pending_)
        throw std::logic_error("previous VP9 submission did not complete cleanly");
    auto frame = parse_vp9_keyframe(packet);
    return decode_picture(packet, std::move(frame));
}

Vp9Decoded NvdecVp9::decode_coded(const std::vector<std::byte> &packet,
                                  const std::array<const Vp9Decoded *, 3> &references,
                                  const std::function<void(const Vp9Frame &)> &check_header)
{
    if (packet.size() > max_frame_bytes)
        throw std::invalid_argument("VP9 input exceeds the calibrated stream allocation");
    std::lock_guard lock(mutex_);
    if (pending_)
        throw std::logic_error("previous VP9 submission did not complete cleanly");
    const auto previous = state_->previous ? &*state_->previous : nullptr;
    auto frame = parse_vp9_frame(packet, state_->geometry, previous);
    if (frame.display_reference)
        throw std::invalid_argument("a VA VP9 decode job must contain a coded picture");
    validate_picture(frame, state_->geometry, work_ ? work_->storage : Vp9ReferenceGeometry{});
    check_header(frame);

    if (!frame.is_intra())
        for (unsigned ref = 0; ref < references.size(); ++ref) {
            const auto &current = state_->pictures[frame.references[ref]];
            if (!current || !references[ref] || current->picture.pixels != references[ref]->pixels_ ||
                references[ref]->poisoned())
                throw std::invalid_argument("VA VP9 reference does not match the committed slot generation");
        }
    return decode_picture(packet, std::move(frame));
}

Vp9Decoded NvdecVp9::display_reference(unsigned slot) const
{
    const auto &previous = state_->pictures[slot];
    return {previous->picture.pixels, previous->layout, 0, 0};
}

std::vector<Vp9Decoded> NvdecVp9::decode(const std::vector<std::byte> &packet)
{
    const auto slices = split_vp9_packet(packet);
    for (const auto &slice : slices)
        if (slice.bytes > max_frame_bytes)
            throw std::invalid_argument("VP9 input exceeds the calibrated stream allocation");

    std::lock_guard lock(mutex_);
    if (pending_)
        throw std::logic_error("previous VP9 submission did not complete cleanly");
    auto &state = *state_;
    const auto previous = state.previous ? &*state.previous : nullptr;
    std::vector<Vp9Decoded> visible;
    visible.reserve(slices.size());
    bool completed_picture = false;
    const auto submit_member = [&](const std::vector<std::byte> &bytes, Vp9Frame frame) {
        if (frame.display_reference) {
            visible.push_back(display_reference(*frame.display_reference));
        } else {
            const auto show = frame.show_frame;
            auto picture = decode_picture(bytes, std::move(frame));
            completed_picture = true;
            if (show)
                visible.push_back(std::move(picture));
        }
    };
    if (slices.size() == 1 && slices.front().bytes == packet.size()) {
        auto frame = parse_vp9_frame(packet, state.geometry, previous);
        validate_picture(frame, state.geometry, work_ ? work_->storage : Vp9ReferenceGeometry{});
        submit_member(packet, std::move(frame));
        return visible;
    }

    // Validate every member before submission. A disposable default context
    // is sufficient to consume the Boolean header. Only the remapped
    // probability values depend on earlier NVDEC counters.
    struct Member {
        std::vector<std::byte> packet;
        Vp9Frame frame;
    };
    std::vector<Member> members;
    members.reserve(slices.size());
    auto slots = state.geometry;
    auto storage = work_ ? work_->storage : Vp9ReferenceGeometry{};
    const Vp9Frame *preceding = previous;
    for (const auto &slice : slices) {
        const auto start = packet.begin() + slice.offset;
        std::vector<std::byte> bytes(start, start + slice.bytes);
        auto frame = parse_vp9_frame(bytes, slots, preceding);
        validate_picture(frame, slots, storage);
        if (!frame.display_reference)
            validate_vp9_forward_header(bytes, frame);
        members.push_back({std::move(bytes), std::move(frame)});
        const auto &next = members.back().frame;
        if (!next.display_reference) {
            storage = vp9_xavier_storage(next, storage);
            for (unsigned slot = 0; slot < slots.size(); ++slot)
                if (next.refresh_refs & (1U << slot))
                    slots[slot] = vp9_reference_geometry(next);
            preceding = &next;
        }
    }
    try {
        for (auto &member : members)
            submit_member(member.packet, std::move(member.frame));
    } catch (...) {
        // A completed prefix may have changed motion scratch. Require an
        // independently initialized intra picture after failure.
        // Keep allocations pinned if the fence is unresolved.
        if (completed_picture && !pending_) {
            state = {};
            work_.reset();
        }
        throw;
    }
    return visible;
}

Vp9Decoded NvdecVp9::decode_picture(const std::vector<std::byte> &packet, Vp9Frame frame)
{
    auto &state = *state_;
    const auto previous = state.previous ? &*state.previous : nullptr;
    const Geometry geometry(frame);
    const auto storage = vp9_xavier_storage(frame, work_ ? work_->storage : Vp9ReferenceGeometry{});
    const Geometry storage_geometry(storage.width, storage.height);
    const unsigned pitch = storage_geometry.pitch_samples(frame.depth) * (frame.depth == 8 ? 1 : 2);
    // Keep the calibrated sample pitch and size the separately bound planes
    // for the coded height of this reconstruction.
    const auto layout = geometry.layout(frame.depth, pitch);
    const auto probabilities = state.contexts.prepare(packet, frame);
    const auto payload = frame.header_bytes + frame.compressed_bytes;
    const auto length = packet.size() - payload;

    // Hold each distinct reference backing through the fence. Two logical
    // slots can refer to the same picture after a single refresh.
    std::array<std::shared_ptr<Output>, 3> references{};
    std::vector<BackingAccess::Reservation> reference_uses;
    if (!frame.is_intra()) {
        for (unsigned ref = 0; ref < references.size(); ++ref) {
            const auto slot = frame.references[ref];
            const auto earlier = references.begin() + ref;
            const auto &picture = state.pictures[slot];
            if (picture->layout.stride != layout.stride)
                throw std::invalid_argument("VP9 inter reference has incompatible backing geometry");
            if (std::find(references.begin(), earlier, picture) == earlier)
                reference_uses.push_back(picture->picture.pixels->access_.reserve());
            references[ref] = picture;
        }
    }

    std::unique_ptr<Workspace> replacement;
    if (!work_ || !same_extent(work_->storage, storage) || work_->storage.depth != storage.depth)
        replacement = std::make_unique<Workspace>(device_, channel_, storage);
    auto &work = replacement ? *replacement : *work_;
    const auto required = align(length + page, page);
    if (!work.stream || work.stream->pixels->size() < required) {
        work.stream.reset();
        work.stream = std::make_unique<Buffer>(device_, channel_, required, read);
    }
    auto output = std::make_shared<Output>(device_, channel_, layout);
    {
        const auto setup = vp9_xavier_picture_setup(frame, previous, probabilities, length, state.geometry, storage);
        const auto mapped_setup = work.setup.pixels->map_cpu();
        std::fill_n(mapped_setup.data(), work.setup.pixels->size(), std::byte{0});
        std::copy(setup.begin(), setup.end(), mapped_setup.data());
        const auto stream = work.stream->pixels->map_cpu();
        std::copy(packet.begin() + payload, packet.end(), stream.data());
        std::fill_n(stream.data() + length, page, std::byte{0});
        const auto table = work.probabilities.pixels->map_cpu();
        static_assert(Vp9ProbabilityTable{}.size() == probability_bytes);
        std::copy(probabilities.table.begin(), probabilities.table.end(), table.data());
        const auto tiles = work.tiles.pixels->map_cpu();
        std::fill_n(tiles.data(), tile_bytes, std::byte{0});
        for (unsigned i = 0; i < frame.tiles.size(); ++i) {
            put(tiles.data(), 4 * i, 2, frame.tiles[i].width_sb);
            put(tiles.data(), 4 * i + 2, 2, frame.tiles[i].height_sb);
        }
        put(tiles.data(), 0x6f4, 2, 9);
        put(tiles.data(), 0x6f6, 2, 1);
    }
    work.counters.clear();
    work.status.clear();

    Gather gather(68);
    method(gather, 0x200, 9); // VP9 application.
    method(gather, 0x400, 0x2059);
    bind(gather, 0x408, work.stream->range());
    bind(gather, 0x404, work.setup.range());
    bind(gather, 0x5c0, work.probabilities.range());
    bind(gather, 0x5c4, work.counters.range());
    bind(gather, 0x5d0, work.tiles.range());
    bind(gather, 0x424, work.status.range());
    bind(gather, 0x5d4, work.motion[work.motion_destination].range());
    bind(gather, 0x5d8, work.motion[work.motion_destination ^ 1U].range());
    // VP9 compute_image_size zeroes segment IDs on a coded size change.
    // The feature parameters in the parsed frame retain their own lifetime.
    const bool reset_segments = frame.resets_past_state() ||
        (previous && (previous->width != frame.width || previous->height != frame.height));
    const bool has_previous_map = !reset_segments && work.current_segments.has_value();
    if (!has_previous_map && frame.segmented)
        work.empty_segments.clear();
    const auto &read_segments = has_previous_map
        ? work.segment_maps[*work.current_segments] : work.empty_segments;
    const auto segment_destination = work.current_segments ? *work.current_segments ^ 1U : 0U;
    bind(gather, 0x5c8, read_segments.range());
    bind(gather, 0x5cc, work.segment_maps[segment_destination].range());
    bind(gather, 0x5dc, work.filter.range());
    const auto bind_picture = [&](unsigned slot, const Output &source) {
        const auto &mapping = source.picture.map;
        bind(gather, 0x430 + slot * 4, mapping.range(0, source.layout.luma_size()), sector);
        bind(gather, 0x474 + slot * 4, mapping.range(source.layout.uv_offset, source.layout.chroma_size()), sector);
    };
    bind_picture(3, *output);
    for (unsigned ref = 0; ref < references.size(); ++ref)
        bind_picture(ref, frame.is_intra() ? *output : *references[ref]);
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
    // Keep every DMA allocation alive until a verified completion.
    if (replacement)
        work_ = std::move(replacement);
    pending_ = std::move(output);
    NvdecStatus report{};
    try {
        if (device_->ioctl()(DRM_IOCTL_TEGRA_CHANNEL_SUBMIT, &submit) < 0)
            throw std::system_error(errno, std::generic_category(), "submit NVDEC VP9 picture");
        if (!sync_.wait(submit.syncpt.value, std::chrono::seconds(2)))
            throw std::runtime_error("NVDEC VP9 picture completion timed out");
        const auto status = work.status.pixels->map_cpu();
        report = NvdecStatus::read(status.data());
        report.require_writeback();
    } catch (...) {
        for (auto &reservation : reference_uses)
            reservation.poison();
        throw;
    }
    const auto intra = report.intra_blocks;
    const auto inter = report.inter_blocks;
    try {
        const auto blocks = std::uint64_t(intra) + inter;
        const auto visible_blocks = ((geometry.width + 7) / 8) * ((geometry.height + 7) / 8);
        if (report.failed() || (frame.is_intra() && inter) ||
            blocks < visible_blocks || blocks > geometry.sb_count * 64)
            throw std::runtime_error("invalid NVDEC VP9 picture status: error=" + std::to_string(report.error) +
                                     " mb_errors=" + std::to_string(report.macroblock_errors) +
                                     " slice_error=" + std::to_string(report.slice_error) +
                                     " cycles=" + std::to_string(report.cycles) +
                                     " intra=" + std::to_string(intra) + " inter=" + std::to_string(inter));
        if (!frame.frame_parallel && frame.refresh_context) {
            Vp9EntropyCounts counts;
            const auto mapped = work.counters.pixels->map_cpu();
            std::copy_n(mapped.data(), counts.size(), counts.data());
            state.contexts.commit(frame, probabilities, &counts);
        } else {
            state.contexts.commit(frame, probabilities);
        }
    } catch (...) {
        // The completed job wrote status. Drop the broken prediction chain and let a
        // new independent intra picture allocate clean scratch.
        pending_.reset();
        work_.reset();
        state = {};
        throw;
    }
    work.motion_destination ^= 1U;
    if (frame.segmented && frame.segment_map)
        work.current_segments = segment_destination;
    else if (reset_segments)
        work.current_segments.reset();
    for (unsigned slot = 0; slot < state.pictures.size(); ++slot)
        if (frame.refresh_refs & (1U << slot)) {
            state.geometry[slot] = vp9_reference_geometry(frame);
            state.pictures[slot] = pending_;
        }
    state.previous = std::move(frame);
    auto decoded = std::move(pending_);
    return {decoded->picture.pixels, layout, intra, inter};
}

}  // namespace tegra
