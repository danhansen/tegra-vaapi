#pragma once

#include "h264_headers.hpp"
#include "vic.hpp"

#include <memory>
#include <mutex>
#include <vector>

namespace tegra {

// Progressive H.264 Main constant-QP picture parameters.
struct NvencIdrParameters {
    H264MainHeaders headers{320, 240, 21, 8, 8, 4, 4};
    unsigned qp = 25;
    std::optional<unsigned> idr_pic_id;
    bool repair_repeated_idr_id = false;
};

struct NvencH264Result {
    std::vector<std::byte> packet;
    unsigned intra_macroblocks, inter_macroblocks, average_qp;
};

class NvencH264 {
public:
    explicit NvencH264(std::shared_ptr<const DrmDevice> device);
    ~NvencH264();

    static BlockLinear420 input_layout();
    NvencH264Result encode_idr(Vic42 &vic, std::shared_ptr<GemBuffer> source,
                                      Nv12Layout source_layout,
                                      const NvencIdrParameters &parameters = {},
                                      std::shared_ptr<GemBuffer> reconstruction = {});
    NvencH264Result encode_p(Vic42 &vic, std::shared_ptr<GemBuffer> source,
                                    Nv12Layout source_layout,
                                    const NvencIdrParameters &parameters,
                                    std::shared_ptr<GemBuffer> reconstruction);

private:
    NvencH264Result encode(Vic42 &vic, std::shared_ptr<GemBuffer> source,
                                  Nv12Layout source_layout, const NvencIdrParameters &parameters,
                                  std::shared_ptr<GemBuffer> reconstruction, bool predicted);
    struct Workspace;
    std::shared_ptr<const DrmDevice> device_;
    std::shared_ptr<EngineChannel> channel_;
    Syncpoint sync_;
    std::unique_ptr<Workspace> workspace_;
    std::unique_ptr<ChannelMapping> pending_input_, pending_reconstruction_, pending_reference_;
    std::mutex mutex_;
    unsigned index_ = 0;
    std::optional<unsigned> last_idr_;
    std::shared_ptr<GemBuffer> last_reconstruction_;
    unsigned gop_frame_ = 0;
    std::vector<std::byte> active_headers_;
    bool ip_sequence_ = false;
};

}  // namespace tegra
