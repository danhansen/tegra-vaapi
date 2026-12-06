#include "fake_nvdec.hpp"
#include "nvdec_vp8.hpp"
#include "nvdec_vp8_setup.hpp"

#include <stdexcept>

namespace {
using namespace tegra;
using namespace tegra::test;

constexpr unsigned golden = 0x430, alternate = 0x434, last = 0x438, current = 0x43c;
constexpr unsigned setup = 0x404, payload = 0x408, probability = 0x540, history = 0x418;

enum class Picture { key, hidden_alt, refresh_golden_and_last, copy_references };

std::vector<std::byte> packet(Picture picture)
{
    const bool key = picture == Picture::key;
    const auto length = key ? 13U : 14U;
    const auto tag = (length << 5) | (picture != Picture::hidden_alt ? 16U : 0U) | unsigned(!key);
    std::vector<std::byte> bytes{std::byte(tag), std::byte(tag >> 8), std::byte(tag >> 16)};
    if (key)
        bytes.insert(bytes.end(), {std::byte{0x9d}, std::byte{0x01}, std::byte{0x2a},
                                  std::byte{0x40}, std::byte{0x01}, std::byte{0xf0}, std::byte{0}});
    const auto start = bytes.size();
    // These Boolean prefix bytes encode the reference operations. The
    // synthetic transport treats macroblock and token data as opaque.
    bytes.resize(start + length);
    bytes[start + 2] = key ? std::byte{0x08} : std::byte{0x20};
    switch (picture) {
    case Picture::key: bytes[start + 3] = std::byte{0x08}; break;
    case Picture::hidden_alt: bytes[start + 3] = std::byte{0x10}; break;
    case Picture::refresh_golden_and_last:
        bytes[start + 3] = std::byte{0x20};
        bytes[start + 4] = std::byte{0xc0};
        break;
    case Picture::copy_references: bytes[start + 3] = std::byte{0x0a}; break;
    }
    bytes.push_back(std::byte{0x80});
    return bytes;
}

template<class Error, class Run>
void reject(Run run)
{
    try {
        run();
        std::abort();
    } catch (const Error &) {}
}

void check_payload(FakeDrm &fake, const std::vector<std::byte> &bytes, unsigned prefix)
{
    const auto expected = std::vector<std::byte>(bytes.begin() + prefix, bytes.end());
    CHECK(fake.read_binding(payload, expected.size()) == expected);
    CHECK(fake.binding(payload).flags == 0 && fake.binding(payload).shift == 8);
    CHECK(fake.binding(setup).permissions == DRM_TEGRA_CHANNEL_MAP_READ_WRITE);
    CHECK(fake.method_value(0x200) == 5 && fake.method_value(0x400) == 0x55);
}

void check_initial_scratch(const FakeDrm &fake)
{
    const auto seed = vp8_xavier_probability_seed();
    const auto stored = fake.read_binding(probability, nvdec_vp8_probability_bytes);
    CHECK(std::equal(seed.begin(), seed.end(), stored.begin()));
    CHECK(std::all_of(stored.begin() + seed.size(), stored.end(),
                      [](std::byte byte) { return byte == std::byte{0}; }));
    CHECK(fake.binding(history).mapping == fake.binding(probability).mapping);
    CHECK(fake.binding(history).offset == nvdec_vp8_probability_bytes);
    CHECK(fake.binding(probability).permissions == DRM_TEGRA_CHANNEL_MAP_READ_WRITE);
    CHECK(fake.binding(history).flags == 0 && fake.binding(probability).flags == 0);
    const auto hist = fake.read_binding(history, vp8_history_bytes(320));
    CHECK(std::all_of(hist.begin(), hist.end(), [](std::byte byte) { return byte == std::byte{0}; }));
}

void check_transport()
{
    FakeDrm fake;
    {
        NvdecVp8 decoder(fake.device());
        const auto key = packet(Picture::key);
        const auto first = decoder.decode(key);
        check_payload(fake, key, 10);
        check_initial_scratch(fake);
        const auto layout = first.layout;
        CHECK(layout.width == 320 && layout.height == 240 && layout.stride == 320 &&
              layout.block_height == 1 && layout.uv_offset == 131072 && first.visible);
        const auto first_mapping = fake.binding(current).mapping;
        for (unsigned slot : {golden, alternate, last, current}) {
            const auto y = fake.binding(slot);
            const auto uv = fake.binding(slot + 0x44);
            CHECK(y.mapping == first_mapping && uv.mapping == y.mapping);
            CHECK(y.flags == DRM_TEGRA_SUBMIT_RELOC_SECTOR_LAYOUT && uv.flags == y.flags);
            CHECK(y.shift == 8 && uv.shift == 8 && y.offset == 0 && uv.offset == layout.uv_offset);
        }
        CHECK(fake.method_value(0x40c) == 0);

        auto malformed = key;
        malformed.pop_back(); // No token partition.
        reject<std::invalid_argument>([&] { decoder.decode(malformed); });
        CHECK(fake.submits == 1);

        // Model firmware updating opaque entropy and history memory.
        // The inter-picture submission must preserve both allocations.
        const auto common = fake.binding(probability).mapping;
        fake.write_binding_byte(probability, 0x4cb, std::byte{0xa5});
        fake.write_binding_byte(history, 0, std::byte{0x5a});
        const auto hidden_packet = packet(Picture::hidden_alt);
        const auto hidden = decoder.decode(hidden_packet);
        CHECK(!hidden.visible && fake.method_value(0x40c) == 1);
        check_payload(fake, hidden_packet, 3);
        CHECK(fake.binding(probability).mapping == common);
        CHECK(fake.read_binding(probability, 0x4cc).back() == std::byte{0xa5});
        CHECK(fake.read_binding(history, 1).front() == std::byte{0x5a});
        const auto hidden_mapping = fake.binding(current).mapping;
        CHECK(hidden_mapping != first_mapping && fake.binding(alternate).mapping == first_mapping);

        const auto refreshed = decoder.decode(packet(Picture::refresh_golden_and_last));
        CHECK(refreshed.visible);
        CHECK(fake.binding(alternate).mapping == hidden_mapping && fake.binding(golden).mapping == first_mapping);
        const auto refreshed_mapping = fake.binding(current).mapping;
        decoder.decode(packet(Picture::copy_references));
        CHECK(fake.binding(alternate).mapping == hidden_mapping);
        CHECK(fake.binding(golden).mapping == refreshed_mapping && fake.binding(last).mapping == refreshed_mapping);

        // The ordered copies make all three references alias the golden
        // generation. Keep this old job state through an ambiguous wait.
        fake.outcome = Outcome::no_status;
        reject<std::runtime_error>([&] { decoder.decode(packet(Picture::copy_references)); });
        CHECK(fake.binding(golden).mapping == refreshed_mapping &&
              fake.binding(alternate).mapping == refreshed_mapping && fake.binding(last).mapping == refreshed_mapping);
        CHECK(refreshed.poisoned() && !hidden.poisoned() && !first.poisoned() && fake.last_job_mapped());
        reject<std::logic_error>([&] { decoder.decode(key); });
        CHECK(fake.submits == 5 && fake.waits == 5);
    }
    CHECK(fake.empty());
}

void check_key_reseed()
{
    FakeDrm fake;
    {
        NvdecVp8 decoder(fake.device());
        const auto key = packet(Picture::key);
        const auto first = decoder.decode(key);
        const auto common = fake.binding(probability).mapping;
        fake.write_binding_byte(probability, 0, std::byte{0});
        fake.write_binding_byte(history, 0, std::byte{1});
        const auto active = decoder.decode(key);
        CHECK(common == fake.binding(probability).mapping);
        check_initial_scratch(fake);

        fake.outcome = Outcome::macroblock_error;
        reject<std::runtime_error>([&] { decoder.decode(packet(Picture::hidden_alt)); });
        CHECK(!first.poisoned() && !active.poisoned());
        reject<std::invalid_argument>([&] { decoder.decode(packet(Picture::hidden_alt)); });
        fake.outcome = Outcome::success;
        CHECK(decoder.decode(key).visible);
        check_initial_scratch(fake);
        CHECK(fake.submits == 4 && fake.waits == 4);
    }
    CHECK(fake.empty());
}

}  // namespace

int main()
{
    check_transport();
    check_key_reseed();
}
