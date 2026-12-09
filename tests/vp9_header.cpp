#include "vp9_header.hpp"
#include "vp9_probability.hpp"

#include <stdexcept>

namespace {
class Writer {
public:
    void write(unsigned value, unsigned bits)
    {
        while (bits--) {
            if (!position_)
                bytes.push_back(std::byte{0});
            bytes.back() |= static_cast<std::byte>(((value >> bits) & 1) << (7 - position_));
            position_ = (position_ + 1) % 8;
        }
    }

    std::vector<std::byte> bytes;

private:
    unsigned position_ = 0;
};

std::vector<std::byte> intra_picture(bool ten_bit, std::optional<unsigned> reset = std::nullopt)
{
    Writer out;
    out.write(2, 2);
    out.write(unsigned(ten_bit), 2); // Profile low bit then high bit.
    out.write(reset ? 4 : 2, 4); // Hidden non-key or visible key.
    if (reset) {
        out.write(1, 1); // Intra only.
        out.write(*reset, 2);
    }
    out.write(0x498342, 24);
    if (ten_bit)
        out.write(0, 1); // 10 bits.
    if (!reset || ten_bit) {
        out.write(2, 3); // BT.709.
        out.write(0, 1); // Limited range.
    }
    if (reset)
        out.write(0x20, 8); // Refresh slot five only.
    out.write(511, 16);
    out.write(255, 16);
    out.write(ten_bit, 1);
    if (ten_bit) { // Exercise an explicit render size different from the coded size.
        out.write(319, 16);
        out.write(239, 16);
    }
    out.write(3, 2); // Refresh context and frame parallel.
    out.write(reset ? 2 : 0, 2); // Signal slot two on intra-only.
    out.write(21, 6);
    out.write(2, 3);
    out.write(0, 1); // Default loop-filter deltas, disabled.
    out.write(70, 8);
    out.write(0, 3); // No quantizer deltas.
    out.write(0, 1); // No segmentation.
    out.write(1, 1); // Two tile columns.
    out.write(0, 1); // One tile row.
    out.write(2, 16); // Compressed header size.
    const std::byte payload[]{std::byte{0}, std::byte{0}, std::byte{0}, std::byte{0}, std::byte{0}, std::byte{2},
                              std::byte{0xff}, std::byte{1}, std::byte{2}};
    out.bytes.insert(out.bytes.end(), std::begin(payload), std::end(payload));
    return out.bytes;
}

template<class F>
void reject(F run)
{
    try {
        run();
    } catch (const std::invalid_argument &) {
        return;
    }
    throw std::runtime_error("malformed VP9 frame was accepted");
}
}

// Zero update flags let us inspect the selected stored context through
// the normal prepare/commit interface without a dependency on hardware.
void check_context_resets()
{
    constexpr unsigned observation = 1440; // First transform coefficient probability.
    const std::vector<std::byte> bytes(128, std::byte{0});
    const auto make_frame = [](unsigned slot) {
        tegra::Vp9Frame frame;
        frame.key = false;
        frame.context = slot;
        frame.compressed_bytes = 128;
        return frame;
    };
    auto read = [&](const auto &contexts, const auto &frame) {
        return contexts.prepare(bytes, frame).table[observation];
    };
    const auto slot_zero = make_frame(0);
    const auto slot_two = make_frame(2);
    auto key = slot_zero;
    key.key = true;
    const auto default_value = read(tegra::Vp9ForwardContexts{}, key);
    reject([&] { read(tegra::Vp9ForwardContexts{}, slot_zero); });
    const auto zero_value = static_cast<std::byte>((std::to_integer<unsigned>(default_value) + 1) % 255 + 1);
    const auto two_value = static_cast<std::byte>((std::to_integer<unsigned>(default_value) + 2) % 255 + 1);
    auto seed = [&](auto &contexts, auto frame, std::byte value) {
        auto probabilities = contexts.prepare(bytes, frame);
        probabilities.table[observation] = value;
        frame.refresh_context = true;
        contexts.commit(frame, probabilities);
    };
    for (unsigned signal : {0U, 2U})
        for (unsigned mode = 0; mode < 4; ++mode) {
            tegra::Vp9ForwardContexts contexts;
            contexts.commit(key, contexts.prepare(bytes, key));
            seed(contexts, slot_zero, zero_value);
            seed(contexts, slot_two, two_value);
            auto intra = make_frame(signal);
            intra.intra_only = true;
            intra.reset_context = mode;
            const auto expected_zero = mode == 3 || (mode == 2 && signal == 0) ? default_value : zero_value;
            const auto expected_two = mode == 3 || (mode == 2 && signal == 2) ? default_value : two_value;
            if (read(contexts, intra) != expected_zero)
                throw std::runtime_error("VP9 intra-only selected the wrong entropy base");
            if (mode == 3 || (mode == 2 && signal == 0)) {
                if (read(tegra::Vp9ForwardContexts{}, intra) != default_value)
                    throw std::runtime_error("VP9 independent intra-only failed to restore the entropy base");
            } else {
                reject([&] { read(tegra::Vp9ForwardContexts{}, intra); });
            }
            tegra::validate_vp9_forward_header(bytes, intra);
            contexts.commit(intra, contexts.prepare(bytes, intra));
            if (read(contexts, slot_zero) != expected_zero || read(contexts, slot_two) != expected_two)
                throw std::runtime_error("VP9 intra-only reset changed the wrong saved context");
            seed(contexts, intra, two_value);
            if (read(contexts, slot_zero) != two_value)
                throw std::runtime_error("VP9 intra-only refresh did not update context zero");
        }
}

