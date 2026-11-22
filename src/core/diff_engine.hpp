#pragma once

#include "../../contracts/workspace_io.hpp"

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace proj62::core {

bool is_binary_content(const Bytes& data);

std::string build_unified_text_diff(const std::string& old_label,
                                    const std::string& new_label,
                                    const Bytes& old_bytes,
                                    const Bytes& new_bytes);

std::vector<std::pair<std::uint64_t, std::uint64_t>> build_binary_changed_ranges(
    const Bytes& old_bytes, const Bytes& new_bytes, std::size_t max_ranges = 64);

} // namespace proj62::core
