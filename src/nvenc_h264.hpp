#pragma once

#include "h264_headers.hpp"
#include "vic.hpp"

#include <memory>
#include <mutex>
#include <vector>

namespace tegra {

// One direct Xavier encoder session. This path currently programs a
// progressive H.264 Main IDR for every submitted picture.
struct NvencIdrParameters {
    H264MainHeaders headers{320, 240, 21, 8, 8, 4, 4};
    unsigned qp = 25;
    std::optional<unsigned> idr_pic_id;
    bool repair_repeated_idr_id = false;
};

class NvencH264 {
public:
    explicit NvencH264(std::shared_ptr<const DrmDevice> device);
    ~NvencH264();

    static BlockLinear420 input_layout();
    std::vector<std::byte> encode_idr(Vic42 &vic, std::shared_ptr<GemBuffer> source,
                                      Nv12Layout source_layout,
                                      const NvencIdrParameters &parameters = {},
                                      std::shared_ptr<GemBuffer> reconstruction = {});

private:
    struct Workspace;
    std::shared_ptr<const DrmDevice> device_;
    std::shared_ptr<EngineChannel> channel_;
    Syncpoint sync_;
    std::unique_ptr<Workspace> workspace_;
    std::unique_ptr<ChannelMapping> pending_input_, pending_reconstruction_;
    std::mutex mutex_;
    unsigned index_ = 0;
    std::optional<unsigned> last_idr_;
};

}  // namespace tegra
