#pragma once

#include <va/va.h>

#include <cstddef>
#include <cstring>
#include <optional>
#include <type_traits>
#include <vector>

namespace tegra::va {

// A single parameter record may be supplied once per picture.
template<class T>
VAStatus read_record(std::optional<T> &record, unsigned element_size, const std::vector<std::byte> &bytes)
{
    static_assert(std::is_trivially_copyable_v<T>);
    if (record || element_size != sizeof(T) || bytes.size() != sizeof(T))
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    std::memcpy(&record.emplace(), bytes.data(), sizeof(T));
    return VA_STATUS_SUCCESS;
}

template<class T>
VAStatus read_misc(std::optional<T> &record, const std::vector<std::byte> &bytes)
{
    static_assert(std::is_trivially_copyable_v<T>);
    constexpr auto offset = sizeof(VAEncMiscParameterBuffer);
    if (record || bytes.size() != offset + sizeof(T))
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    std::memcpy(&record.emplace(), bytes.data() + offset, sizeof(T));
    return VA_STATUS_SUCCESS;
}

}  // namespace tegra::va
