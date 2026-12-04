// SPDX-License-Identifier: GPL-3.0-or-later
// Agent-Versioned-Workspace (proj62, BJTU ZHXZ Team)
#pragma once

#include "workspace_io.hpp"
#include <cstddef>
#include <string_view>
#include <utility>

namespace proj62 {

// One backend instance represents the branch mounted by one Windows volume.
class WorkspaceBackend : public WorkspaceIo {
public:
    struct Times {
        std::uint64_t created = 0;
        std::uint64_t accessed = 0;
        std::uint64_t written = 0;
        std::uint64_t changed = 0;
    };
    struct FileInfo {
        FileId id;
        std::size_t size;
        bool directory;
        std::uint32_t attributes;
        Times times;
        std::size_t allocated = 0;
    };
    struct NamespaceResult {
        Status status;
        std::uint64_t revision = 0;
        std::uint64_t sequence = 0;
        FileId replaced = 0;
    };

    static constexpr std::size_t allocation_unit = 4096;
    static constexpr std::size_t max_file_size = 16 * 1024 * 1024;
    static constexpr std::size_t capacity = 64 * 1024 * 1024;
    static constexpr std::size_t allocation_size(std::size_t size) {
        return (size + allocation_unit - 1) / allocation_unit * allocation_unit;
    }

    virtual OpenResult open_file(std::wstring_view path, bool writable, FileInfo* info = nullptr,
                                 const Actor& actor = {}) = 0;
    virtual OpenResult create(std::wstring_view path, bool writable, bool directory,
                              std::uint32_t attributes, const Actor& actor = {}) = 0;
    virtual std::optional<FileInfo> lookup(std::wstring_view path) = 0;
    virtual FileInfo info(OpenId open) = 0;
    virtual FileInfo set_basic_info(OpenId open, std::uint32_t attributes, const Times& times) = 0;
    virtual std::vector<std::pair<std::wstring, FileInfo>> directory(OpenId open,
                                                                   const wchar_t* marker) = 0;
    virtual std::optional<std::pair<std::wstring, FileInfo>> directory_entry(
        OpenId open, std::wstring_view name) = 0;
    // Append offset and before/after versions must be obtained in the same transaction.
    virtual WriteResult write_file(OpenId open, std::uint64_t offset, const Bytes& bytes,
                                    bool append, bool constrained,
                                    std::uint64_t* written_at = nullptr, const Actor& actor = {}) = 0;
    virtual WriteResult truncate(OpenId open) = 0;
    // Allocation changes can keep the content version. EOF changes publish one revision.
    virtual WriteResult resize(OpenId open, std::uint64_t size, bool allocation_only) = 0;
    virtual NamespaceResult rename(OpenId open, std::wstring_view old_name, std::wstring new_name,
                                    bool replace, std::size_t max_path_length) = 0;
    virtual Status set_directory_delete(OpenId open, std::wstring_view name, bool enabled) = 0;
    virtual NamespaceResult unlink(OpenId open, std::wstring_view name) = 0;
    // open == 0 requests a volume flush. The backend defines its durability guarantee.
    virtual Status flush(OpenId open) = 0;
    virtual std::size_t free_space() = 0;
};

} // namespace proj62