int main()
{
    check_context_resets();
    for (bool ten_bit : {false, true}) {
        auto packet = intra_picture(ten_bit);
        const auto frame = tegra::parse_vp9_keyframe(packet);
        if (frame.width != 512 || frame.height != 256 || frame.depth != (ten_bit ? 10U : 8U) ||
            frame.quantizer != 70 || frame.filter_level != 21 || !frame.show_frame ||
            frame.tiles.size() != 2 || frame.tiles[0].width_sb != 4 || frame.tiles[1].width_sb != 4 ||
            frame.tiles[0].bytes != 2 || frame.tiles[1].bytes != 1 ||
            frame.tiles[0].offset != frame.header_bytes + frame.compressed_bytes + 4)
            return 1;
        for (unsigned mode = 0; mode < 4; ++mode) {
            const auto hidden = intra_picture(ten_bit, mode);
            const auto intra = tegra::parse_vp9_frame(hidden, {});
            if (!intra.is_intra() || !intra.intra_only || intra.key || intra.show_frame ||
                intra.width != frame.width || intra.height != frame.height || intra.depth != frame.depth ||
                intra.context != 2 || intra.reset_context != mode || intra.refresh_refs != 0x20 ||
                intra.color_space != (ten_bit ? 2U : 1U))
                return 1;
            reject([&] { tegra::parse_vp9_keyframe(hidden); });
        }
        auto indexed = packet;
        indexed.insert(indexed.end(), {std::byte{0x89}, std::byte{0xc1},
                                       static_cast<std::byte>(packet.size()), std::byte{1}, std::byte{0xc1}});
        const auto ranges = tegra::split_vp9_packet(indexed);
        if (ranges.size() != 2 || ranges[0].offset != 0 || ranges[0].bytes != packet.size() ||
            ranges[1].offset != packet.size() || ranges[1].bytes != 1)
            return 1;
        reject([&] { tegra::parse_vp9_keyframe(indexed); });
        auto unmatched = indexed;
        unmatched[unmatched.size() - 4] = std::byte{0};
        reject([&] { tegra::split_vp9_packet(unmatched); });
        auto zero = indexed;
        zero[zero.size() - 2] = std::byte{0};
        reject([&] { tegra::split_vp9_packet(zero); });
        auto oversized = indexed;
        oversized[oversized.size() - 2] = std::byte{2};
        reject([&] { tegra::split_vp9_packet(oversized); });
        auto undersized = indexed;
        undersized[undersized.size() - 3] = static_cast<std::byte>(packet.size() - 1);
        reject([&] { tegra::split_vp9_packet(undersized); });

        tegra::Vp9ReferenceMap slots{};
        slots[1] = tegra::vp9_reference_geometry(frame);
        const auto tag = static_cast<std::byte>(0x89 | (ten_bit ? 0x10 : 0));
        const auto shown = tegra::parse_vp9_frame({tag}, slots);
        if (shown.display_reference != 1 || !shown.show_frame || shown.key || shown.refresh_refs ||
            shown.width != frame.width || shown.height != frame.height || shown.depth != frame.depth)
            return 1;
        reject([&] { tegra::parse_vp9_frame({tag}, {}); });
        if (tegra::parse_vp9_frame({tag, std::byte{0}}, slots).display_reference != 1)
            return 1;
        reject([&] { tegra::parse_vp9_frame({tag, std::byte{1}}, slots); });

        auto truncated = packet;
        truncated.pop_back();
        reject([&] { tegra::parse_vp9_keyframe(truncated); });
        auto bad_length = packet;
        bad_length[frame.header_bytes + frame.compressed_bytes + 3] = std::byte{255};
        reject([&] { tegra::parse_vp9_keyframe(bad_length); });
        auto bad_marker = packet;
        bad_marker[frame.header_bytes] |= std::byte{128};
        reject([&] { tegra::parse_vp9_keyframe(bad_marker); });
        packet[0] |= std::byte{8}; // show_existing_frame.
        reject([&] { tegra::parse_vp9_keyframe(packet); });
    }
}
