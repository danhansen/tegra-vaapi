#include "nvenc_vp9.hpp"
#include "vp9_header.hpp"
#include "vp9_probability.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <stdexcept>
#include <system_error>

namespace tegra {
namespace {

constexpr unsigned page = 4096;
constexpr unsigned plane_alignment = 128 * 1024;
constexpr unsigned read = DRM_TEGRA_CHANNEL_MAP_READ;
constexpr unsigned rw = DRM_TEGRA_CHANNEL_MAP_READ_WRITE;
constexpr unsigned sector = DRM_TEGRA_SUBMIT_RELOC_SECTOR_LAYOUT;

unsigned align(unsigned value, unsigned multiple)
{
    return (value + multiple - 1) & ~(multiple - 1);
}

unsigned ceil_log2(unsigned value)
{
    unsigned bits = 0;
    for (unsigned n = value - 1; n; n >>= 1)
        ++bits;
    return bits;
}

struct Geometry {
    unsigned width, height, sb, luma, chroma, capacity, history, motion, me;
};

Geometry geometry(unsigned width, unsigned height)
{
    if (!NvencVp9::supports_extent(width, height))
        throw std::invalid_argument("unqualified Xavier VP9 encode dimensions");
    const unsigned w = align(width, 64), h = align(height, 64);
    const auto mb_rows_with_border = h / 16 + 1;
    return {w, h, w * h / 4096, align(w * h, plane_alignment), align(w * h / 2, plane_alignment),
            3 * w * h, 192 * (w / 16) * mb_rows_with_border, align(w * mb_rows_with_border, page),
            align(align(w / 16 + 1, 16) * mb_rows_with_border, page)};
}

void put(NvencVp9Setup &setup, unsigned offset, unsigned value)
{
    for (unsigned i = 0; i < 4; ++i)
        setup[offset + i] = static_cast<std::byte>(value >> (i * 8));
}

unsigned word(const std::byte *data, unsigned offset)
{
    unsigned value = 0;
    for (unsigned i = 0; i < 4; ++i)
        value |= std::to_integer<unsigned>(data[offset + i]) << (i * 8);
    return value;
}

struct Buffer {
    std::shared_ptr<GemBuffer> pixels;
    ChannelMapping mapping;

    Buffer(const std::shared_ptr<const DrmDevice> &device, const std::shared_ptr<EngineChannel> &channel,
           std::size_t bytes, unsigned permissions = rw)
        : pixels(std::make_shared<GemBuffer>(device, bytes)), mapping(channel, pixels, permissions) {}

