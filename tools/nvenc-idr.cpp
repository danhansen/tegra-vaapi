// First direct Tegra194 NVENC qualification using the public C5B7 ABI.
// The fixture is a 320x240 Main-profile IDR with constant NV12 planes.
#include "gem.hpp"
#include "h264_headers.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>

namespace {

constexpr unsigned width = 320;
constexpr unsigned height = 240;
constexpr unsigned qp = 25;
constexpr unsigned packet_capacity = width * height * 3;
constexpr unsigned macroblocks = (width / 16) * (height / 16);
constexpr auto read = DRM_TEGRA_CHANNEL_MAP_READ;
constexpr auto write = DRM_TEGRA_CHANNEL_MAP_READ_WRITE;
constexpr auto sector = DRM_TEGRA_SUBMIT_RELOC_SECTOR_LAYOUT;

struct Buffer {
    std::shared_ptr<tegra::GemBuffer> backing;
    tegra::ChannelMapping mapping;

    Buffer(const std::shared_ptr<const tegra::DrmDevice> &device,
           const std::shared_ptr<const tegra::EngineChannel> &channel,
           std::size_t bytes, unsigned access)
        : backing(std::make_shared<tegra::GemBuffer>(device, bytes)),
          mapping(channel, backing, access) {}

    void fill(std::byte value)
    {
        const auto cpu = backing->map_cpu();
        std::fill_n(cpu.data(), backing->size(), value);
    }
};

void set_le(std::byte *bytes, unsigned offset, unsigned value)
{
    for (unsigned i = 0; i < 4; ++i)
        bytes[offset + i] = static_cast<std::byte>(value >> (i * 8));
}

unsigned get_le(const std::byte *bytes, unsigned offset)
{
    unsigned value = 0;
    for (unsigned i = 0; i < 4; ++i)
        value |= std::to_integer<unsigned>(bytes[offset + i]) << (i * 8);
    return value;
}

void set_u16(std::byte *bytes, unsigned offset, unsigned value)
{
    bytes[offset] = static_cast<std::byte>(value);
    bytes[offset + 1] = static_cast<std::byte>(value >> 8);
}

void make_intra_tables(std::byte *data, unsigned me, unsigned md, unsigned quant)
{
    // Documented C5B7 ME controls with the measured Xavier one-picture policy.
    // These enable the default refinement and integer search hints.
    set_le(data, me, 0x00074002);
    set_le(data, me + 4, 0x0c004001);
    for (unsigned i = 0; i < 4; ++i)
        set_le(data, me + 8 + i * 4, std::array{0x03fc1ffcU, 0x281a0280U, 1U, 0xa0c00000U}[i]);
    for (unsigned i = 0; i < 4; ++i) {
        const auto stamp = me + 44 + i * 12;
        set_le(data, stamp, i == 3 ? 0xff1e0c0c : 0xff0c0c00);
        set_le(data, stamp + 4, i == 3 ? 0x0c0c1e : 0x0c0c);
        set_le(data, stamp + 8, 3);
    }
    set_le(data, me + 144, 0x07fe0000);
    set_le(data, me + 148, 0x06005694);
    set_le(data, me + 152, 0x46880000);

    set_le(data, md + 4, 0x1ff | (0x1ffU << 9) | (0xfU << 18) | (0xfU << 22));
    set_le(data, md + 8, 0x7f | (0xfU << 8) | (0xfU << 16) | (0xeU << 24));
    set_le(data, md + 36, 0x00040018);
    set_le(data, md + 48, 0xffff0000);
    set_le(data, md + 52, 0x1ce2ffff);
    set_le(data, md + 56, 0xa4c80000);
    set_le(data, md + 60, 0x21);

    // Quantization run vectors, plane thresholds and transform dead zones.
    set_le(data, quant, 0xaaff056b);
    set_le(data, quant + 4, 0x000fffaa);
    set_le(data, quant + 8, 0x000f0f0f);
    constexpr std::array luma4x4_intra{
        0x3ffU, 0x36eU, 0x334U, 0x2aaU, 0x36eU, 0x334U, 0x2aaU, 0x200U,
        0x334U, 0x2aaU, 0x200U, 0x19aU, 0x2aaU, 0x200U, 0x19aU, 0x19aU,
    };
    constexpr std::array luma4x4_inter{
        0x2aaU, 0x24aU, 0x222U, 0x1c8U, 0x24aU, 0x222U, 0x1c8U, 0x156U,
        0x222U, 0x1c8U, 0x156U, 0x124U, 0x1c8U, 0x156U, 0x124U, 0x112U,
    };
    for (unsigned i = 0; i < 16; ++i) {
        set_u16(data, quant + 16 + i * 2, luma4x4_intra[i]);
        set_u16(data, quant + 48 + i * 2, luma4x4_inter[i]);
        set_u16(data, quant + 84 + i * 2, 0x2aa);
        set_u16(data, quant + 116 + i * 2, 0x156);
    }
    set_u16(data, quant + 80, 0x2aa);
    set_u16(data, quant + 82, 0x156);
}

void make_setup(Buffer &config, unsigned history, unsigned packet)
{
    const auto cpu = config.backing->map_cpu();
    auto *data = cpu.data();
    std::fill_n(data, config.backing->size(), std::byte{0});
    set_le(data, 0, 0xc5b70006); // NVENC 7.0 picture ABI.
    for (const unsigned surface : {0x04, 0x24, 0x44}) {
        set_le(data, surface, (width - 1) | ((height - 1) << 16));
        set_le(data, surface + 4, width | (width << 16));
        set_le(data, surface + 28, 2); // Xavier GOB layout from the reference trace.
    }
    // Main, 4:2:0, POC type 0, 8-bit POC and progressive pictures.
    set_le(data, 0x64, 77 | (1U << 16) | (4U << 20) | (4U << 24) | (1U << 28));
    set_le(data, 0x68, (1U << 8) | (3U << 9)); // CABAC, four default L0 entries.
    set_le(data, 0x6c, 1U << 6); // Deblocking control is present.
    // Constant QP uses the I entry of the public PPS/RC controls.
    set_le(data, 0x70, 2 | (28U << 8) | (30U << 16) | (qp << 24));
    set_le(data, 0x74, 51U << 24);
    set_le(data, 0x78, 0x03063333);
    set_le(data, 0x7c, 286);
    set_le(data, 0x80, 307);
    set_le(data, 0x84, 256);
    set_le(data, 0x88, 24U << 8);
    set_le(data, 0x8c, 2'560'000);
    set_le(data, 0x90, 2'560'000);
    set_le(data, 0x94, 1'000'000);
    set_le(data, 0xa0, 8);
    set_le(data, 0xa4, 7);
    set_le(data, 0xa8, 0x6aa);
    set_le(data, 0xb0, 0x8a);
    set_le(data, 0xb8, 0x10000);
    set_le(data, 0xbc, 0x10200);

    constexpr unsigned me_table = 0x200;
    constexpr unsigned md_table = 0x300;
    constexpr unsigned slice_table = 0x400;
    constexpr unsigned quant_table = 0x1400;
    std::fill_n(data + 0xc8, 16, std::byte{0xfe});  // Empty reference lists.
    std::fill_n(data + 0xd8, 144, std::byte{0xff}); // Unused temporal distances and scales.
    set_le(data, 0x170, macroblocks);
    set_le(data, 0x18c, slice_table);
    set_le(data, 0x190, me_table);
    set_le(data, 0x194, md_table);
    set_le(data, 0x198, quant_table);
    set_le(data, 0x19c, history);
    set_le(data, 0x1a0, packet);
    set_le(data, 0x1a8, (3U << 2) | (1U << 4) | (1U << 7)); // IDR, reference, CABAC zero word.
    set_le(data, 0x1b4, 128); // Slice status follows the picture status.

    make_intra_tables(data, me_table, md_table, quant_table);
    set_le(data, slice_table, macroblocks | (qp << 19));
    set_le(data, slice_table + 8, (1U << 8) | (51U << 16));
}

void method(tegra::Gather &gather, unsigned reg, unsigned value)
{
    gather.append(0x10100002);
    gather.append(reg / 4);
    gather.append(value);
}

void address(tegra::Gather &gather, unsigned reg, const Buffer &buffer, unsigned flags = 0)
{
    gather.append(0x10100002);
    gather.append(reg / 4);
    gather.address(0, buffer.mapping.range(0, buffer.backing->size()), 8, flags);
}

void read_reference_setup(Buffer &config, const char *filename)
{
    std::ifstream input(filename, std::ios::binary);
    auto cpu = config.backing->map_cpu();
    const auto size = config.backing->size();
    input.read(reinterpret_cast<char *>(cpu.data()), size);
    if (!input || input.peek() != std::char_traits<char>::eof())
        throw std::invalid_argument("reference must contain exactly one Xavier IDR setup");
    const auto *data = cpu.data();
    if (get_le(data, 0) != 0xc5b70006 ||
        get_le(data, 4) != ((width - 1) | ((height - 1) << 16)) ||
        get_le(data, 0x19c) != 7680 || get_le(data, 0x1a0) != packet_capacity ||
        get_le(data, 0x18c) != 0x400 || get_le(data, 0x190) != 0x200 ||
        get_le(data, 0x194) != 0x300 || get_le(data, 0x198) != 0x1400 ||
        get_le(data, 0x1a8) != 0x9c)
        throw std::invalid_argument("reference setup does not match the synthetic IDR capture");
}

void encode(const char *node, const char *output, const char *reference, bool reference_cqp)
{
    const auto device = std::make_shared<tegra::DrmDevice>(node);
    const auto channel = std::make_shared<tegra::EngineChannel>(device, 0x21);
    if (channel->channel().version() != 0x19 ||
        !(channel->channel().capabilities() & DRM_TEGRA_CHANNEL_CAP_CACHE_COHERENT))
        throw std::runtime_error("NVENC channel does not match the qualified Xavier ABI");
    const tegra::Syncpoint sync(device->ioctl());
    if (sync.id() >= (1U << 10))
        throw std::runtime_error("NVENC syncpoint ID is out of range");

    Buffer config(device, channel, 8192, reference ? write : read);
    Buffer status(device, channel, 4096, write);
    Buffer packet(device, channel, 233472, write);
    Buffer history(device, channel, 8192, write);
    Buffer rate_control(device, channel, 4096, write);
    Buffer colocated(device, channel, 20480, write);
    Buffer in_y(device, channel, 131072, reference ? write : read);
    Buffer in_uv(device, channel, 131072, reference ? write : read);
    Buffer rec_y(device, channel, 131072, write);
    Buffer rec_uv(device, channel, 131072, write);
    in_y.fill(std::byte{96});
    {
        const auto uv = in_uv.backing->map_cpu();
        for (std::size_t i = 0; i < in_uv.backing->size(); i += 2) {
            uv.data()[i] = std::byte{88};
            uv.data()[i + 1] = std::byte{160};
        }
    }
    status.fill(std::byte{0});
    if (reference)
        read_reference_setup(config, reference);
    else
        make_setup(config, 7680, packet_capacity);

    tegra::Gather gather(64);
    constexpr unsigned const_qp_control = 3 | (1U << 8) | (1U << 11) | (1U << 12);
    method(gather, 0x700, reference && !reference_cqp ? 0x12001903 : const_qp_control);
    method(gather, 0x704, 0);
    method(gather, 0x200, 1);
    address(gather, 0x710, config);
    address(gather, 0x718, status);
    address(gather, 0x71c, packet);
    address(gather, 0x720, history);
    address(gather, 0x724, rate_control);
    address(gather, 0x734, in_y, sector);
    address(gather, 0x740, in_uv, sector);
    address(gather, 0x744, in_uv, sector);
    address(gather, 0x72c, colocated);
    address(gather, 0x730, rec_y, sector);
    address(gather, 0x74c, rec_uv, sector);
    method(gather, 0x300, 0x100);
    gather.append(0x20000001);
    gather.append((1U << 10) | sync.id());

    drm_tegra_submit_cmd command{};
    command.type = DRM_TEGRA_SUBMIT_CMD_GATHER_UPTR;
    command.gather_uptr.words = gather.words().size();
    drm_tegra_channel_submit submit{};
    submit.context = channel->channel().id();
    submit.num_bufs = gather.relocations().size();
    submit.num_cmds = 1;
    submit.gather_data_words = command.gather_uptr.words;
    submit.bufs_ptr = reinterpret_cast<std::uintptr_t>(gather.relocations().data());
    submit.cmds_ptr = reinterpret_cast<std::uintptr_t>(&command);
    submit.gather_data_ptr = reinterpret_cast<std::uintptr_t>(gather.words().data());
    submit.syncpt.id = sync.id();
    submit.syncpt.increments = 1;
    if (device->ioctl()(DRM_IOCTL_TEGRA_CHANNEL_SUBMIT, &submit) < 0)
        throw std::system_error(errno, std::generic_category(), "submit NVENC IDR");
    if (!sync.wait(submit.syncpt.value, std::chrono::seconds(2)))
        throw std::runtime_error("NVENC IDR timed out");

    const auto report = status.backing->map_cpu();
    const auto index = get_le(report.data(), 0);
    const auto code = get_le(report.data(), 4);
    const auto bits = get_le(report.data(), 8);
    const auto type_and_slices = get_le(report.data(), 16);
    const auto start = get_le(report.data(), 32);
    const auto end = get_le(report.data(), 36);
    std::cout << "NVENC index=" << index << " status=" << code
              << " bits=" << bits << " pic_type=" << (type_and_slices & 0xffff)
              << " slices=" << (type_and_slices >> 16)
              << " start=" << start << " end=" << end << '\n';
    // Tegra194's reference runs report low status word 2 for valid output.
    if (index || (code != 0 && code != 2) || type_and_slices != 0x10003 ||
        bits % 8 || bits / 8 < 5 || start || end != bits / 8 || end > packet_capacity)
        throw std::runtime_error("invalid first NVENC packet status");

    const auto payload = packet.backing->map_cpu();
    const auto *data = reinterpret_cast<const unsigned char *>(payload.data());
    const unsigned prefix = data[0] == 0 && data[1] == 0 && data[2] == 0 && data[3] == 1 ? 4 : 3;
    if ((prefix == 3 && (data[0] != 0 || data[1] != 0 || data[2] != 1)) ||
        end <= prefix + 1 || (data[prefix] & 0x9f) != 5 || !(data[prefix] & 0x60))
        throw std::runtime_error("NVENC packet is missing an Annex B IDR slice");
    const auto headers = tegra::h264_main_headers({width, height, 21, 8, 8, 4, 4});
    std::ofstream stream(output, std::ios::binary);
    stream.write(reinterpret_cast<const char *>(headers.data()), headers.size());
    stream.write(reinterpret_cast<const char *>(data), end);
    stream.close();
    if (!stream)
        throw std::runtime_error("could not save first NVENC packet");
}

}  // namespace

int main(int argc, char **argv)
{
    const bool reference_cqp = argc == 5 && std::string_view(argv[4]) == "--constant-qp";
    if (argc != 3 && argc != 4 && !reference_cqp) {
        std::cerr << "usage: " << argv[0]
                  << " RENDER_NODE OUTPUT.264 [PINNED_REFERENCE_SETUP [--constant-qp]]\n";
        return 2;
    }
    try {
        encode(argv[1], argv[2], argc >= 4 ? argv[3] : nullptr, reference_cqp);
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
