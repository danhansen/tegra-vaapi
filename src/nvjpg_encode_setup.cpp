#include "nvjpg_encode_setup.hpp"

#include <algorithm>
#include <stdexcept>

namespace tegra {
namespace {

#include "jpeg_annex_k.inc"

struct Huffman {
    unsigned marker_id, setup_offset;
    const std::array<unsigned char, 16> &counts;
    const unsigned char *symbols;
    std::size_t size;
};

constexpr std::array tables{
    Huffman{0x00, 0x034, dc_luma_counts, dc_luma_symbols.data(), dc_luma_symbols.size()},
    Huffman{0x10, 0x064, ac_luma_counts, ac_luma_symbols.data(), ac_luma_symbols.size()},
    Huffman{0x01, 0x464, dc_chroma_counts, dc_chroma_symbols.data(), dc_chroma_symbols.size()},
    Huffman{0x11, 0x494, ac_chroma_counts, ac_chroma_symbols.data(), ac_chroma_symbols.size()},
};

void check_dimensions(unsigned width, unsigned height)
{
    if (!width || !height || width > 4096 || height > 4096 || (width | height) % 2)
        throw std::invalid_argument("invalid NVJPG 4:2:0 dimensions");
}

unsigned align16(unsigned value)
{
    return (value + 15) & ~15U;
}

std::array<std::array<unsigned, 64>, 2> quantization(unsigned quality)
{
    if (!quality || quality > 100)
        throw std::invalid_argument("JPEG quality must be between 1 and 100");
    const auto scale = quality < 50 ? 5000 / quality : 200 - 2 * quality;
    std::array<std::array<unsigned, 64>, 2> out{};
    for (unsigned i = 0; i < 64; ++i) {
        out[0][i] = std::clamp((luma_quant[i] * scale + 50) / 100, 1U, 255U);
        out[1][i] = std::clamp((chroma_quant[i] * scale + 50) / 100, 1U, 255U);
    }
    return out;
}

void put_le(NvjpgEncodeSetup &out, unsigned offset, unsigned value, unsigned bytes = 4)
{
    for (unsigned i = 0; i < bytes; ++i)
        out[offset + i] = static_cast<std::byte>(value >> (8 * i));
}

void put_huffman(NvjpgEncodeSetup &out, const Huffman &table)
{
    unsigned code = 0, symbol = 0;
    for (unsigned length = 1; length <= 16; ++length) {
        for (unsigned i = 0; i < table.counts[length - 1]; ++i) {
            put_le(out, table.setup_offset + 4 * table.symbols[symbol++], (code << 16) | length);
            ++code;
        }
        code <<= 1;
    }
}

void append(std::vector<std::byte> &out, unsigned value)
{
    out.push_back(static_cast<std::byte>(value));
}

void append_be(std::vector<std::byte> &out, unsigned value)
{
    append(out, value >> 8);
    append(out, value);
}

void marker(std::vector<std::byte> &out, unsigned id)
{
    append(out, 0xff);
    append(out, id);
}

void append_bytes(std::vector<std::byte> &out, std::initializer_list<unsigned> values)
{
    for (unsigned value : values)
        append(out, value);
}

} // namespace

NvjpgEncodeSetup nvjpg_encode_setup(NvjpgEncodeLayout layout, unsigned quality)
{
    check_dimensions(layout.width, layout.height);
    const auto coded_width = align16(layout.width), coded_height = align16(layout.height);
    const auto minimum_uv = layout.input == JpegInput::nv12 ? coded_width : coded_width / 2;
    if (layout.y_pitch < coded_width || layout.uv_pitch < minimum_uv ||
        layout.y_pitch % 64 || layout.uv_pitch % 64 || layout.y_pitch > 65535 || layout.uv_pitch > 65535)
        throw std::invalid_argument("invalid NVJPG source plane pitch");
    auto quant = quantization(quality);
    NvjpgEncodeSetup out{};
    put_le(out, 0x04, coded_width * coded_height * 3 / 2 + 609);
    put_le(out, 0x08, layout.y_pitch);
    put_le(out, 0x0c, layout.uv_pitch);
    put_le(out, 0x10, layout.input == JpegInput::nv12 ? 0x30 : 0x1830);
    put_le(out, 0x14, layout.width | (layout.height << 16));
    put_le(out, 0x18, coded_width | (coded_height << 16));
    put_le(out, 0x20, coded_width / 16);
    put_le(out, 0x24, coded_height / 16);
    for (const auto &table : tables)
        put_huffman(out, table);
    for (unsigned table = 0; table < 2; ++table)
        for (unsigned i = 0; i < 64; ++i) {
            // NVJPG traverses the quantizer matrix column first.
            const auto q = quant[table][8 * (i % 8) + i / 8];
            put_le(out, 0x894 + (table * 64 + i) * 2, (32768 + q / 2) / q, 2);
        }
    return out;
}

std::vector<std::byte> nvjpg_jpeg_header(unsigned width, unsigned height, unsigned quality)
{
    check_dimensions(width, height);
    const auto quant = quantization(quality);
    std::vector<std::byte> out;
    out.reserve(589);
    marker(out, 0xd8); // SOI.
    marker(out, 0xdb); // Quantization tables in zig-zag order.
    append_be(out, 2 + 2 * 65);
    for (unsigned table = 0; table < 2; ++table) {
        append(out, table);
        for (unsigned i : zigzag)
            append(out, quant[table][i]);
    }
    marker(out, 0xc4); // Canonical Huffman table descriptions.
    unsigned dht_size = 2;
    for (const auto &table : tables)
        dht_size += 1 + table.counts.size() + table.size;
    append_be(out, dht_size);
    for (const auto &table : tables) {
        append(out, table.marker_id);
        for (const auto count : table.counts)
            append(out, count);
        for (std::size_t i = 0; i < table.size; ++i)
            append(out, table.symbols[i]);
    }
    marker(out, 0xc0); // Baseline SOF, 8-bit 4:2:0.
    append_be(out, 17);
    append(out, 8);
    append_be(out, height);
    append_be(out, width);
    append_bytes(out, {3, 0, 0x22, 0, 1, 0x11, 1, 2, 0x11, 1});
    marker(out, 0xda); // Single interleaved scan, no restart markers.
    append_be(out, 12);
    append_bytes(out, {3, 0, 0x00, 1, 0x11, 2, 0x11, 0, 63, 0});
    return out;
}

} // namespace tegra
