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

constexpr void put_le(NvjpgEncodeSetup &out, unsigned offset, unsigned value, unsigned bytes = 4)
{
    for (unsigned i = 0; i < bytes; ++i)
        out[offset + i] = static_cast<std::byte>(value >> (8 * i));
}

constexpr void put_huffman(NvjpgEncodeSetup &out, const Huffman &table)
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

constexpr auto huffman_setup = [] {
    NvjpgEncodeSetup out{};
    for (const auto &table : tables)
        put_huffman(out, table);
    return out;
}();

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

JpegQuantization jpeg_standard_quantizers()
{
    JpegQuantization quant{};
    for (unsigned i = 0; i < 64; ++i) {
        quant[0][i] = luma_quant[zigzag[i]];
        quant[1][i] = chroma_quant[zigzag[i]];
    }
    return quant;
}

JpegQuantization jpeg_scale_quantizers(JpegQuantization quant, unsigned quality)
{
    if (!quality || quality > 100)
        throw std::invalid_argument("JPEG quality must be between 1 and 100");
    const auto scale = quality < 50 ? 5000 / quality : 200 - 2 * quality;
    for (auto &table : quant)
        for (auto &value : table) {
            if (!value)
                throw std::invalid_argument("JPEG quantization steps must be nonzero");
            value = std::clamp((value * scale + 50) / 100, 1U, 255U);
        }
    return quant;
}

std::array<JpegHuffman, 2> jpeg_standard_huffman()
{
    return {{{dc_luma_counts, ac_luma_counts, dc_luma_symbols, ac_luma_symbols},
             {dc_chroma_counts, ac_chroma_counts, dc_chroma_symbols, ac_chroma_symbols}}};
}

NvjpgEncodeSetup nvjpg_encode_setup(NvjpgEncodeLayout layout, const JpegQuantization &quant)
{
    check_dimensions(layout.width, layout.height);
    const auto coded_width = align16(layout.width), coded_height = align16(layout.height);
    const auto minimum_uv = layout.input == JpegInput::nv12 ? coded_width : coded_width / 2;
    if (layout.y_pitch < coded_width || layout.uv_pitch < minimum_uv ||
        layout.y_pitch % 64 || layout.uv_pitch % 64 || layout.y_pitch > 65535 || layout.uv_pitch > 65535)
        throw std::invalid_argument("invalid NVJPG source plane pitch");
    NvjpgEncodeSetup out;
    std::copy(huffman_setup.begin(), huffman_setup.end(), out.begin());
    put_le(out, 0x04, coded_width * coded_height * 3 / 2 + 609);
    put_le(out, 0x08, layout.y_pitch);
    put_le(out, 0x0c, layout.uv_pitch);
    put_le(out, 0x10, layout.input == JpegInput::nv12 ? 0x30 : 0x1830);
    put_le(out, 0x14, layout.width | (layout.height << 16));
    put_le(out, 0x18, coded_width | (coded_height << 16));
    put_le(out, 0x20, coded_width / 16);
    put_le(out, 0x24, coded_height / 16);
    for (unsigned table = 0; table < 2; ++table)
        for (unsigned i = 0; i < 64; ++i) {
            // NVJPG traverses the quantizer matrix column first.
            const auto q = quant[table][i];
            if (!q)
                throw std::invalid_argument("JPEG quantization steps must be nonzero");
            const auto natural = zigzag[i];
            const auto column_order = 8 * (natural % 8) + natural / 8;
            put_le(out, 0x894 + (table * 64 + column_order) * 2, (32768 + q / 2) / q, 2);
        }
    return out;
}

std::vector<std::byte> nvjpg_jpeg_header(unsigned width, unsigned height, const JpegQuantization &quant,
                                        JpegComponents components)
{
    check_dimensions(width, height);
    std::vector<std::byte> out;
    out.reserve(589);
    marker(out, 0xd8); // SOI.
    marker(out, 0xdb); // Quantization tables in zig-zag order.
    append_be(out, 2 + 2 * 65);
    for (unsigned table = 0; table < 2; ++table) {
        append(out, table);
        for (auto value : quant[table])
            append(out, value);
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
    append_bytes(out, {3, components[0], 0x22, 0, components[1], 0x11, 1, components[2], 0x11, 1});
    marker(out, 0xda); // Single interleaved scan, no restart markers.
    append_be(out, 12);
    append_bytes(out, {3, components[0], 0x00, components[1], 0x11, components[2], 0x11, 0, 63, 0});
    return out;
}

void nvjpg_validate_packed_header(const std::vector<std::byte> &header, unsigned width, unsigned height,
                                   const JpegQuantization &quant, JpegComponents components)
{
    const auto expected = nvjpg_jpeg_header(width, height, quant, components);
    const auto byte = [&](std::size_t offset) { return std::to_integer<unsigned>(header[offset]); };
    const auto matches = [&](std::size_t start, std::size_t expected_start, std::size_t size) {
        return std::equal(header.begin() + start, header.begin() + start + size, expected.begin() + expected_start);
    };
    if (header.size() < 2 || byte(0) != 0xff || byte(1) != 0xd8)
        throw std::invalid_argument("packed JPEG is missing SOI");
    std::size_t pos = 2;
    unsigned seen_quant = 0, seen_huffman = 0;
    bool frame = false;
    while (header.size() - pos >= 4) {
        if (byte(pos) != 0xff)
            break;
        const auto id = byte(pos + 1);
        const auto length = byte(pos + 2) * 256 + byte(pos + 3);
        if (length < 2 || length > header.size() - pos - 2)
            break;
        const auto end = pos + 2 + length;
        auto data = pos + 4;
        if (id == 0xdb) {
            while (end - data >= 65) {
                const auto table = byte(data);
                if (table > 1 || (seen_quant & (1U << table)) || !matches(data, 6 + 65 * table, 65))
                    throw std::invalid_argument("packed JPEG quantization differs from VA");
                seen_quant |= 1U << table;
                data += 65;
            }
            if (data != end)
                break;
        } else if (id == 0xc4) {
            while (data < end) {
                std::size_t offset = 140; // First standard DHT table.
                unsigned slot = 0;
                for (; slot < tables.size() && tables[slot].marker_id != byte(data); ++slot)
                    offset += 17 + tables[slot].size;
                if (slot == tables.size() || (seen_huffman & (1U << slot)))
                    throw std::invalid_argument("unsupported packed JPEG Huffman table");
                const auto count = 17 + tables[slot].size;
                if (count > end - data || !matches(data, offset, count))
                    throw std::invalid_argument("packed JPEG Huffman table differs from Annex K");
                seen_huffman |= 1U << slot;
                data += count;
            }
        } else if (id == 0xc0) {
            if (frame || length != 17 || !matches(pos, expected.size() - 33, 19))
                throw std::invalid_argument("packed JPEG frame differs from VA");
            frame = true;
        } else if (id == 0xda) {
            if (frame && seen_quant == 3 && (seen_huffman == 0 || seen_huffman == 15) &&
                length == 12 && end == header.size() && matches(pos, expected.size() - 14, 14))
                return;
            break;
        } else if ((id < 0xe0 || id > 0xef) && id != 0xfe) {
            break;
        }
        pos = end;
    }
    throw std::invalid_argument("unsupported packed baseline JPEG header");
}

} // namespace tegra
