#include "va_hevc.hpp"
#include "hevc_slice.hpp"

#include <algorithm>
#include <cstring>
#include <limits>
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

// NVDEC stores matrix columns contiguously. VA supplies raster rows.
template<std::size_t Width, std::size_t Count>
void transpose_scaling_lists(std::uint8_t (&destination)[Count][Width * Width],
                             const std::uint8_t (&source)[Count][Width * Width])
{
    for (std::size_t i = 0; i < Count; ++i)
        for (std::size_t y = 0; y < Width; ++y)
            for (std::size_t x = 0; x < Width; ++x)
                destination[i][y * Width + x] = source[i][x * Width + y];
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

HevcSequence hevc_sequence(const VAPictureParameterBufferHEVC &p,
                           const VAIQMatrixBufferHEVC *iq_matrix,
                           const VAPictureParameterBufferHEVCRext *range_extension)
{
    const auto &f = p.pic_fields.bits;
    const auto &h = p.slice_parsing_fields.bits;
    HevcSequence seq;
    if (iq_matrix) {
        auto &lists = seq.scaling_lists.emplace();
        std::memcpy(lists.dc16, iq_matrix->ScalingListDC16x16, sizeof(lists.dc16));
        std::memcpy(lists.dc32, iq_matrix->ScalingListDC32x32, sizeof(lists.dc32));
        transpose_scaling_lists<4>(lists.matrix4, iq_matrix->ScalingList4x4);
        transpose_scaling_lists<8>(lists.matrix8, iq_matrix->ScalingList8x8);
        transpose_scaling_lists<8>(lists.matrix16, iq_matrix->ScalingList16x16);
        transpose_scaling_lists<8>(lists.matrix32, iq_matrix->ScalingList32x32);
    }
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
    seq.slice_chroma_qp_offsets = h.pps_slice_chroma_qp_offsets_present_flag;
    seq.entropy_sync = f.entropy_coding_sync_enabled_flag;
    seq.loop_filter_across_slices = f.pps_loop_filter_across_slices_enabled_flag;
    seq.chroma_format = f.chroma_format_idc;
    seq.amp = f.amp_enabled_flag;
    if (f.pcm_enabled_flag) {
        const auto minimum = 3U + p.log2_min_pcm_luma_coding_block_size_minus3;
        seq.pcm = HevcSequence::Pcm{1U + p.pcm_sample_bit_depth_luma_minus1,
                                   1U + p.pcm_sample_bit_depth_chroma_minus1, minimum,
                                   minimum + p.log2_diff_max_min_pcm_luma_coding_block_size,
                                   f.pcm_loop_filter_disabled_flag != 0};
    }
    seq.transform_skip = f.transform_skip_enabled_flag;
    if (range_extension) {
        const auto &flags = range_extension->range_extension_pic_fields.bits;
        seq.rext.rotate_transform_skip = flags.transform_skip_rotation_enabled_flag;
        seq.rext.transform_skip_context = flags.transform_skip_context_enabled_flag;
        seq.rext.implicit_rdpcm = flags.implicit_rdpcm_enabled_flag;
        seq.rext.explicit_rdpcm = flags.explicit_rdpcm_enabled_flag;
        seq.rext.disable_intra_smoothing = flags.intra_smoothing_disabled_flag;
        seq.rext.high_precision_offsets = flags.high_precision_offsets_enabled_flag;
        seq.rext.persistent_rice = flags.persistent_rice_adaptation_enabled_flag;
        seq.rext.cross_component_prediction = flags.cross_component_prediction_enabled_flag;
        seq.rext.log2_max_transform_skip = 2U + range_extension->log2_max_transform_skip_block_size_minus2;
    }
    seq.deblocking_override = h.deblocking_filter_override_enabled_flag;
    seq.beta_offset_div2 = p.pps_beta_offset_div2;
    seq.tc_offset_div2 = p.pps_tc_offset_div2;
    // VA omits the PPS control-present bit. Enabled filtering and zero
    // offsets have the same defaults when this bit is absent.
    seq.deblocking_control = f.chroma_format_idc == 3 || f.tiles_enabled_flag || h.pps_disable_deblocking_filter_flag ||
                             seq.deblocking_override || seq.beta_offset_div2 || seq.tc_offset_div2;
    seq.cabac_init = h.cabac_init_present_flag;
    seq.dependent_segments = h.dependent_slice_segments_enabled_flag;
    seq.deblocking_disabled = h.pps_disable_deblocking_filter_flag;
    seq.list_modification = h.lists_modification_present_flag;
    seq.extra_header_bits = p.num_extra_slice_header_bits;
    seq.poc_bits = 4U + p.log2_max_pic_order_cnt_lsb_minus4;
    seq.loop_filter_across_tiles = f.tiles_enabled_flag && f.loop_filter_across_tiles_enabled_flag;
    return seq;
}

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
        const auto &flags = rext.range_extension_pic_fields.bits;
        if ((extension->base.bit_depth_luma_minus8 != 4 && extension->base.pic_fields.bits.chroma_format_idc != 3) ||
            flags.extended_precision_processing_flag || flags.cabac_bypass_alignment_enabled_flag ||
            flags.chroma_qp_offset_list_enabled_flag || flags.reserved ||
            rext.log2_max_transform_skip_block_size_minus2 >
                extension->base.log2_diff_max_min_transform_block_size +
                extension->base.log2_min_transform_block_size_minus2 ||
            rext.log2_sao_offset_scale_luma || rext.log2_sao_offset_scale_chroma ||
            extension->scc.screen_content_pic_fields.value || extension->scc.predictor_palette_size)
            return VA_STATUS_ERROR_INVALID_PARAMETER;
        range_extension = rext;
        parameters = extension->base;
        return VA_STATUS_SUCCESS;
    }
    case VAIQMatrixBufferType:
        return read_record(iq_matrix, element_size, bytes);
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
    if (bool(f.scaling_list_enabled_flag) != iq_matrix.has_value())
        throw std::invalid_argument("HEVC picture does not match its scaling-list buffer");
    const auto maximum = NvdecHevc::maximum_extent(f.chroma_format_idc);
    if (!NvdecHevc::valid_extent(p.pic_width_in_luma_samples, p.pic_height_in_luma_samples, maximum))
        throw std::invalid_argument("unsupported VA HEVC coded extent");
    const auto &h = p.slice_parsing_fields.bits;
    const bool full_chroma = f.chroma_format_idc == 3;
    constexpr auto rps_flags = VA_PICTURE_HEVC_RPS_ST_CURR_BEFORE |
                               VA_PICTURE_HEVC_RPS_ST_CURR_AFTER | VA_PICTURE_HEVC_RPS_LT_CURR;
    HevcRpsSyntax rps{p.num_short_term_ref_pic_sets, {}, p.st_rps_bits};
    if (h.long_term_ref_pics_present_flag)
        rps.long_term_sps_count = p.num_long_term_ref_pic_sps;
    rps.current_poc = p.CurrPic.pic_order_cnt;
    if ((rps.sps_count || rps.long_term_sps_count) && !h.IdrPicFlag) {
        for (const auto &ref : p.ReferenceFrames) {
            if (ref.picture_id == VA_INVALID_SURFACE || (ref.flags & VA_PICTURE_HEVC_INVALID))
                continue;
            if (ref.flags & VA_PICTURE_HEVC_LONG_TERM_REFERENCE) {
                if (!rps.long_term_sps_count)
                    throw std::invalid_argument("HEVC long-term DPB entry without long-term syntax");
                rps.long_term_dpb.push_back({ref.pic_order_cnt, (ref.flags & VA_PICTURE_HEVC_RPS_LT_CURR) != 0});
                continue;
            }
            if (!rps.sps_count)
                continue;
            const auto delta = std::int64_t(ref.pic_order_cnt) - p.CurrPic.pic_order_cnt;
            if (!delta || delta < std::numeric_limits<int>::min() || delta > std::numeric_limits<int>::max())
                throw std::invalid_argument("invalid HEVC resolved reference POC");
            rps.resolved.push_back({static_cast<int>(delta), (ref.flags & rps_flags) != 0});
        }
        // RPS ordering is nearest past picture first, then nearest future
        // picture first. VA's DPB array has no required ordering.
        std::sort(rps.resolved.begin(), rps.resolved.end(), [](const auto &a, const auto &b) {
            if ((a.delta_poc < 0) != (b.delta_poc < 0))
                return a.delta_poc < 0;
            return a.delta_poc < 0 ? a.delta_poc > b.delta_poc : a.delta_poc < b.delta_poc;
        });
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
    const auto coded_slices = parse_hevc_access_unit(stream, columns * rows, rps,
        p.num_extra_slice_header_bits, poc_bits, tile_scan,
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
                                               VA_PICTURE_HEVC_BOTTOM_FIELD;
    if (p.CurrPic.picture_id != destination || p.CurrPic.flags & unsupported_reference ||
        (p.bit_depth_luma_minus8 != 0 && p.bit_depth_luma_minus8 != 2 && p.bit_depth_luma_minus8 != 4) ||
        p.bit_depth_chroma_minus8 != p.bit_depth_luma_minus8 ||
        (f.chroma_format_idc != 1 && !full_chroma) ||
        f.separate_colour_plane_flag ||
        f.constrained_intra_pred_flag || f.transquant_bypass_enabled_flag ||
        h.output_flag_present_flag ||
        h.slice_segment_header_extension_present_flag ||
        p.pps_beta_offset_div2 < -6 || p.pps_beta_offset_div2 > 6 ||
        p.pps_tc_offset_div2 < -6 || p.pps_tc_offset_div2 > 6 ||
        (h.IdrPicFlag != 0) != nal.idr || (h.RapPicFlag != 0) != (nal.idr || nal.cra))
        throw std::invalid_argument("VA picture is outside the qualified HEVC path");

    HevcDecodeData result;
    auto &seq = result.sequence;
    seq = hevc_sequence(p, iq_matrix ? &*iq_matrix : nullptr, range_extension ? &*range_extension : nullptr);
    seq.tiles = std::move(tiles);
    seq.rps = std::move(rps);
    result.picture.idr = nal.idr;
    result.picture.cra = nal.cra;
    result.picture.reference = nal.reference;
    result.picture.poc = p.CurrPic.pic_order_cnt;
    std::vector<unsigned> before, after, long_term;
    const auto bind_reference = [&](std::int64_t poc, bool used, bool is_long_term) {
        const auto matches = [&](const VAPictureHEVC &r) {
            return r.picture_id != VA_INVALID_SURFACE && !(r.flags & VA_PICTURE_HEVC_INVALID) &&
                   r.pic_order_cnt == poc;
        };
        const auto begin = std::begin(p.ReferenceFrames);
        const auto end = std::end(p.ReferenceFrames);
        const auto existing = std::find_if(begin, end, matches);
        if (existing == end && !used)
            return;
        if (existing == end || existing->flags & unsupported_reference ||
            bool(existing->flags & VA_PICTURE_HEVC_LONG_TERM_REFERENCE) != is_long_term ||
            std::find_if(existing + 1, end, matches) != end)
            throw std::invalid_argument("HEVC RPS reference has no unique progressive VA surface");

        const bool past = poc < result.picture.poc;
        const unsigned expected = !used ? 0 : is_long_term ? VA_PICTURE_HEVC_RPS_LT_CURR
            : past ? VA_PICTURE_HEVC_RPS_ST_CURR_BEFORE : VA_PICTURE_HEVC_RPS_ST_CURR_AFTER;
        if ((existing->flags & rps_flags) != expected)
            throw std::invalid_argument("HEVC VA reference category differs from the bitstream RPS");
        if (used)
            (is_long_term ? long_term : past ? before : after).push_back(existing - begin);
        result.references.push_back({existing->picture_id, used});
    };
    for (const auto &ref : nal.short_term)
        bind_reference(std::int64_t(result.picture.poc) + ref.delta_poc, ref.used, false);
    for (const auto &ref : nal.long_term)
        bind_reference(ref.poc, ref.used, true);
    if (nal.type != HevcSliceType::i) {
        auto l0 = before;
        auto l1 = after;
        l0.insert(l0.end(), after.begin(), after.end());
        l1.insert(l1.end(), before.begin(), before.end());
        l0.insert(l0.end(), long_term.begin(), long_term.end());
        l1.insert(l1.end(), long_term.begin(), long_term.end());
        // The VA DPB has no required ordering. It also omits the SPS
        // table, but each VA slice gives the actual references selected
        // from the default lists or by the coded list modifiers.
        const auto sps_begin = before.size() + after.size();
        const auto sps_count = nal.active_sps_long_term > 1 ? nal.active_sps_long_term : 0;
        const auto sps_refs_end = long_term.begin() + sps_count;
        std::vector<std::optional<unsigned>> sps_order(sps_count);
        const auto check_list = [&](const auto &slice, const HevcSlice &coded, unsigned list,
                                   unsigned active, const std::vector<unsigned> &expected) {
            const auto &entries = coded.list_entries[list];
            if (active > 15 || expected.empty() || (coded.active[list] && coded.active[list] != active) ||
                (!entries.empty() && entries.size() != active))
                throw std::invalid_argument("invalid HEVC active reference list extent");
            for (unsigned n = 0; n < active; ++n) {
                const auto index = entries.empty() ? n % expected.size() : entries[n];
                const unsigned actual = slice.RefPicList[list][n];
                if (index >= sps_begin && index < sps_begin + sps_count) {
                    auto &slot = sps_order[index - sps_begin];
                    if (slot == actual)
                        continue;
                    if (slot || std::find(long_term.begin(), sps_refs_end, actual) == sps_refs_end ||
                        std::find(sps_order.begin(), sps_order.end(), actual) != sps_order.end())
                        throw std::invalid_argument("conflicting HEVC SPS long-term reference order");
                    slot = actual;
                } else if (index >= expected.size() || actual != expected[index]) {
                    throw std::invalid_argument("HEVC VA reference ordering differs from the coded slice");
                }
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
        // Unselected positions still have to fit the SPS POC cycles.
        // Leave them unconstrained for the decoder's joint assignment.
        for (const auto slot : sps_order)
            seq.rps.active_sps_long_term_order.emplace_back(
                slot ? std::optional{p.ReferenceFrames[*slot].pic_order_cnt} : std::nullopt);
    }
    result.stream = stream;
    return result;
}

}  // namespace tegra::va