    BufferRange range() const { return mapping.range(0, pixels->size()); }
};

// NVENC GOB height is two. The sector-layout relocation selects XBAR
// order, so replicate padding in that byte order before the next picture.
std::size_t tiled_offset(unsigned pitch, unsigned x, unsigned y)
{
    const auto block = std::size_t(y / 16) * pitch * 16 + (x / 64) * 1024;
    const auto gob = ((y / 8) % 2) * 512;
    const auto sector = ((x / 32) % 2) * 256 + ((y / 4) % 2) * 128 + ((x / 16) % 2) * 64;
    return block + gob + sector + (y % 4) * 16 + x % 16;
}

void pad_reference_edge(const Buffer &buffer, unsigned pitch, unsigned width,
                        unsigned height, unsigned sample_bytes)
{
    if (width == pitch)
        return;
    auto map = buffer.pixels->map_cpu();
    auto *data = map.data();
    for (unsigned row = 0; row < height; ++row)
        for (unsigned column = width; column < pitch; ++column) {
            const auto last = width - sample_bytes + column % sample_bytes;
            data[tiled_offset(pitch, column, row)] = data[tiled_offset(pitch, last, row)];
        }
    map.finish();
}

void method(Gather &gather, unsigned address, unsigned value)
{
    gather.append(0x10100002);
    gather.append(address / 4);
    gather.append(value);
}

void bind(Gather &gather, unsigned address, BufferRange range, unsigned flags = 0)
{
    gather.append(0x10100002);
    gather.append(address / 4);
    gather.address(0, range, 8, flags);
}

}  // namespace

static NvencVp9Setup picture_setup(unsigned width, unsigned height, unsigned frame_index, unsigned filter, unsigned qindex, unsigned sharpness)
{
    if (!qindex || qindex > 255 || filter > 63 || sharpness > 7)
        throw std::invalid_argument("invalid VP9 Q index or filter level");
    const auto g = geometry(width, height);
    NvencVp9Setup data{};
    put(data, 0, 0xc5b70006);
    const auto extent = (g.width - 1) | ((g.height - 1) << 16);
    for (const unsigned offset : {0x04, 0x24, 0x44}) {
        put(data, offset, extent);
        put(data, offset + 4, g.width | (g.width << 16));
        put(data, offset + 28, offset == 0x24 ? 0x802 : 2);
    }
    // Fixed progressive Profile 0 tools and the first-picture rate model.
    constexpr std::pair<unsigned, unsigned> controls[] = {
        {0x64, 0x020f6421}, {0x6c, 0x04400000},
        {0x74, 0x1a501f60}, {0x78, 0xffff0a01}, {0x7c, 0xff}, {0x80, 307}, {0x88, 256},
        {0x8c, 24 << 8}, {0x90, 10737408}, {0x94, 10737408}, {0x98, 4000000}, {0x9c, 30},
        {0x15c, 4}, {0x164, 0x400}, {0x168, 0x700}, {0x16c, 0x500}, {0x170, 0x600},
        {0x188, 0xffffffff}, {0x18c, 0xffffffff}, {0x190, 256}, {0x194, 0x101300}, {0x1a0, 1},
        {0x1c4, 1}, {0x288, 0x800}, {0x2a0, 8}, {0x2a4, 0xffffff00}, {0x2a8, 0xffffffff},
        {0x314, 16}, {0x31c, 2560}, {0x404, 0xcc0304},
    };
    for (const auto &field : controls)
        put(data, field.first, field.second);
    put(data, 0xa0, (10737408 / 160) / g.sb);
    put(data, 0xa8, 10416 / g.sb);
    std::fill(data.begin() + 0xbc, data.begin() + 0x154, std::byte{0xff});
    put(data, 0x174, g.history);
    put(data, 0x178, g.capacity);
    put(data, 0x180, 0xffc0c7 | (ceil_log2(4 * g.sb) << 8));
    put(data, 0x2c4, 0x10000000 | ((height / 8) << 16) | align(width, 4));
    put(data, 0x2d8, filter);
    const unsigned filter_flags = (sharpness << 1) | (filter > 32 ? 16U : 0);
    put(data, 0x2e4, filter_flags << 16); // Sharpness and baselevel_gt32 at byte 0x2e6.
    put(data, 0x2e8, 0x20202000 | qindex);
    put(data, 0x2ec, 0x20202020);
    for (unsigned offset = 0x2f4; offset <= 0x310; offset += 4)
        put(data, offset, 0x78da);
    put(data, 0x324, g.capacity);
    put(data, 0x328, align(320 * g.sb, 256));
    put(data, 0x32c, 1024 * g.sb);
    put(data, 0x330, 1024 * g.sb);
    // The slice field uses quarter-scale QP. The quant table keeps the full Q index.
    put(data, 0x400, ((qindex & ~3U) << 17) | (4 * g.sb));
    // Xavier stores this superblock-derived count in a packed 14-bit field.
    put(data, 0xa00, ((12 * g.sb) & 0x3fffU) << 16);

    // Key-picture search, mode decision and quantization table controls.
    constexpr std::pair<unsigned, unsigned> tables[] = {
        {0x504, 0xffffffff}, {0x508, 0xffffffff}, {0x50c, 0xffffffff}, {0x510, 0xffffffff},
        {0x518, 0x3fffffff}, {0x51c, 0x0e00060f}, {0x520, 0x701f},
        {0x54c, 0x283a0000}, {0x55c, 0x11111000}, {0x600, 0xaaff056b},
        {0x604, 0x000fffaa}, {0x608, 0x000f0f0f}, {0x700, 0x00074002},
        {0x70c, 0x280}, {0x714, 0xa9000000}, {0x72c, 0x3c3c0089},
        {0x730, 0x89003c3c}, {0x734, 3}, {0x75c, 0x1c080800},
        {0x760, 0x808}, {0x790, 0x07fe0000}, {0x794, 0x06000649}, {0x798, 0x46880000},
    };
    for (const auto &field : tables)
        put(data, field.first, field.second);
    if (frame_index) {
        put(data, 0xbc, 0xffffff01); // One reference at a distance of one picture.
        put(data, 0xcc, 0xffff0100);
        put(data, 0x15c, (frame_index << 16) | 4);
        put(data, 0x180, 0xffc0c4 | (ceil_log2(4 * g.sb) << 8));
        put(data, 0x194, 0x100101);
        put(data, 0x2b4, 1);
        put(data, 0x2c4, word(data.data(), 0x2c4) | (1U << 27));
        put(data, 0x404, 0xcc0300);
    }
    return data;
}

NvencVp9Setup nvenc_vp9_key_setup(unsigned width, unsigned height, unsigned qindex)
{
    return picture_setup(width, height, 0, 7, qindex, 0);
}

struct NvencVp9::Workspace {
    struct Reconstruction {
        Buffer y, uv;
        Reconstruction(const std::shared_ptr<const DrmDevice> &device,
                       const std::shared_ptr<EngineChannel> &channel, const Geometry &g)
            : y(device, channel, g.luma), uv(device, channel, g.chroma) {}
    };

