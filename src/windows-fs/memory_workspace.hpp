#pragma once

#include "../../contracts/workspace_backend.hpp"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <algorithm>
#include <map>
#include <memory>
#include <mutex>
#include <string_view>
#include <unordered_map>

namespace proj62 {

struct FileNameLess {
    using is_transparent = void;

    bool operator()(std::wstring_view left, std::wstring_view right) const {
        if (left.empty() || right.empty()) return left.empty() && !right.empty();
        return CompareStringOrdinal(left.data(), static_cast<int>(left.size()), right.data(),
                                    static_cast<int>(right.size()), TRUE) == CSTR_LESS_THAN;
    }
};

class MemoryWorkspace final : public WorkspaceBackend {
public:
    OpenResult open(const std::string& branch, const std::string& path,
                    bool writable, const Actor& actor) override {
        if (branch != "main") return {Status::not_found};
        const auto length = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS,
                                                path.c_str(), -1, nullptr, 0);
        if (!length) return {Status::not_found};
        std::wstring name(length, L'\0');
        MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path.c_str(), -1, name.data(), length);
        name.pop_back();
        std::replace(name.begin(), name.end(), L'/', L'\\');
        return open_file(name, writable, nullptr, actor);
    }

    OpenResult open_file(std::wstring_view name, bool writable, FileInfo* info = nullptr,
                         const Actor& = {}) override {
        std::lock_guard lock(mutex_);
        const auto file = files_.find(name);
        if (file == files_.end()) return {Status::not_found};
        if (info) *info = metadata(*file->second);
        return add_handle(file->second, writable && !file->second->directory);
    }

    OpenResult create(std::wstring_view name, bool writable, bool directory, std::uint32_t attributes,
                      const Actor& = {}) override {
        std::lock_guard lock(mutex_);
        if (files_.contains(name)) return {Status::conflict};
        if (!parent_exists(name)) return {Status::not_found};
        const auto file = files_.emplace(name, std::make_shared<File>(next_file_, directory)).first;
        file->second->attributes = normalize_attributes(attributes, directory);
        try {
            if (directory) file->second->directory_path = name;
            auto result = add_handle(file->second, writable && !directory);
            ++next_file_;
            return result;
        } catch (...) {
            files_.erase(file);
            throw;
        }
    }

    std::optional<FileInfo> lookup(std::wstring_view name) {
        std::lock_guard lock(mutex_);
        const auto entry = files_.find(name);
        if (entry == files_.end()) return {};
        return metadata(*entry->second);
    }

    FileInfo info(OpenId open) {
        std::lock_guard lock(mutex_);
        return metadata(*handles_.at(open).file);
    }

    FileInfo set_basic_info(OpenId open, std::uint32_t attributes, const Times& times) {
        std::lock_guard lock(mutex_);
        auto& file = *handles_.at(open).file;
        if (attributes != INVALID_FILE_ATTRIBUTES) {
            file.attributes = normalize_attributes(attributes, file.directory);
        }
        apply_time(file.times.created, times.created);
        apply_time(file.times.accessed, times.accessed);
        apply_time(file.times.written, times.written);
        apply_time(file.times.changed, times.changed);
        return metadata(file);
    }

    std::vector<std::pair<std::wstring, FileInfo>> directory(OpenId open,
                                                             const wchar_t* marker) {
        std::lock_guard lock(mutex_);
        auto prefix = handles_.at(open).file->directory_path;
        if (!prefix.empty()) prefix += L'\\';
        std::vector<std::pair<std::wstring, FileInfo>> entries;
        const auto start = marker ? files_.upper_bound(prefix + marker) : files_.lower_bound(prefix);
        const FileNameLess less;
        for (auto item = start; item != files_.end(); ++item) {
            const auto& [name, file] = *item;
            const auto directory_prefix = std::wstring_view(name).substr(0, prefix.size());
            if (less(prefix, directory_prefix) || less(directory_prefix, prefix)) break;
            const auto child = std::wstring_view(name).substr(prefix.size());
            if (!child.empty() && child.find(L'\\') == std::wstring_view::npos) {
                entries.emplace_back(child, metadata(*file));
            }
        }
        return entries;
    }

    std::optional<std::pair<std::wstring, FileInfo>> directory_entry(OpenId open,
                                                                      std::wstring_view name) {
        std::lock_guard lock(mutex_);
        auto path = handles_.at(open).file->directory_path;
        if (!path.empty()) path += L'\\';
        const auto parent_length = path.size();
        path += name;
        const auto entry = files_.find(path);
        if (entry == files_.end()) return {};
        return std::pair{entry->first.substr(parent_length), metadata(*entry->second)};
    }

    ReadResult read(OpenId open, std::uint64_t offset, std::uint64_t length,
                    const Actor&) override {
        std::lock_guard lock(mutex_);
        const auto handle = handles_.find(open);
        if (handle == handles_.end()) return {Status::invalid_open, {}, {}, {}};
        const auto& file = *handle->second.file;
        if (file.directory) return {Status::access_denied, {}, {}, {}};
        const auto start = std::min<std::uint64_t>(offset, file.content.size());
        const auto count = std::min<std::uint64_t>(length, file.content.size() - start);
        if (!count) return {Status::ok, {}, {}, {}};
        ReadResult result{Status::ok, Bytes(file.content.begin() + start,
                                           file.content.begin() + start + count),
                          version(file.revision), sequence_ + 1};
        ++sequence_;
        return result;
    }

    WriteResult write(OpenId open, std::uint64_t offset, const Bytes& bytes,
                      const Actor& actor) override {
        return write_file(open, offset, bytes, false, false, nullptr, actor);
    }

    WriteResult write_file(OpenId open, std::uint64_t offset, const Bytes& bytes,
                           bool append, bool constrained, std::uint64_t* written_at = nullptr,
                           const Actor& = {}) override {
        std::lock_guard lock(mutex_);
        const auto handle = handles_.find(open);
        if (handle == handles_.end()) return {Status::invalid_open, 0, {}, {}, {}};
        if (!handle->second.writable) return {Status::access_denied, 0, {}, {}, {}};
        auto& file = *handle->second.file;
        if (append) offset = file.content.size();
        auto count = bytes.size();
        if (constrained) {
            if (offset >= file.content.size()) return {Status::ok, 0, {}, {}, {}};
            count = std::min<std::size_t>(count, file.content.size() - offset);
        }
        if (!count) return {Status::ok, 0, {}, {}, {}};
        if (offset > max_file_size || count > max_file_size - offset) {
            return {Status::io_error, 0, {}, {}, {}};
        }
        const auto new_size = std::max<std::size_t>(file.content.size(), offset + count);
        const auto allocation = std::max(file.allocation, allocation_size(new_size));
        const auto growth = allocation - file.allocation;
        if (growth > capacity - allocated_) return {Status::io_error, 0, {}, {}, {}};
        auto result = change(file, count);
        file.content.resize(new_size);
        allocated_ += growth;
        file.allocation = allocation;
        std::copy_n(bytes.begin(), count, file.content.begin() + offset);
        if (written_at) *written_at = offset;
        file.times.written = file.times.changed = current_time();
        ++file.revision;
        ++sequence_;
        return result;
    }

    WriteResult truncate(OpenId open) {
        std::lock_guard lock(mutex_);
        const auto handle = handles_.find(open);
        if (handle == handles_.end()) return {Status::invalid_open, 0, {}, {}, {}};
        if (!handle->second.writable) return {Status::access_denied, 0, {}, {}, {}};
        auto& file = *handle->second.file;
        auto result = change(file, 0);
        allocated_ -= file.allocation;
        file.allocation = 0;
        Bytes{}.swap(file.content);
        file.times.written = file.times.changed = current_time();
        ++file.revision;
        ++sequence_;
        return result;
    }

    NamespaceResult rename(OpenId open, std::wstring_view old_name, std::wstring new_name,
                           bool replace, std::size_t max_path_length) {
        std::lock_guard lock(mutex_);
        const auto handle = handles_.find(open);
        if (handle == handles_.end()) return {Status::invalid_open};
        const auto source = files_.find(old_name);
        if (source == files_.end() || source->second != handle->second.file) {
            return {Status::not_found};
        }
        if (source->second->directory) {
            return rename_directory(source, std::move(new_name), max_path_length);
        }
        if (!parent_exists(new_name)) return {Status::not_found};
        const auto target = files_.find(new_name);
        FileId replaced = 0;
        if (target != files_.end() && target != source) {
            if (!replace) return {Status::conflict};
            if (target->second->directory) return {Status::access_denied};
            replaced = target->second->id;
            release_storage_if_last(target->second);
            files_.erase(target);
        }
        auto entry = files_.extract(source);
        entry.key().swap(new_name);
        files_.insert(std::move(entry));
        return {Status::ok, handle->second.file->revision, ++sequence_, replaced};
    }

    WriteResult resize(OpenId open, std::uint64_t size, bool allocation_only) override {
        std::lock_guard lock(mutex_);
        const auto handle = handles_.find(open);
        if (handle == handles_.end()) return {Status::invalid_open, 0, {}, {}, {}};
        if (!handle->second.writable || handle->second.file->directory) {
            return {Status::access_denied, 0, {}, {}, {}};
        }
        if (size > max_file_size) return {Status::io_error, 0, {}, {}, {}};
        auto& file = *handle->second.file;
        const auto allocation = allocation_size(size);
        const auto length = allocation_only ? std::min(file.content.size(), allocation)
                                            : static_cast<std::size_t>(size);
        if (allocation > file.allocation && allocation - file.allocation > capacity - allocated_) {
            return {Status::io_error, 0, {}, {}, {}};
        }
        const bool changed = length != file.content.size();
        auto result = changed ? change(file, 0) : WriteResult{Status::ok, 0, {}, {}, {}};
        file.content.resize(length);
        allocated_ = allocated_ - file.allocation + allocation;
        file.allocation = allocation;
        if (changed) {
            ++file.revision;
            ++sequence_;
            file.times.written = file.times.changed = current_time();
        }
        return result;
    }

    Status set_directory_delete(OpenId open, std::wstring_view name, bool enabled) {
        std::lock_guard lock(mutex_);
        const auto handle = handles_.find(open);
        if (handle == handles_.end()) return Status::invalid_open;
        auto& file = *handle->second.file;
        if (!file.directory || name.empty()) return Status::access_denied;
        if (enabled && has_children(name)) return Status::conflict;
        file.directory_delete_pending = enabled;
        return Status::ok;
    }

    NamespaceResult unlink(OpenId open, std::wstring_view name) {
        std::lock_guard lock(mutex_);
        const auto handle = handles_.find(open);
        if (handle == handles_.end()) return {Status::invalid_open};
        const auto entry = files_.find(name);
        if (entry == files_.end() || entry->second != handle->second.file) {
            return {Status::not_found};
        }
        if (entry->second->directory && (name.empty() || has_children(name))) {
            return {Status::access_denied};
        }
        files_.erase(entry);
        return {Status::ok, handle->second.file->revision, ++sequence_};
    }

    Status close(OpenId open) override {
        std::lock_guard lock(mutex_);
        const auto handle = handles_.find(open);
        if (handle == handles_.end()) return Status::invalid_open;
        release_storage_if_last(handle->second.file);
        handles_.erase(handle);
        return Status::ok;
    }

    Status flush(OpenId open) override {
        std::lock_guard lock(mutex_);
        return !open || handles_.contains(open) ? Status::ok : Status::invalid_open;
    }

    std::size_t free_space() {
        std::lock_guard lock(mutex_);
        return capacity - allocated_;
    }


