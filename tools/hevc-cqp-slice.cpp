#include "hevc_slice.hpp"

#include <array>
#include <charconv>
#include <cstdio>
#include <exception>
#include <string_view>

int main(int argc, char **argv)
{
    if (argc != 3) {
        std::fprintf(stderr, "usage: %s CLIENT_POC_BITS CLIENT_INITIAL_QP < NATIVE_SLICE > CLIENT_SLICE\n", argv[0]);
        return 2;
    }
    unsigned poc_bits = 0;
    int initial_qp = 0;
    const auto poc = std::string_view{argv[1]};
    const auto qp = std::string_view{argv[2]};
    const auto a = std::from_chars(poc.data(), poc.data() + poc.size(), poc_bits);
    const auto b = std::from_chars(qp.data(), qp.data() + qp.size(), initial_qp);
    if (a.ec != std::errc{} || a.ptr != poc.data() + poc.size() ||
        b.ec != std::errc{} || b.ptr != qp.data() + qp.size())
        return 2;
    try {
        std::vector<std::byte> slice;
        std::array<std::byte, 4096> chunk;
        while (const auto count = std::fread(chunk.data(), 1, chunk.size(), stdin))
            slice.insert(slice.end(), chunk.begin(), chunk.begin() + count);
        if (std::ferror(stdin))
            return 1;
        std::vector<std::byte> output;
        tegra::append_translated_hevc_cqp_slice(output, slice.data(), slice.size(), poc_bits, initial_qp);
        return std::fwrite(output.data(), 1, output.size(), stdout) == output.size() ? 0 : 1;
    } catch (const std::exception &error) {
        std::fprintf(stderr, "%s\n", error.what());
        return 1;
    }
}
