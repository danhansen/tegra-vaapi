// Check that the VA worker retains JPEG tables when a subsequent picture omits them.
#include "jpeg_decode.hpp"

#include <algorithm>
#include <cstdio>
#include <fstream>
#include <stdexcept>
#include <fcntl.h>
#include <unistd.h>
#include <va/va.h>
#include <va/va_dec_jpeg.h>
#include <va/va_drm.h>

namespace {
void require(VAStatus status)
{
    if (status != VA_STATUS_SUCCESS)
        throw std::runtime_error(vaErrorStr(status));
}

void submit(VADisplay va, VAContextID ctx, VASurfaceID surface, const tegra::JpegDecodeImage &image,
            std::vector<std::byte> &packet, bool with_tables)
{
    VAPictureParameterBufferJPEGBaseline picture{};
    picture.picture_width = image.width;
    picture.picture_height = image.height;
    picture.num_components = image.components;
    VASliceParameterBufferJPEGBaseline scan{};
    scan.slice_data_flag = VA_SLICE_DATA_FLAG_ALL;
    scan.slice_data_size = image.scan_size;
    scan.num_components = image.components;
    scan.restart_interval = image.restart;
    const auto mx = 8 * image.planes[0].horizontal, my = 8 * image.planes[0].vertical;
    scan.num_mcus = ((image.width + mx - 1) / mx) * ((image.height + my - 1) / my);
    for (unsigned i = 0; i < image.components; ++i) {
        const auto &plane = image.planes[i];
        picture.components[i] = {static_cast<unsigned char>(plane.id), static_cast<unsigned char>(plane.horizontal),
                                 static_cast<unsigned char>(plane.vertical), static_cast<unsigned char>(plane.quantizer)};
        scan.components[i] = {static_cast<unsigned char>(plane.id),
                              static_cast<unsigned char>(plane.dc), static_cast<unsigned char>(plane.ac)};
    }
    VABufferID buffers[5];
    int count = 0;
    require(vaCreateBuffer(va, ctx, VAPictureParameterBufferType, sizeof(picture), 1, &picture, &buffers[count++]));
    if (with_tables) {
        VAIQMatrixBufferJPEGBaseline quant{};
        for (unsigned i = 0; i < image.tables.quant.size(); ++i)
            if (image.tables.quant[i]) {
                quant.load_quantiser_table[i] = 1;
                std::copy(image.tables.quant[i]->begin(), image.tables.quant[i]->end(), quant.quantiser_table[i]);
            }
        VAHuffmanTableBufferJPEGBaseline huffman{};
        for (unsigned i = 0; i < 2; ++i)
            if (image.tables.dc[i] && image.tables.ac[i]) {
                huffman.load_huffman_table[i] = 1;
                auto &table = huffman.huffman_table[i];
                const auto &dc = *image.tables.dc[i];
                const auto &ac = *image.tables.ac[i];
                std::copy(dc.counts.begin(), dc.counts.end(), table.num_dc_codes);
                std::copy(ac.counts.begin(), ac.counts.end(), table.num_ac_codes);
                std::copy(dc.symbols.begin(), dc.symbols.end(), table.dc_values);
                std::copy(ac.symbols.begin(), ac.symbols.end(), table.ac_values);
            }
        require(vaCreateBuffer(va, ctx, VAIQMatrixBufferType, sizeof(quant), 1, &quant, &buffers[count++]));
        require(vaCreateBuffer(va, ctx, VAHuffmanTableBufferType, sizeof(huffman), 1, &huffman, &buffers[count++]));
    }
    require(vaCreateBuffer(va, ctx, VASliceParameterBufferType, sizeof(scan), 1, &scan, &buffers[count++]));
    require(vaCreateBuffer(va, ctx, VASliceDataBufferType, image.scan_size, 1,
                           packet.data() + image.scan_offset, &buffers[count++]));
    require(vaBeginPicture(va, ctx, surface));
    require(vaRenderPicture(va, ctx, buffers, count));
    require(vaEndPicture(va, ctx));
    for (int i = 0; i < count; ++i)
        require(vaDestroyBuffer(va, buffers[i]));
}
} // namespace

int main(int argc, char **argv)
{
    if (argc != 4)
        return 2;
    try {
        std::ifstream file(argv[2], std::ios::binary | std::ios::ate);
        const auto size = file.tellg();
        if (size <= 0 || size > (1U << 24))
            throw std::runtime_error("invalid JPEG fixture extent");
        std::vector<std::byte> bytes(size);
        if (!file.seekg(0).read(reinterpret_cast<char *>(bytes.data()), size))
            throw std::runtime_error("could not read JPEG fixture");
        const auto image = tegra::parse_baseline_jpeg(bytes);
        if (image.sampling != tegra::JpegSampling::yuv420)
            throw std::runtime_error("this probe expects a 4:2:0 JPEG");
        const int fd = open(argv[1], O_RDWR | O_CLOEXEC);
        if (fd < 0)
            throw std::runtime_error("could not open DRM node");
        const auto va = vaGetDisplayDRM(fd);
        int major, minor;
        require(vaInitialize(va, &major, &minor));
        VAConfigAttrib attr{VAConfigAttribRTFormat, VA_RT_FORMAT_YUV420};
        VAConfigID config;
        require(vaCreateConfig(va, VAProfileJPEGBaseline, VAEntrypointVLD, &attr, 1, &config));
        VASurfaceID surfaces[2];
        require(vaCreateSurfaces(va, VA_RT_FORMAT_YUV420, image.width, image.height, surfaces, 2, nullptr, 0));
        VAContextID context;
        require(vaCreateContext(va, config, image.width, image.height, VA_PROGRESSIVE, surfaces, 2, &context));
        require(vaDestroyConfig(va, config));
        submit(va, context, surfaces[0], image, bytes, true);
        submit(va, context, surfaces[1], image, bytes, false);
        require(vaDestroyContext(va, context));

        VAImageFormat format{};
        format.fourcc = VA_FOURCC_NV12;
        VAImage out;
        require(vaCreateImage(va, &format, image.width, image.height, &out));
        std::ofstream output(argv[3], std::ios::binary);
        for (const auto surface : surfaces) {
            require(vaSyncSurface(va, surface));
            require(vaGetImage(va, surface, 0, 0, image.width, image.height, out.image_id));
            void *mapped;
            require(vaMapBuffer(va, out.buf, &mapped));
            const auto *data = static_cast<const char *>(mapped);
            for (unsigned plane = 0; plane < 2; ++plane)
                for (unsigned row = 0; row < (image.height >> plane); ++row)
                    output.write(data + out.offsets[plane] + row * out.pitches[plane], image.width);
            require(vaUnmapBuffer(va, out.buf));
        }
        if (!output)
            throw std::runtime_error("could not write JPEG reconstruction");
        require(vaDestroyImage(va, out.image_id));
        require(vaDestroySurfaces(va, surfaces, 2));
        require(vaTerminate(va));
        close(fd);
    } catch (const std::exception &error) {
        std::fprintf(stderr, "%s\n", error.what());
        return 1;
    }
}