private:
    struct File {
        FileId id;
        bool directory;
        Bytes content{};
        std::size_t allocation = allocation_size(content.size());
        std::uint64_t revision = 1;
        DWORD attributes = directory ? FILE_ATTRIBUTE_DIRECTORY : FILE_ATTRIBUTE_NORMAL;
        Times times = initial_times();
        bool directory_delete_pending = false;
        std::wstring directory_path{};
    };
    struct OpenFile {
        std::shared_ptr<File> file;
        bool writable;
    };

    static std::uint64_t current_time() {
        FILETIME time;
        GetSystemTimeAsFileTime(&time);
        return (static_cast<std::uint64_t>(time.dwHighDateTime) << 32) | time.dwLowDateTime;
    }

    static Times initial_times() {
        const auto time = current_time();
        return {time, time, time, time};
    }

    static void apply_time(std::uint64_t& current, std::uint64_t update) {
        if (update && update != UINT64_MAX) current = update;
    }

    static DWORD normalize_attributes(DWORD attributes, bool directory) {
        constexpr DWORD supported = FILE_ATTRIBUTE_READONLY | FILE_ATTRIBUTE_HIDDEN |
            FILE_ATTRIBUTE_SYSTEM | FILE_ATTRIBUTE_ARCHIVE | FILE_ATTRIBUTE_TEMPORARY |
            FILE_ATTRIBUTE_OFFLINE | FILE_ATTRIBUTE_NOT_CONTENT_INDEXED;
        attributes &= supported;
        if (directory) attributes |= FILE_ATTRIBUTE_DIRECTORY;
        return attributes ? attributes : FILE_ATTRIBUTE_NORMAL;
    }

    static FileInfo metadata(const File& file) {
        return {file.id, file.content.size(), file.directory, file.attributes, file.times, file.allocation};
    }

    bool parent_exists(std::wstring_view path) const {
        const auto split = path.rfind(L'\\');
        const auto parent = files_.find(split == std::wstring_view::npos ? std::wstring_view{}
                                                                      : path.substr(0, split));
        return parent != files_.end() && parent->second->directory &&
               !parent->second->directory_delete_pending;
    }

    using FileMap = std::map<std::wstring, std::shared_ptr<File>, FileNameLess>;

    static bool has_prefix(std::wstring_view path, std::wstring_view prefix) {
        const auto actual = path.substr(0, prefix.size());
        return !FileNameLess{}(prefix, actual) && !FileNameLess{}(actual, prefix);
    }

    NamespaceResult rename_directory(FileMap::iterator source, std::wstring target,
                                     std::size_t max_path_length) {
        const auto& old_path = source->first;
        if (old_path.empty() || source->second->directory_delete_pending) {
            return {Status::access_denied};
        }
        const auto prefix = old_path + L'\\';
        if (has_prefix(target, prefix)) return {Status::access_denied};
        if (!parent_exists(target)) return {Status::not_found};
        const auto existing = files_.find(target);
        if (existing != files_.end() && existing != source) return {Status::conflict};

        struct Move {
            FileMap::iterator entry;
            std::wstring destination;
            std::wstring directory_path;
        };
        std::vector<Move> moves{{source, target, target}};
        for (auto it = files_.lower_bound(prefix);
             it != files_.end() && has_prefix(it->first, prefix); ++it) {
            auto destination = target + it->first.substr(old_path.size());
            if (destination.size() > max_path_length) return {Status::access_denied};
            // Directory handles enumerate by the current name, even after a move.
            auto directory_path = it->second->directory ? destination : std::wstring{};
            moves.push_back({it, std::move(destination), std::move(directory_path)});
        }
        const auto revision = source->second->revision;
        for (auto& move : moves) {
            auto entry = files_.extract(move.entry);
            entry.key().swap(move.destination);
            entry.mapped()->directory_path.swap(move.directory_path);
            files_.insert(std::move(entry));
        }
        return {Status::ok, revision, ++sequence_};
    }

    bool has_children(std::wstring_view name) const {
        std::wstring prefix(name);
        prefix += L'\\';
        const auto child = files_.lower_bound(prefix);
        if (child == files_.end()) return false;
        return has_prefix(child->first, prefix);
    }

    void release_storage_if_last(const std::shared_ptr<File>& file) {
        if (file.use_count() == 1) allocated_ -= file->allocation;
    }

    OpenResult add_handle(const std::shared_ptr<File>& file, bool writable) {
        const auto id = next_handle_;
        handles_.emplace(id, OpenFile{file, writable});
        ++next_handle_;
        return {Status::ok, file->id, id};
    }

    static std::string version(std::uint64_t revision) {
        return "v" + std::to_string(revision);
    }

    WriteResult change(const File& file, std::size_t transferred) const {
        return {Status::ok, transferred, version(file.revision),
                version(file.revision + 1), sequence_ + 1};
    }

    std::mutex mutex_;
    FileMap files_{
        {L"", std::make_shared<File>(2, true)},
        {L"sample.bin", std::make_shared<File>(1, false, Bytes{'A', 'B', 'C', 'D'})}};
    std::size_t allocated_ = allocation_unit;
    std::uint64_t sequence_ = 0;
    FileId next_file_ = 3;
    OpenId next_handle_ = 1;
    std::unordered_map<OpenId, OpenFile> handles_;
};

} // namespace proj62
