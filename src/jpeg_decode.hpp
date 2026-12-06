#pragma once

#include <array>
#include <cstddef>
#include <optional>
#include <vector>

namespace tegra {

enum class JpegSampling { gray, yuv420, yuv422h, yuv422v, yuv444 };

struct JpegDecodeHuffman {
    std::array<unsigned char, 16> counts{};
    std::vector<unsigned char> symbols;
};

struct JpegDecodeTables {
    using Quantizer = std::array<unsigned char, 64>; // Zig-zag order.
    std::array<std::optional<Quantizer>, 4> quant;
    std::array<std::optional<JpegDecodeHuffman>, 4> dc, ac;
};

struct JpegDecodeComponent {
    unsigned id, horizontal, vertical, quantizer;
    unsigned dc = 0, ac = 0;
};

struct JpegDecodeImage {
    unsigned width = 0, height = 0, components = 0, restart = 0;
    JpegSampling sampling = JpegSampling::gray;
    std::array<JpegDecodeComponent, 3> planes{};
    std::array<unsigned, 3> scan_order{};
    std::size_t scan_offset = 0, scan_size = 0;
    JpegDecodeTables tables;
};

JpegDecodeTables jpeg_default_decode_tables();
JpegSampling jpeg_sampling(const JpegDecodeImage &image);
void jpeg_validate_decode_huffman(const JpegDecodeHuffman &table, bool ac);
void jpeg_validate_scan(const std::vector<std::byte> &packet, JpegDecodeImage &image,
                        std::size_t start, std::size_t length);

JpegDecodeImage parse_baseline_jpeg(const std::vector<std::byte> &packet,
                                    const JpegDecodeTables *previous = nullptr);

} // namespace tegra
