#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace proj62 {

class Sha256 {
public:
    Sha256();
    void update(const std::uint8_t* data, std::size_t length);
    void update(std::string_view text);
    std::array<std::uint8_t, 32> digest();
    std::string hex_digest();

    static std::string hash_hex(const std::uint8_t* data, std::size_t length);
    static std::string hash_hex(const std::vector<std::uint8_t>& bytes);
    static std::string hash_hex(std::string_view text);

private:
    void transform(const std::uint8_t block[64]);

    std::uint32_t state_[8]{};
    std::uint64_t bit_count_ = 0;
    std::uint8_t buffer_[64]{};
    std::size_t buffer_len_ = 0;
};

} // namespace proj62