    const unsigned width, height;
    const Geometry geom;
    std::shared_ptr<EngineChannel> channel;
    Syncpoint sync;
    NvencInputSlots<Buffer> inputs;
    Buffer input, setup, status, rate, packet, history;
    Buffer aux_y, aux_uv, motion_a, motion_b, counters, probabilities;
    Buffer edge, segments_a, segments_b, mode_data, me_a, me_b;
    std::unique_ptr<Reconstruction> previous, pending;
    unsigned index = 0;
    bool failed = false;

    Workspace(const std::shared_ptr<const DrmDevice> &device, unsigned visible_width, unsigned visible_height,
              const std::shared_ptr<CodecPlacement> &placement)
        : width(visible_width), height(visible_height), geom(geometry(width, height)),
          channel(EngineChannel::open_nvenc(device, placement)), sync(device->ioctl()),
          input(device, channel, geom.luma + geom.chroma, read),
          setup(device, channel, page, read), status(device, channel, page), rate(device, channel, page),
          packet(device, channel, align(geom.capacity, page)), history(device, channel, align(geom.history, page)),
          aux_y(device, channel, geom.luma), aux_uv(device, channel, align(2 * geom.width * geom.height, plane_alignment)),
          motion_a(device, channel, geom.motion), motion_b(device, channel, geom.motion),
          counters(device, channel, 16384), probabilities(device, channel, page, read),
          edge(device, channel, align(320 * geom.sb, page)),
          segments_a(device, channel, 1024 * geom.sb), segments_b(device, channel, 1024 * geom.sb),
          mode_data(device, channel, align(5376 * geom.sb, page)), me_a(device, channel, geom.me), me_b(device, channel, geom.me)
    {
        if (sync.id() >= 1024)
            throw std::invalid_argument("incompatible Xavier VP9 encode syncpoint");
        initialize_input(input);
    }

