#include "va_hevc.hpp"
#include "hevc_slice.hpp"

#include <algorithm>
#include <cstring>
#include <stdexcept>

namespace tegra::va {
namespace {

constexpr auto max_hevc_slices = (NvdecHevc::max_width / 32) * (NvdecHevc::max_coded_height / 32);

template<class T>
VAStatus read_record(std::optional<T> &field, unsigned size, const std::vector<std::byte> &bytes)
{
    if (field || size != sizeof(T) || bytes.size() != sizeof(T))
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    T value{};
    std::memcpy(&value, bytes.data(), sizeof(value));
    field = value;
    return VA_STATUS_SUCCESS;
}

template<std::size_t N>
std::vector<unsigned> tile_extents(const std::uint16_t (&minus_one)[N], unsigned count, unsigned total)
{
    if (count > N || count >= total)
        throw std::invalid_argument("invalid HEVC tile count");
    std::vector<unsigned> extents;
    for (unsigned i = 0; i < count; ++i) {
        const auto extent = 1U + minus_one[i];
        if (extent >= total)
            throw std::invalid_argument("HEVC tile crosses the picture boundary");
        extents.push_back(extent);
        total -= extent;
    }
    extents.push_back(total);
    return extents;
}

}  // namespace

VAStatus HevcInput::append(VABufferType type, unsigned element_size, const std::vector<std::byte> &bytes)
{
    switch (type) {
    case VAPictureParameterBufferType: {
        if (element_size != sizeof(VAPictureParameterBufferHEVCExtension))
            return read_record(parameters, element_size, bytes);
        std::optional<VAPictureParameterBufferHEVCExtension> extension;
        if (parameters || read_record(extension, element_size, bytes) != VA_STATUS_SUCCESS)
            return VA_STATUS_ERROR_INVALID_PARAMETER;
        const auto &rext = extension->rext;
        if ((extension->base.bit_depth_luma_minus8 != 4 && extension->base.pic_fields.bits.chroma_format_idc != 3) ||
            rext.range_extension_pic_fields.value || rext.log2_max_transform_skip_block_size_minus2 ||
            rext.log2_sao_offset_scale_luma || rext.log2_sao_offset_scale_chroma ||
            extension->scc.screen_content_pic_fields.value || extension->scc.predictor_palette_size)
            return VA_STATUS_ERROR_INVALID_PARAMETER;
        parameters = extension->base;
        return VA_STATUS_SUCCESS;
    }
    case VASliceParameterBufferType: {
        if (!parameters || !pending.empty() ||
            (element_size != sizeof(VASliceParameterBufferHEVC) &&
             element_size != sizeof(VASliceParameterBufferHEVCExtension)) ||
            bytes.empty() || bytes.size() % element_size || bytes.size() / element_size > max_hevc_slices - slices.size())
            return VA_STATUS_ERROR_INVALID_PARAMETER;
        for (std::size_t offset = 0; offset < bytes.size(); offset += element_size) {
            if (element_size == sizeof(VASliceParameterBufferHEVC)) {
                pending.emplace_back();
                std::memcpy(&pending.back(), bytes.data() + offset, element_size);
                continue;
            }
            VASliceParameterBufferHEVCExtension extension{};
            std::memcpy(&extension, bytes.data() + offset, element_size);
            if ((parameters->bit_depth_luma_minus8 != 4 && parameters->pic_fields.bits.chroma_format_idc != 3) ||
                extension.rext.slice_ext_flags.value)
                return VA_STATUS_ERROR_INVALID_PARAMETER;
            pending.push_back(extension.base);
        }
        return VA_STATUS_SUCCESS;
    }
    case VASliceDataBufferType: {
        if (pending.empty())
            return VA_STATUS_ERROR_INVALID_PARAMETER;
        std::size_t previous_end = 0;
        for (const auto &slice : pending) {
            const auto offset = static_cast<std::size_t>(slice.slice_data_offset);
            const auto size = static_cast<std::size_t>(slice.slice_data_size);
            if (slice.slice_data_flag != VA_SLICE_DATA_FLAG_ALL || !size ||
                offset < previous_end || offset > bytes.size() || size > bytes.size() - offset ||
                size + 4 > hevc_max_access_unit_bytes - stream.size())
                return VA_STATUS_ERROR_INVALID_PARAMETER;
            stream.insert(stream.end(), {std::byte{0}, std::byte{0}, std::byte{0}, std::byte{1}});
            stream.insert(stream.end(), bytes.begin() + offset, bytes.begin() + offset + size);
            slices.push_back(slice);
            previous_end = offset + size;
        }
        pending.clear();
        return VA_STATUS_SUCCESS;
    }
    default:
        return VA_STATUS_ERROR_UNSUPPORTED_BUFFERTYPE;
    }
}

HevcDecodeData HevcInput::finish(VASurfaceID destination) const
{
    if (!parameters || slices.empty() || !pending.empty() || stream.empty())
        throw std::invalid_argument("incomplete VA HEVC picture");
    const auto &p = *parameters;
    const auto &f = p.pic_fields.bits;
    const bool uhd = f.chroma_format_idc == 1 && p.bit_depth_luma_minus8 <= 2;
    if (!NvdecHevc::valid_extent(p.pic_width_in_luma_samples, p.pic_height_in_luma_samples, uhd))
        throw std::invalid_argument("unsupported VA HEVC coded extent");
    const auto &h = p.slice_parsing_fields.bits;
    const bool full_chroma = f.chroma_format_idc == 3;
    std::vector<HevcShortRef> sps_refs;
    if (p.num_short_term_ref_pic_sets == 1 && !h.IdrPicFlag) {
        // The first supported SPS mode is the single preceding picture.
        // VA supplies that POC and its active-reference category.
        constexpr auto active = VA_PICTURE_HEVC_RPS_ST_CURR_BEFORE | VA_PICTURE_HEVC_RPS_ST_CURR_AFTER;
        const auto begin = std::begin(p.ReferenceFrames), end = std::end(p.ReferenceFrames);
        const auto count = [&](const auto &ref) {
            return ref.picture_id != VA_INVALID_SURFACE && !(ref.flags & VA_PICTURE_HEVC_INVALID) &&
                   (ref.flags & active);
        };
        const auto ref = std::find_if(begin, end, count);
        if (ref != end && std::find_if(ref + 1, end, count) == end &&
            (ref->flags & active) == VA_PICTURE_HEVC_RPS_ST_CURR_BEFORE &&
            std::int64_t(ref->pic_order_cnt) + 1 == p.CurrPic.pic_order_cnt)
            sps_refs.push_back({-1, true});
    }
    const auto log2_ctb = 3U + p.log2_min_luma_coding_block_size_minus3 + p.log2_diff_max_min_luma_coding_block_size;
    if (log2_ctb != 5 && log2_ctb != 6)
        throw std::invalid_argument("unsupported VA HEVC coding block size");
    const auto ctb = 1U << log2_ctb;
    const auto columns = (p.pic_width_in_luma_samples + ctb - 1) / ctb;
    const auto rows = (p.pic_height_in_luma_samples + ctb - 1) / ctb;
    HevcTileGrid tiles;
    if (f.tiles_enabled_flag) {
        tiles.widths = tile_extents(p.column_width_minus1, p.num_tile_columns_minus1, columns);
        tiles.heights = tile_extents(p.row_height_minus1, p.num_tile_rows_minus1, rows);
    }
    const auto tile_scan = tiles.scan_order(columns, rows);
    const auto poc_bits = 4U + p.log2_max_pic_order_cnt_lsb_minus4;
    const HevcListSyntax list_syntax{{1U + p.num_ref_idx_l0_default_active_minus1,
                                     1U + p.num_ref_idx_l1_default_active_minus1},
                                    h.sps_temporal_mvp_enabled_flag != 0,
                                    h.sample_adaptive_offset_enabled_flag != 0};
    const auto coded_slices = parse_hevc_access_unit(stream, columns * rows, sps_refs,
        p.num_short_term_ref_pic_sets, p.num_extra_slice_header_bits, poc_bits, tile_scan,
        h.dependent_slice_segments_enabled_flag, h.lists_modification_present_flag ? &list_syntax : nullptr);
    if (coded_slices.size() != slices.size())
        throw std::invalid_argument("HEVC slice data contains unexpected extra NAL units");
    const auto &nal = coded_slices.front();
    for (std::size_t i = 0; i < slices.size(); ++i) {
        const auto &slice = slices[i];
        const auto &flags = slice.LongSliceFlags.fields;
        if (bool(flags.LastSliceOfPic) != (i + 1 == slices.size()) ||
            bool(flags.dependent_slice_segment_flag) != coded_slices[i].dependent ||
            slice.slice_segment_address != coded_slices[i].segment_address || slice.slice_data_byte_offset < 2 ||
            slice.slice_data_byte_offset >= slice.slice_data_size ||
            slice.slice_data_num_emu_prevn_bytes >= slice.slice_data_size - slice.slice_data_byte_offset ||
            (!coded_slices[i].dependent && flags.slice_type != static_cast<unsigned>(nal.type)))
            throw std::invalid_argument("HEVC VA slice metadata disagrees with the coded picture");
    }
    constexpr unsigned unsupported_reference = VA_PICTURE_HEVC_INVALID | VA_PICTURE_HEVC_FIELD_PIC |
                                               VA_PICTURE_HEVC_BOTTOM_FIELD | VA_PICTURE_HEVC_LONG_TERM_REFERENCE;
    if (p.CurrPic.picture_id != destination || p.CurrPic.flags & unsupported_reference ||
        (p.bit_depth_luma_minus8 != 0 && p.bit_depth_luma_minus8 != 2 && p.bit_depth_luma_minus8 != 4) ||
        p.bit_depth_chroma_minus8 != p.bit_depth_luma_minus8 ||
        (f.chroma_format_idc != 1 && (!full_chroma || p.bit_depth_luma_minus8 == 4)) ||
        f.separate_colour_plane_flag || f.pcm_enabled_flag || f.scaling_list_enabled_flag ||
        f.constrained_intra_pred_flag || f.transquant_bypass_enabled_flag ||
        f.pcm_loop_filter_disabled_flag ||
        h.long_term_ref_pics_present_flag || h.output_flag_present_flag ||
        h.pps_slice_chroma_qp_offsets_present_flag || h.deblocking_filter_override_enabled_flag ||
        h.slice_segment_header_extension_present_flag ||
        p.num_short_term_ref_pic_sets > 1 || p.num_long_term_ref_pic_sps ||
        p.pps_beta_offset_div2 || p.pps_tc_offset_div2 ||
        p.st_rps_bits != (nal.idr ? 0 : nal.skip_bits - poc_bits - 1) ||
        (h.IdrPicFlag != 0) != nal.idr || (h.RapPicFlag != 0) != (nal.idr || nal.cra))
        throw std::invalid_argument("VA picture is outside the qualified HEVC path");

    HevcDecodeData result;
    auto &seq = result.sequence;
    seq.width = p.pic_width_in_luma_samples;
    seq.height = p.pic_height_in_luma_samples;
    seq.depth = 8 + p.bit_depth_luma_minus8;
    seq.min_cb = 3 + p.log2_min_luma_coding_block_size_minus3;
    seq.max_cb = seq.min_cb + p.log2_diff_max_min_luma_coding_block_size;
    seq.min_tb = 2 + p.log2_min_transform_block_size_minus2;
    seq.max_tb = seq.min_tb + p.log2_diff_max_min_transform_block_size;
    seq.transform_depth_inter = p.max_transform_hierarchy_depth_inter;
    seq.transform_depth_intra = p.max_transform_hierarchy_depth_intra;
    seq.initial_qp = 26 + p.init_qp_minus26;
    seq.cb_qp_offset = p.pps_cb_qp_offset;
    seq.cr_qp_offset = p.pps_cr_qp_offset;
    seq.default_l0 = 1 + p.num_ref_idx_l0_default_active_minus1;
    seq.default_l1 = 1 + p.num_ref_idx_l1_default_active_minus1;
    seq.qp_delta_depth = p.diff_cu_qp_delta_depth;
    seq.parallel_merge_log2 = 2 + p.log2_parallel_merge_level_minus2;
    seq.sao = h.sample_adaptive_offset_enabled_flag;
    seq.temporal_mvp = h.sps_temporal_mvp_enabled_flag;
    seq.smooth_intra = f.strong_intra_smoothing_enabled_flag;
    seq.sign_data_hiding = f.sign_data_hiding_enabled_flag;
    seq.qp_delta = f.cu_qp_delta_enabled_flag;
    seq.weighted_pred = f.weighted_pred_flag;
    seq.weighted_bipred = f.weighted_bipred_flag;
    seq.entropy_sync = f.entropy_coding_sync_enabled_flag;
    seq.loop_filter_across_slices = f.pps_loop_filter_across_slices_enabled_flag;
    seq.chroma_format = f.chroma_format_idc;
    seq.amp = f.amp_enabled_flag;
    seq.transform_skip = f.transform_skip_enabled_flag;
    // VA omits the PPS control-present bit. With overrides and offsets absent,
    // enabling the control preserves the baseline filter settings.
    seq.deblocking_control = full_chroma || f.tiles_enabled_flag || h.pps_disable_deblocking_filter_flag;
    seq.cabac_init = h.cabac_init_present_flag;
    seq.dependent_segments = h.dependent_slice_segments_enabled_flag;
    seq.deblocking_disabled = h.pps_disable_deblocking_filter_flag;
    seq.list_modification = h.lists_modification_present_flag;
    seq.sps_rps_count = p.num_short_term_ref_pic_sets;
    seq.extra_header_bits = p.num_extra_slice_header_bits;
    seq.poc_bits = poc_bits;
    seq.loop_filter_across_tiles = f.tiles_enabled_flag && f.loop_filter_across_tiles_enabled_flag;
    seq.tiles = std::move(tiles);
    seq.sps_refs = std::move(sps_refs);
    result.picture.idr = nal.idr;
    result.picture.cra = nal.cra;
    result.picture.reference = nal.reference;
    result.picture.poc = p.CurrPic.pic_order_cnt;
    std::vector<unsigned> before, after;
    for (const auto &ref : nal.short_term) {
        const auto poc = std::int64_t(result.picture.poc) + ref.delta_poc;
        const auto matches = [&](const VAPictureHEVC &r) {
            return r.picture_id != VA_INVALID_SURFACE && !(r.flags & VA_PICTURE_HEVC_INVALID) &&
                   r.pic_order_cnt == poc;
        };
        const auto begin = std::begin(p.ReferenceFrames);
        const auto end = std::end(p.ReferenceFrames);
        const auto existing = std::find_if(begin, end, matches);
        if (existing == end && !ref.used)
            continue;
        if (existing == end || existing->flags & unsupported_reference ||
            std::find_if(existing + 1, end, matches) != end)
            throw std::invalid_argument("HEVC RPS reference has no unique progressive VA surface");

        constexpr auto rps_flags = VA_PICTURE_HEVC_RPS_ST_CURR_BEFORE |
                                   VA_PICTURE_HEVC_RPS_ST_CURR_AFTER | VA_PICTURE_HEVC_RPS_LT_CURR;
        const unsigned expected = !ref.used ? 0 : ref.delta_poc < 0
            ? VA_PICTURE_HEVC_RPS_ST_CURR_BEFORE : VA_PICTURE_HEVC_RPS_ST_CURR_AFTER;
        if ((existing->flags & rps_flags) != expected)
            throw std::invalid_argument("HEVC VA reference category differs from the bitstream RPS");
        if (ref.used)
            (ref.delta_poc < 0 ? before : after).push_back(existing - begin);
        result.references.push_back({existing->picture_id, ref.used});
    }
    if (nal.type != HevcSliceType::i) {
        auto l0 = before;
        auto l1 = after;
        l0.insert(l0.end(), after.begin(), after.end());
        l1.insert(l1.end(), before.begin(), before.end());
        const auto check_list = [](const auto &slice, const HevcSlice &coded, unsigned list,
                                   unsigned active, const std::vector<unsigned> &expected) {
            if (active > 15 || expected.empty() || (coded.active[list] && coded.active[list] != active))
                throw std::invalid_argument("invalid HEVC active reference list extent");
            const auto &entries = coded.list_entries[list];
            for (unsigned n = 0; n < active; ++n) {
                const auto index = entries.empty() ? n % expected.size() : entries[n];
                if (slice.RefPicList[list][n] != expected[index])
                    throw std::invalid_argument("HEVC VA reference ordering differs from the coded slice");
            }
        };
        for (std::size_t i = 0; i < slices.size(); ++i) {
            const auto &slice = slices[i];
            const auto &coded = coded_slices[i];
            if (coded.dependent)
                continue;
            check_list(slice, coded, 0, 1U + slice.num_ref_idx_l0_active_minus1, l0);
            if (nal.type == HevcSliceType::b)
                check_list(slice, coded, 1, 1U + slice.num_ref_idx_l1_active_minus1, l1);
        }
    }
    result.stream = stream;
    return result;
}

}  // namespace tegra::va
