#pragma once

#include "../../contracts/workspace_io.hpp"

#include <algorithm>
#include <mutex>
#include <unordered_map>

namespace proj62 {

class MemoryWorkspace final : public WorkspaceIo {
public:
    OpenResult open(const std::string& branch, const std::string& path,
                    bool writable, const Actor&) override {
        if (branch != "main" || path != "sample.bin") {
            return {Status::not_found};
        }
        std::lock_guard lock(mutex_);
        const auto id = next_handle_++;
        handles_.emplace(id, writable);
        return {Status::ok, 1, id};
    }

    ReadResult read(OpenId open, std::uint64_t offset, std::uint64_t length,
                    const Actor&) override {
        std::lock_guard lock(mutex_);
        if (!handles_.contains(open)) {
            return {Status::invalid_open, {}, {}, {}};
        }
        const auto start = std::min<std::uint64_t>(offset, content_.size());
        const auto count = std::min<std::uint64_t>(length, content_.size() - start);
        return {Status::ok, Bytes(content_.begin() + start, content_.begin() + start + count),
                version_, ++sequence_};
    }

    WriteResult write(OpenId open, std::uint64_t offset, const Bytes& bytes,
                      const Actor&) override {
        std::lock_guard lock(mutex_);
        const auto handle = handles_.find(open);
        if (handle == handles_.end()) {
            return {Status::invalid_open, 0, {}, {}, {}};
        }
        if (!handle->second) {
            return {Status::access_denied, 0, {}, {}, {}};
        }
        if (offset > content_.size() || bytes.size() > content_.size() - offset) {
            return {Status::io_error, 0, {}, {}, {}};
        }
        const auto before = version_;
        auto after = "v" + std::to_string(revision_ + 1);
        WriteResult result{Status::ok, bytes.size(), before, after, sequence_ + 1};
        std::copy(bytes.begin(), bytes.end(), content_.begin() + offset);
        version_ = std::move(after);
        ++revision_;
        ++sequence_;
        return result;
    }

    Status close(OpenId open) override {
        std::lock_guard lock(mutex_);
        return handles_.erase(open) ? Status::ok : Status::invalid_open;
    }

    static constexpr std::size_t file_size = 4;

private:
    std::mutex mutex_;
    Bytes content_{'A', 'B', 'C', 'D'};
    std::string version_ = "v1";
    std::uint64_t revision_ = 1;
    std::uint64_t sequence_ = 0;
    OpenId next_handle_ = 1;
    std::unordered_map<OpenId, bool> handles_;
};

} // namespace proj62
