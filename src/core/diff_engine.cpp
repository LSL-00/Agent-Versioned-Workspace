#include "diff_engine.hpp"
#include "path_utils.hpp"

#include <algorithm>
#include <sstream>

namespace proj62::core {

namespace {

// Split into raw lines PRESERVING exact line endings (\r\n vs \n vs missing trailing newline)
// so CRLF or trailing-newline changes always produce visible diff output (fixes P2-2).
std::vector<std::string> split_lines_exact(const Bytes& data) {
    std::vector<std::string> lines;
    if (data.empty()) return lines;
    std::size_t start = 0;
    for (std::size_t i = 0; i < data.size(); ++i) {
        if (data[i] == '\n') {
            lines.emplace_back(reinterpret_cast<const char*>(data.data() + start), i - start + 1);
            start = i + 1;
        }
    }
    if (start < data.size()) {
        lines.emplace_back(reinterpret_cast<const char*>(data.data() + start), data.size() - start);
    }
    return lines;
}

std::string format_diff_line(std::string_view raw) {
    std::string out;
    out.reserve(raw.size() + 8);
    bool has_lf = false;
    for (std::size_t i = 0; i < raw.size(); ++i) {
        if (raw[i] == '\r' && i + 1 < raw.size() && raw[i + 1] == '\n') {
            out += "\\r";
            has_lf = true;
            ++i;
        } else if (raw[i] == '\n') {
            has_lf = true;
        } else {
            out.push_back(raw[i]);
        }
    }
    out.push_back('\n');
    if (!has_lf) {
        out += "\\ No newline at end of file\n";
    }
    return out;
}

struct EditOp {
    char kind; // ' ', '-', '+'
    std::string line;
};

} // namespace

bool is_binary_content(const Bytes& data) {
    if (data.empty()) return false;
    std::size_t control_bytes = 0;
    const std::size_t sample = (std::min)(data.size(), static_cast<std::size_t>(8192));
    for (std::size_t i = 0; i < sample; ++i) {
        const std::uint8_t b = data[i];
        if (b == 0) return true;
        if (b < 0x20u && b != '\t' && b != '\r' && b != '\n') ++control_bytes;
    }
    const std::string_view sv(reinterpret_cast<const char*>(data.data()), data.size());
    if (!is_valid_utf8(sv)) return true;
    return control_bytes * 10 > sample;
}

std::string build_unified_text_diff(const std::string& old_label,
                                    const std::string& new_label,
                                    const Bytes& old_bytes,
                                    const Bytes& new_bytes) {
    if (old_bytes == new_bytes) return {};
    const auto a = split_lines_exact(old_bytes);
    const auto b = split_lines_exact(new_bytes);

    std::vector<EditOp> script;
    const std::size_t m = a.size();
    const std::size_t n = b.size();

    if (m * n <= 4'000'000) {
        std::vector<std::uint32_t> dp((m + 1) * (n + 1), 0);
        const auto at = [n](std::size_t i, std::size_t j) { return i * (n + 1) + j; };
        for (std::size_t i = m; i > 0; --i) {
            for (std::size_t j = n; j > 0; --j) {
                if (a[i - 1] == b[j - 1]) {
                    dp[at(i - 1, j - 1)] = dp[at(i, j)] + 1;
                } else {
                    dp[at(i - 1, j - 1)] = (std::max)(dp[at(i, j - 1)], dp[at(i - 1, j)]);
                }
            }
        }
        std::size_t i = 0;
        std::size_t j = 0;
        while (i < m && j < n) {
            if (a[i] == b[j]) {
                script.push_back({' ', a[i]});
                ++i;
                ++j;
            } else if (dp[at(i + 1, j)] >= dp[at(i, j + 1)]) {
                script.push_back({'-', a[i]});
                ++i;
            } else {
                script.push_back({'+', b[j]});
                ++j;
            }
        }
        while (i < m) script.push_back({'-', a[i++]});
        while (j < n) script.push_back({'+', b[j++]});
    } else {
        std::size_t prefix = 0;
        while (prefix < m && prefix < n && a[prefix] == b[prefix]) {
            script.push_back({' ', a[prefix]});
            ++prefix;
        }
        std::size_t suffix = 0;
        while (suffix < (m - prefix) && suffix < (n - prefix) &&
               a[m - 1 - suffix] == b[n - 1 - suffix]) {
            ++suffix;
        }
        for (std::size_t i = prefix; i < m - suffix; ++i) script.push_back({'-', a[i]});
        for (std::size_t j = prefix; j < n - suffix; ++j) script.push_back({'+', b[j]});
        for (std::size_t k = 0; k < suffix; ++k) script.push_back({' ', a[m - suffix + k]});
    }

    std::ostringstream out;
    out << "--- " << old_label << '\n';
    out << "+++ " << new_label << '\n';
    out << "@@ -1," << m << " +1," << n << " @@\n";
    for (const auto& op : script) {
        out << op.kind << format_diff_line(op.line);
    }
    return out.str();
}

std::vector<std::pair<std::uint64_t, std::uint64_t>> build_binary_changed_ranges(
    const Bytes& old_bytes, const Bytes& new_bytes, std::size_t max_ranges) {
    std::vector<std::pair<std::uint64_t, std::uint64_t>> ranges;
    const std::size_t max_len = (std::max)(old_bytes.size(), new_bytes.size());
    std::size_t i = 0;
    while (i < max_len && ranges.size() < max_ranges) {
        const bool same = (i < old_bytes.size() && i < new_bytes.size() && old_bytes[i] == new_bytes[i]);
        if (same) {
            ++i;
            continue;
        }
        const std::size_t start = i;
        while (i < max_len) {
            const bool cur_same = (i < old_bytes.size() && i < new_bytes.size() && old_bytes[i] == new_bytes[i]);
            if (cur_same) break;
            ++i;
        }
        ranges.emplace_back(static_cast<std::uint64_t>(start), static_cast<std::uint64_t>(i - start));
    }
    return ranges;
}

} // namespace proj62::core
