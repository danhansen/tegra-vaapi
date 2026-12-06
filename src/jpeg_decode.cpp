#include "jpeg_decode.hpp"
#include "nvjpg_encode_setup.hpp"

#include <algorithm>
#include <stdexcept>

namespace tegra {
namespace {

class Input {
public:
    Input(const std::vector<std::byte> &bytes, std::size_t start, std::size_t end)
        : bytes_(bytes), pos_(start), end_(end) {}

    unsigned take()
    {
        if (!remaining())
            throw std::invalid_argument("truncated JPEG segment");
        return std::to_integer<unsigned>(bytes_[pos_++]);
    }

    unsigned word()
    {
        const auto high = take();
        return (high << 8) | take();
    }

    std::size_t position() const { return pos_; }
    std::size_t remaining() const { return end_ - pos_; }

    Input segment()
    {
        const auto length = word();
        if (length < 2 || length - 2 > remaining())
            throw std::invalid_argument("invalid JPEG segment length");
        Input out(bytes_, pos_, pos_ + length - 2);
        pos_ += length - 2;
        return out;
    }

private:
    const std::vector<std::byte> &bytes_;
    std::size_t pos_, end_;
};

void quantizers(Input segment, JpegDecodeImage &image)
{
    if (!segment.remaining())
        throw std::invalid_argument("empty JPEG quantizer segment");
    while (segment.remaining()) {
        const auto id = segment.take();
        if (id >= image.tables.quant.size())
            throw std::invalid_argument("JPEG requires 8-bit quantizer tables");
        JpegDecodeTables::Quantizer values;
        for (auto &value : values) {
            value = segment.take();
            if (!value)
                throw std::invalid_argument("zero JPEG quantization step");
        }
        image.tables.quant[id] = values;
    }
}

void huffman_tables(Input segment, JpegDecodeImage &image)
{
    if (!segment.remaining())
        throw std::invalid_argument("empty JPEG Huffman segment");
    while (segment.remaining()) {
        const auto type = segment.take();
        const auto index = type & 0x0f;
        const bool ac = type >= 16;
        if (type >= 32 || index >= 4)
            throw std::invalid_argument("invalid JPEG Huffman table selector");
        JpegDecodeHuffman table;
        unsigned symbols = 0;
        for (auto &count : table.counts) {
            count = segment.take();
            symbols += count;
        }
        if (!symbols || symbols > (ac ? 162U : 12U))
            throw std::invalid_argument("unsupported baseline JPEG Huffman symbol count");
        for (unsigned i = 0; i < symbols; ++i)
            table.symbols.push_back(segment.take());
        jpeg_validate_decode_huffman(table, ac);
        (ac ? image.tables.ac : image.tables.dc)[index] = std::move(table);
    }
}

void frame(Input segment, JpegDecodeImage &image)
{
    if (image.components || segment.take() != 8)
        throw std::invalid_argument("expected one 8-bit JPEG baseline frame");
    image.height = segment.word();
    image.width = segment.word();
    image.components = segment.take();
    if (!image.width || !image.height || (image.components != 1 && image.components != 3))
        throw std::invalid_argument("unsupported JPEG size or component count");

    for (unsigned i = 0; i < image.components; ++i) {
        auto &plane = image.planes[i];
        plane.id = segment.take();
        const auto factors = segment.take();
        plane.horizontal = factors >> 4;
        plane.vertical = factors & 15;
        plane.quantizer = segment.take();
        if (plane.quantizer >= image.tables.quant.size() ||
            std::any_of(image.planes.begin(), image.planes.begin() + i,
                        [&](const auto &earlier) { return earlier.id == plane.id; }))
            throw std::invalid_argument("invalid JPEG quantizer selector or component ID");
    }
    if (segment.remaining())
        throw std::invalid_argument("unexpected bytes in JPEG frame segment");
    image.sampling = jpeg_sampling(image);
}

void scan(Input segment, JpegDecodeImage &image)
{
    if (!image.components || segment.take() != image.components)
        throw std::invalid_argument("JPEG requires one interleaved baseline scan");
    unsigned used = 0;
    for (unsigned i = 0; i < image.components; ++i) {
        const auto id = segment.take();
        const auto end = image.planes.begin() + image.components;
        const auto plane = std::find_if(image.planes.begin(), end,
                                         [&](const auto &value) { return value.id == id; });
        if (plane == end)
            throw std::invalid_argument("unknown JPEG scan component");
        const auto index = std::distance(image.planes.begin(), plane);
        const auto selector = segment.take();
        plane->dc = selector >> 4;
        plane->ac = selector & 15;
        if ((used & (1U << index)) || plane->dc >= image.tables.dc.size() ||
            plane->ac >= image.tables.ac.size() || !image.tables.dc[plane->dc] ||
            !image.tables.ac[plane->ac] || !image.tables.quant[plane->quantizer])
            throw std::invalid_argument("duplicate component or missing JPEG decode table");
        used |= 1U << index;
        image.scan_order[i] = index;
    }
    if (segment.take() || segment.take() != 63 || segment.take() || segment.remaining())
        throw std::invalid_argument("unsupported baseline JPEG scan syntax");
}

void entropy(Input input, JpegDecodeImage &image, bool require_eoi)
{
    image.scan_offset = input.position();
    unsigned next_restart = 0;
    while (input.remaining()) {
        const auto start = input.position();
        if (input.take() != 0xff)
            continue;
        auto marker = input.take();
        while (marker == 0xff)
            marker = input.take();
        if (!marker)
            continue;
        if (marker == 0xd9 && start > image.scan_offset) {
            image.scan_size = start - image.scan_offset;
            while (input.remaining())
                if (input.take())
                    throw std::invalid_argument("unexpected data after JPEG EOI");
            return;
        }
        if (!image.restart || marker != 0xd0 + next_restart)
            throw std::invalid_argument("unexpected marker in JPEG entropy stream");
        next_restart = (next_restart + 1) % 8;
    }
    if (!require_eoi && input.position() > image.scan_offset) {
        image.scan_size = input.position() - image.scan_offset;
        return;
    }
    throw std::invalid_argument("JPEG entropy stream has no EOI marker");
}

} // namespace

JpegDecodeTables jpeg_default_decode_tables()
{
    const auto standard = jpeg_standard_huffman();
    JpegDecodeTables tables;
    for (unsigned i = 0; i < standard.size(); ++i) {
        const auto &entry = standard[i];
        tables.dc[i] = JpegDecodeHuffman{entry.dc_lengths, {entry.dc_symbols.begin(), entry.dc_symbols.end()}};
        tables.ac[i] = JpegDecodeHuffman{entry.ac_lengths, {entry.ac_symbols.begin(), entry.ac_symbols.end()}};
    }
    return tables;
}

JpegSampling jpeg_sampling(const JpegDecodeImage &image)
{
    if (image.components != 1 && image.components != 3)
        throw std::invalid_argument("unsupported JPEG component count");
    const auto &luma = image.planes[0];
    if (image.components == 1) {
        if (luma.horizontal != 1 || luma.vertical != 1)
            throw std::invalid_argument("unsupported grayscale JPEG sampling");
        return JpegSampling::gray;
    }
    for (unsigned i = 1; i < image.components; ++i)
        if (image.planes[i].horizontal != 1 || image.planes[i].vertical != 1)
            throw std::invalid_argument("expected canonical JPEG chroma sampling");
    if ((luma.horizontal != 1 && luma.horizontal != 2) || (luma.vertical != 1 && luma.vertical != 2))
        throw std::invalid_argument("unsupported JPEG luma sampling");
    return luma.horizontal == 2 ?
        (luma.vertical == 2 ? JpegSampling::yuv420 : JpegSampling::yuv422h) :
        (luma.vertical == 2 ? JpegSampling::yuv422v : JpegSampling::yuv444);
}

void jpeg_validate_decode_huffman(const JpegDecodeHuffman &table, bool ac)
{
    int available = 1;
    unsigned count = 0;
    for (auto length : table.counts) {
        available = 2 * available - length;
        if (available <= 0)
            throw std::invalid_argument("oversubscribed JPEG Huffman table or all-ones code");
        count += length;
    }
    if (!count || count > (ac ? 162U : 12U) || count != table.symbols.size())
        throw std::invalid_argument("invalid baseline JPEG Huffman symbol count");
    std::array<bool, 256> used{};
    for (const auto symbol : table.symbols) {
        const auto magnitude = symbol & 15;
        if (used[symbol] || (!ac && symbol > 11) ||
            (ac && symbol != 0xf0 && symbol && (!magnitude || magnitude > 10)))
            throw std::invalid_argument("invalid baseline JPEG Huffman symbol");
        used[symbol] = true;
    }
}

void jpeg_validate_scan(const std::vector<std::byte> &packet, JpegDecodeImage &image,
                        std::size_t start, std::size_t length)
{
    if (start > packet.size() || length > packet.size() - start)
        throw std::invalid_argument("invalid JPEG scan buffer bounds");
    entropy(Input(packet, start, start + length), image, false);
}

JpegDecodeImage parse_baseline_jpeg(const std::vector<std::byte> &packet, const JpegDecodeTables *previous)
{
    Input input(packet, 0, packet.size());
    if (input.word() != 0xffd8)
        throw std::invalid_argument("missing JPEG SOI marker");
    JpegDecodeImage image;
    image.tables = previous ? *previous : jpeg_default_decode_tables();
    while (input.remaining()) {
        if (input.take() != 0xff)
            break;
        auto marker = input.take();
        while (marker == 0xff)
            marker = input.take();
        auto segment = input.segment();
        switch (marker) {
        case 0xc0: frame(segment, image); break;
        case 0xc4: huffman_tables(segment, image); break;
        case 0xdb: quantizers(segment, image); break;
        case 0xdd:
            image.restart = segment.word();
            if (segment.remaining())
                throw std::invalid_argument("invalid JPEG restart interval segment");
            break;
        case 0xda:
            scan(segment, image);
            entropy(input, image, true);
            return image;
        default:
            if ((marker < 0xe0 || marker > 0xef) && marker != 0xfe)
                throw std::invalid_argument("unsupported JPEG marker or coding process");
        }
    }
    throw std::invalid_argument("missing baseline JPEG entropy scan");
}

} // namespace tegra