    void initialize_input(Buffer &slot) const
    {
        const auto mapped = slot.pixels->map_cpu();
        std::fill_n(mapped.data(), geom.luma, std::byte{16});
        std::fill_n(mapped.data() + geom.luma, geom.chroma, std::byte{128});
    }
};

NvencVp9::NvencVp9(std::shared_ptr<const DrmDevice> device, std::shared_ptr<CodecPlacement> placement)
    : device_(std::move(device)), placement_(placement ? std::move(placement) : std::make_shared<CodecPlacement>()) {}
NvencVp9::~NvencVp9() = default;

bool NvencVp9::supports_extent(unsigned width, unsigned height)
{
    return width >= min_width && width <= max_width && height >= min_height && height <= max_height &&
           (width | height) % 2 == 0;
}

NvencVp9Picture NvencVp9::encode_keyframe(Vic42 &vic, std::shared_ptr<GemBuffer> source,
                                        Nv12Layout source_layout, unsigned filter, unsigned qindex, unsigned sharpness)
{
    return encode(vic, std::move(source), source_layout, filter, qindex, sharpness, true);
}

NvencVp9Picture NvencVp9::encode_inter(Vic42 &vic, std::shared_ptr<GemBuffer> source,
                                     Nv12Layout source_layout, unsigned filter, unsigned qindex, unsigned sharpness, const NvencInputPipeline *pipeline)
{
    return encode(vic, std::move(source), source_layout, filter, qindex, sharpness, false, pipeline);
}

NvencVp9Picture NvencVp9::encode(Vic42 &vic, std::shared_ptr<GemBuffer> source,
                               Nv12Layout source_layout, unsigned filter, unsigned qindex, unsigned sharpness, bool key, const NvencInputPipeline *pipeline)
{
    const auto width = source_layout.width, height = source_layout.height;
    if (!qindex || qindex > 255 || filter > 63 || sharpness > 7)
        throw std::invalid_argument("invalid VP9 Q index or filter level");
    std::lock_guard lock(mutex_);
    if (key) {
        work_.reset();
        work_ = std::make_unique<Workspace>(device_, width, height, placement_);
    } else if (!work_ || work_->failed || !work_->previous || work_->width != width ||
               work_->height != height || work_->index > 255) {
        throw std::invalid_argument("VP9 inter frame requires a current reference chain");
    }
    auto &w = *work_;
    const auto &g = w.geom;
    // VIC covers the visible rectangle. Keep the full backing for padded reads.
    const BlockLinear420 upload{width, height, g.width, 1, g.luma, false};
    auto *prepared = w.inputs.take(pipeline, source);
    auto &input = prepared ? *prepared : w.input;
    if (!prepared)
        vic.tile_420(std::move(source), source_layout, input.pixels, upload);
    auto reconstruction = std::make_unique<Workspace::Reconstruction>(device_, w.channel, g);
    {
        const auto data = picture_setup(width, height, w.index, filter, qindex, sharpness);
        const auto setup_map = w.setup.pixels->map_cpu();
        std::copy(data.begin(), data.end(), setup_map.data());
        const auto probs = vp9_xavier_encode_probabilities(key);
        const auto probability_map = w.probabilities.pixels->map_cpu();
        std::copy(probs.begin(), probs.end(), probability_map.data());
        const auto status = w.status.pixels->map_cpu();
        std::fill_n(status.data(), 64, std::byte{0});
    }

    Gather gather(88);
    method(gather, 0x700, 0x1103);
    method(gather, 0x704, w.index);
    method(gather, 0x200, 4);
    bind(gather, 0x710, w.setup.range());
    bind(gather, 0x718, w.status.range());
    bind(gather, 0x724, w.rate.range());
    bind(gather, 0x71c, w.packet.range());
    bind(gather, 0x720, w.history.range());
    bind(gather, 0x734, input.mapping.range(0, g.luma), sector);
    const auto input_uv = input.mapping.range(g.luma, g.chroma);
    bind(gather, 0x740, input_uv, sector);
    bind(gather, 0x744, input_uv, sector);
    const bool odd = w.index & 1;
    if (!key) {
        bind(gather, 0x738, (odd ? w.me_a : w.me_b).range());
        bind(gather, 0x73c, (odd ? w.me_b : w.me_a).range());
        bind(gather, 0x500, w.previous->y.range(), sector);
        bind(gather, 0x518, w.previous->uv.range(), sector);
    }
    bind(gather, 0x730, reconstruction->y.range(), sector);
    bind(gather, 0x74c, reconstruction->uv.range(), sector);
    bind(gather, 0x52c, (odd ? w.motion_b : w.motion_a).range());
    bind(gather, 0x530, (odd ? w.motion_a : w.motion_b).range());
    bind(gather, 0x544, w.aux_y.range(), sector);
    bind(gather, 0x548, w.aux_uv.range(), sector);
    bind(gather, 0x524, w.counters.range());
    bind(gather, 0x528, w.probabilities.range());
    bind(gather, 0x534, w.edge.range());
    bind(gather, 0x538, w.segments_a.range());
    bind(gather, 0x53c, w.segments_b.range());
    bind(gather, 0x750, w.mode_data.range());
    method(gather, 0x300, 0x100);
    gather.append(0x20000001);
    gather.append((1U << 10) | w.sync.id());

    drm_tegra_submit_cmd command{};
    command.type = DRM_TEGRA_SUBMIT_CMD_GATHER_UPTR;
    command.gather_uptr.words = gather.words().size();
    drm_tegra_channel_submit submit{};
    submit.context = w.channel->channel().id();
    submit.num_bufs = gather.relocations().size();
    submit.num_cmds = 1;
    submit.gather_data_words = command.gather_uptr.words;
    submit.bufs_ptr = reinterpret_cast<std::uintptr_t>(gather.relocations().data());
    submit.cmds_ptr = reinterpret_cast<std::uintptr_t>(&command);
    submit.gather_data_ptr = reinterpret_cast<std::uintptr_t>(gather.words().data());
    submit.syncpt.id = w.sync.id();
    submit.syncpt.increments = 1;
    std::optional<BackingAccess::Reservation> reference_y, reference_uv;
    if (w.previous) {
        reference_y.emplace(w.previous->y.pixels->access_.reserve());
        reference_uv.emplace(w.previous->uv.pixels->access_.reserve());
    }
    w.failed = true;
    const auto next = select_nvenc_input(pipeline);
    w.pending = std::move(reconstruction);
    try {
        if (device_->ioctl()(DRM_IOCTL_TEGRA_CHANNEL_SUBMIT, &submit) < 0)
            throw std::system_error(errno, std::generic_category(), "submit VP9 NVENC picture");
        w.inputs.prepare(next, w.input, input, [&] {
            auto spare = std::make_unique<Buffer>(device_, w.channel, g.luma + g.chroma, read);
            w.initialize_input(*spare);
            return spare;
        }, [&](Buffer &dest) {
            vic.tile_420(next.linear, next.layout, dest.pixels, upload);
        });
        if (!w.sync.wait(submit.syncpt.value, std::chrono::seconds(2)))
            throw std::runtime_error("VP9 NVENC picture timed out");
    } catch (...) {
        if (reference_y) {
            reference_y->poison();
            reference_uv->poison();
        }
        throw;
    }

    auto report = w.status.pixels->map_cpu(GemBuffer::CpuAccess::read);
    const auto length = word(report.data(), 8);
    const auto type = word(report.data(), 16);
    if (word(report.data(), 0) != w.index || word(report.data(), 4) != 2 ||
        (type & 0xffff) != (key ? 0U : 1U) || type >> 16 != qindex / 4 ||
        !length || length > g.capacity - 4)
        throw std::runtime_error("invalid VP9 completion record");
    report.finish();
    auto coded = w.packet.pixels->map_cpu(GemBuffer::CpuAccess::read);
    if (word(coded.data(), 0))
        throw std::runtime_error("unexpected VP9 tile prefix");
    const std::vector<std::byte> tile(coded.data() + 4, coded.data() + 4 + length);
    coded.finish();
    auto bytes = key ? vp9_xavier_key_frame(width, height, qindex, filter, tile, sharpness)
                     : vp9_xavier_inter_frame(width, height, qindex, filter, tile, sharpness);
    pad_reference_edge(w.pending->y, g.width, width, height, 1);
    pad_reference_edge(w.pending->uv, g.width, width, height / 2, 2);
    w.previous = std::move(w.pending);
    ++w.index;
    w.failed = false;
    return {std::move(bytes), w.previous->y.pixels, w.previous->uv.pixels,
            {g.width, g.height, g.width, 1, 0, false}};
}

}  // namespace tegra
