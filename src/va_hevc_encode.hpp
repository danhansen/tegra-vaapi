#pragma once

#include "nvenc_hevc.hpp"

#include <va/va.h>
#include <va/va_enc_hevc.h>

namespace tegra::va {

struct HevcEncodeParameters {
    unsigned width, height, level;
    int qp;
    unsigned poc;
    unsigned frame_rate = 0;
    std::optional<NvencRateControl> rate{};
    bool reset_rate = false;
    std::optional<NvencHevcOrder> order{};
    std::optional<NvencHevcVui> vui{};
    HevcPackedPrefix prefix{};
    NvencHevcCoding coding = NvencHevcCoding::cu8;
    unsigned intra_period = 0;
    std::shared_ptr<const HevcCqpClientHeaders> client_headers;
};

struct HevcEncodeInput {
    std::optional<VAEncSequenceParameterBufferHEVC> sequence;
    std::optional<VAEncPictureParameterBufferHEVC> picture;
    std::optional<VAEncSliceParameterBufferHEVC> slice;
    std::optional<std::uint32_t> frame_rate;
    std::optional<VAEncMiscParameterRateControl> rate_control;
    std::optional<VAEncMiscParameterHRD> hrd;

    std::optional<VAEncPackedHeaderParameterBuffer> packed_parameter;
    HevcPackedPrefix prefix;
    std::shared_ptr<const HevcCqpClientHeaders> client_headers;

    VAStatus append(VABufferType type, unsigned size, const std::vector<std::byte> &bytes, unsigned packed_modes);
    HevcEncodeParameters finish(const VAEncSequenceParameterBufferHEVC &seq, NvencHevcFormat format,
                                unsigned width, unsigned height, unsigned previous_rate) const;
};

std::optional<NvencHevcVui> hevc_encode_vui(const VAEncSequenceParameterBufferHEVC &seq);
NvencRateControl hevc_rate_control(unsigned mode, const VAEncSequenceParameterBufferHEVC &sequence,
                                  unsigned frame_rate, const VAEncMiscParameterRateControl &rate,
                                  const std::optional<VAEncMiscParameterHRD> &hrd);

}  // namespace tegra::va
