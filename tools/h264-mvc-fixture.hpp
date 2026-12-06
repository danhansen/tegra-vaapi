#pragma once

#include "nvdec_h264.hpp"

#include <fstream>
#include <iterator>
#include <map>
#include <stdexcept>

namespace tegra::tools {

inline std::vector<unsigned char> read_file(const char *path)
{
    std::ifstream input(path, std::ios::binary);
    if (!input)
        throw std::runtime_error(std::string("could not read ") + path);
    return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
}

inline std::vector<tegra::H264SliceStream> fixture_pictures(const std::vector<unsigned char> &annex_b, bool mvc = false)
{
    std::vector<tegra::H264SliceStream> pictures;
    std::size_t nal = 0;
    bool have_nal = false;
    const auto append = [&](std::size_t end) {
        if (!have_nal || nal >= end)
            return;
        const unsigned type = annex_b[nal] & 31;
        if (type != 1 && type != 5 && !(mvc && type == 20))
            return;
        // The qualified reference fixtures have exactly one slice per picture.
        tegra::H264Slices picture(4 * 1024 * 1024, 255);
        picture.append(tegra::SlicePiece::complete,
                       reinterpret_cast<const std::byte *>(annex_b.data()),
                       annex_b.size(), nal, end - nal);
        pictures.push_back(picture.finish());
    };
    std::size_t zero_run = 0;
    for (std::size_t index = 0; index < annex_b.size(); ++index) {
        const auto byte = annex_b[index];
        if (byte == 1 && zero_run >= 2) {
            append(index - zero_run);
            nal = index + 1;
            have_nal = true;
        }
        zero_run = byte == 0 ? zero_run + 1 : 0;
    }
    append(annex_b.size() - zero_run);
    return pictures;
}

struct MvcFixturePlan {
    std::vector<tegra::H264Picture> pictures;
    std::map<unsigned, unsigned> last_use;
};

inline MvcFixturePlan read_mvc_plan(std::istream &plan, std::size_t count_pictures)
{
    std::vector<tegra::H264Picture> pictures;
    std::map<unsigned, unsigned> last_use;
    for (unsigned index = 0; index < count_pictures; ++index) {
        tegra::H264Picture picture;
        picture.mvc.emplace();
        auto &c = picture.controls;
        unsigned idr, reference, view, count;
        unsigned cabac, pic_order, deblock, redundant, transform;
        if (!(plan >> picture.id >> view >> idr >> reference >> picture.frame_number >>
              picture.top_order >> picture.bottom_order >> c.log2_poc_minus4 >>
              c.log2_frame_number_minus4 >> c.poc_type >> c.initial_qp_minus26 >>
              cabac >> pic_order >> c.ref_l0_minus1 >> c.ref_l1_minus1 >> deblock >>
              redundant >> transform >> c.weighted_bipred >> count) ||
            picture.id != index + 1 || view != (index % 2) || idr > 1 || reference > 1 || count > 16)
            throw std::invalid_argument("invalid MVC fixture picture plan");
        picture.mvc->view_id = view;
        picture.idr = idr;
        picture.reference = reference;
        c.cabac = cabac;
        c.bottom_field_order_in_frame = pic_order;
        c.deblock_control = deblock;
        c.redundant_pic_count = redundant;
        c.transform8x8 = transform;
        for (unsigned entry = 0; entry < count; ++entry) {
            tegra::H264Reference ref{};
            unsigned long_term;
            if (!(plan >> ref.id >> ref.frame_index >> ref.top_order >> ref.bottom_order >> long_term) ||
                !ref.id || ref.id >= picture.id || long_term > 1)
                throw std::invalid_argument("invalid MVC fixture reference");
            ref.long_term = long_term;
            last_use[ref.id] = index;
            picture.refs.push_back(ref);
        }
        for (auto &list : picture.mvc->inter_view) {
            unsigned size;
            if (!(plan >> size) || size > 16)
                throw std::invalid_argument("invalid MVC fixture inter-view list");
            list.resize(size);
            for (auto &entry : list)
                if (!(plan >> entry) || entry >= count)
                    throw std::invalid_argument("invalid MVC fixture inter-view reference");
        }
        pictures.push_back(std::move(picture));
    }
    return {std::move(pictures), std::move(last_use)};
}

} // namespace tegra::tools
