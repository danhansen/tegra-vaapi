#include "nvdec_h264.hpp"
#include "nvdec_hevc.hpp"
#include "nvdec_vp9.hpp"

#include "fake_nvdec.hpp"

#include <stdexcept>

namespace {

using namespace tegra::test;

template<class Error, class Run>
void reject(Run run)
{
    try {
        run();
        std::abort();
    } catch (const Error &) {}
}

void check_vp9(Outcome failure)
{
    FakeDrm fake;
    {
        auto device = fake.device();
        tegra::NvdecVp9 decoder(device);
        const auto key = vp9_packet(true);
        const auto inter = vp9_packet(false);
        const auto first = decoder.decode(key);
        CHECK(first.size() == 1 && !first.front().poisoned());

        fake.outcome = failure;
        reject<std::runtime_error>([&] { decoder.decode(inter); });
        CHECK(fake.submits == 2);
        fake.outcome = Outcome::success;
        if (failure == Outcome::macroblock_error || failure == Outcome::statistics_only) {
            CHECK(!first.front().poisoned());
            reject<std::invalid_argument>([&] { decoder.decode(inter); });
            CHECK(decoder.decode(key).size() == 1 && fake.submits == 3);
        } else {
            CHECK(fake.last_job_mapped());
            CHECK(first.front().poisoned());
            reject<std::logic_error>([&] { decoder.decode(key); });
            CHECK(fake.submits == 2);
            CHECK(fake.waits == (failure == Outcome::failed_submit ? 1 : 2));
        }
    }
    CHECK(fake.empty());
}

void check_h264()
{
    const auto stream = [](std::byte nal) {
        const std::array header{nal, std::byte{0x80}};
        tegra::H264Slices slices(64, 2);
        slices.append(tegra::SlicePiece::complete, header.data(), header.size(), 0, header.size());
        return slices.finish();
    };
    FakeDrm fake;
    {
        tegra::NvdecH264 decoder(fake.device(), 2, 320, 240);
        const auto first = decoder.decode(stream(std::byte{0x65}), {});
        CHECK(first.macroblocks == 300 && !first.pixels->poisoned());
        tegra::H264Picture predictive;
        predictive.id = 2;
        predictive.idr = false;
        predictive.frame_number = 1;
        predictive.refs.push_back({1, first.pixels, 0, 0, 0, false});
        fake.outcome = Outcome::no_status;
        reject<std::runtime_error>([&] { decoder.decode(stream(std::byte{0x41}), predictive); });
        CHECK(first.pixels->poisoned() && fake.last_job_mapped() && decoder.requires_reset());
        CHECK(fake.submits == 2 && fake.waits == 2);
    }
    CHECK(fake.empty());
    fake.outcome = Outcome::success;
    {
        tegra::NvdecH264 decoder(fake.device(), 0, 320, 240, false);
        tegra::H264Picture top;
        top.controls.frame_mbs_only = false;
        top.field = 1;
        auto bottom = top;
        bottom.field = 2;
        bottom.idr = false;
        bottom.refs.push_back({1, nullptr, 0, 0, 0, false, 1, true});
        const auto first_stream = stream(std::byte{0x65});
        const auto second_stream = stream(std::byte{0x41});
        const auto before = fake.nvdec_submits.load();
        reject<std::invalid_argument>([&] { decoder.decode(first_stream, top); });
        auto wrong_parity = bottom;
        wrong_parity.field = 1;
        reject<std::invalid_argument>([&] {
            decoder.decode_fields(first_stream, top, second_stream, wrong_parity);
        });
        CHECK(fake.nvdec_submits == before);
        const auto result = decoder.decode_fields(first_stream, top, second_stream, bottom);
        CHECK(fake.nvdec_submits == before + 2 && result.macroblocks == 320);
        const auto second_config = fake.read_binding(0x404, 196);
        CHECK((std::to_integer<unsigned>(second_config[176]) & 0xe0) == 0xe0);
        CHECK((std::to_integer<unsigned>(second_config[193]) & 0x30) == 0x10);
    }
    CHECK(fake.empty());
}

void check_hevc(Outcome failure)
{
    const std::vector<std::byte> idr{
        std::byte{0}, std::byte{0}, std::byte{0}, std::byte{1},
        std::byte{0x26}, std::byte{1}, std::byte{0xac}, std::byte{0x80}};
    BitWriter inter;
    inter.bytes = {std::byte{0}, std::byte{0}, std::byte{0}, std::byte{1}, std::byte{2}, std::byte{1}};
    inter.push(0b11010, 5); // First slice, PPS zero and P slice.
    inter.push(1, 8); // POC 1.
    inter.push(0, 1); // Explicit short-term RPS.
    inter.push(0b010111, 6); // One used negative ref at POC - 1, no positive ref.
    inter.bytes.push_back(std::byte{0x80});

    FakeDrm fake;
    {
        tegra::HevcSequence sequence;
        sequence.width = 320;
        sequence.height = 240;
        tegra::NvdecHevc decoder(fake.device(), 8, sequence.width, sequence.height);
        const auto first = decoder.decode_idr(sequence, idr);
        CHECK(first.intra_blocks == 1200 && !first.pixels->poisoned() && !decoder.requires_reset());
        fake.outcome = failure;
        const tegra::HevcPicture predictive{2, 1, false, true, {1}};
        reject<std::runtime_error>([&] { decoder.decode(sequence, predictive, inter.bytes); });
        CHECK(first.pixels->poisoned() == (failure == Outcome::no_status));
        CHECK(fake.last_job_mapped() && decoder.requires_reset());
        reject<std::logic_error>([&] { decoder.decode_idr(sequence, idr); });
        CHECK(fake.submits == 2 && fake.waits == 2);
    }
    CHECK(fake.empty());
}

}  // namespace

int main()
{
    check_vp9(Outcome::failed_submit);
    check_vp9(Outcome::timeout);
    check_vp9(Outcome::no_status);
    check_vp9(Outcome::macroblock_error);
    check_vp9(Outcome::statistics_only);
    check_h264();
    check_hevc(Outcome::macroblock_error);
    check_hevc(Outcome::no_status);
}
