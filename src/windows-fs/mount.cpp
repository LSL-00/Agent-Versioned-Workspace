// SPDX-License-Identifier: GPL-3.0-or-later
// Agent-Versioned-Workspace (proj62, BJTU ZHXZ Team)
// Third-party dependency: WinFsp v2.1 (GPLv3 with conditional FLOSS exception),
// WinFsp - Windows File System Proxy, Copyright (C) Bill Zissimopoulos. https://github.com/winfsp/winfsp

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#if defined(__MINGW32__)
#undef _ReadWriteBarrier
#endif
#include <winfsp/winfsp.h>
#include <sddl.h>

#include "memory_workspace.hpp"
#include "../core/core_json.hpp"
#include "../core/path_utils.hpp"
#include "../core/rpc_dispatch.hpp"
#include "../core/sqlite_workspace.hpp"
#include "../core/win_pipe_server.hpp"

#include <atomic>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <sstream>
#include <unordered_set>

namespace {
using namespace proj62;
constexpr std::size_t max_name_length = 255;
constexpr std::size_t max_path_length = 1024;

void write_path(std::ostream& log, const wchar_t* path) {
    if (!path) return;
    char utf8[(max_path_length + 1) * 4]{};
    if (WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, path, -1,
                            utf8, sizeof(utf8), nullptr, nullptr)) {
        log << utf8;
    }
}

struct Handle {
    bool directory = false;
    FileId file = 0;
    OpenId id = 0;
    Actor opener;
};

Actor request_actor(Evidence evidence) {
    Actor actor;
    const auto pid = FspFileSystemOperationProcessId();
    if (!pid) return actor;
    actor.pid = pid;
    actor.evidence = evidence;
    const auto process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!process) return actor;
    const std::unique_ptr<void, decltype(&CloseHandle)> process_handle(process, CloseHandle);
    FILETIME created{}, exited{}, kernel{}, user{};
    if (GetProcessTimes(process, &created, &exited, &kernel, &user)) {
        actor.process_created_filetime = (static_cast<std::uint64_t>(created.dwHighDateTime) << 32)
                                       | created.dwLowDateTime;
    }
    std::wstring path(32768, L'\0');
    DWORD size = static_cast<DWORD>(path.size());
    if (QueryFullProcessImageNameW(process, 0, path.data(), &size)) {
        const auto bytes = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, path.data(),
                                              static_cast<int>(size), nullptr, 0, nullptr, nullptr);
        actor.tool.resize(bytes);
        if (bytes) WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, path.data(),
                                      static_cast<int>(size), actor.tool.data(), bytes, nullptr, nullptr);
    }
    return actor;
}

struct CallbackProfile {
    bool enabled = false;
    std::atomic<std::uint64_t> calls{0};
    std::atomic<std::uint64_t> nanoseconds{0};
    std::atomic<std::uint64_t> entries{0};
};

struct CallbackTimer {
    using Clock = std::chrono::steady_clock;

    explicit CallbackTimer(CallbackProfile& profile) : profile(profile) {
        if (profile.enabled) start = Clock::now();
    }
    ~CallbackTimer() {
        if (!profile.enabled) return;
        const auto elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(
            Clock::now() - start).count();
        profile.calls.fetch_add(1, std::memory_order_relaxed);
        profile.nanoseconds.fetch_add(elapsed, std::memory_order_relaxed);
        profile.entries.fetch_add(entries, std::memory_order_relaxed);
    }

    CallbackProfile& profile;
    Clock::time_point start{};
    std::size_t entries = 0;
};

struct Mount {
    explicit Mount(WorkspaceBackend& backend, WorkspaceAdmin* admin_iface = nullptr,
                   SqliteWorkspace* sqlite_ptr = nullptr,
                   std::string branch_name = "main", std::string mount_instance_id = {})
        : workspace(backend),
          admin(admin_iface),
          sqlite(sqlite_ptr),
          branch(std::move(branch_name)),
          instance(mount_instance_id.empty()
                       ? (std::to_string(GetCurrentProcessId()) + "-" +
                          std::to_string(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                             std::chrono::system_clock::now().time_since_epoch())
                                             .count()))
                       : std::move(mount_instance_id)) {}
    WorkspaceBackend& workspace;
    WorkspaceAdmin* admin = nullptr;
    SqliteWorkspace* sqlite = nullptr;
    std::string branch = "main";
    std::ofstream log;
    CallbackProfile directory_profile;
    CallbackProfile named_directory_profile;
    std::mutex log_mutex;
    // Strict universal lock order: access_mutex -> mutation_mutex.
    std::mutex access_mutex;
    std::mutex mutation_mutex;
    core::TrustedSessionRegistry sessions;
    std::unordered_set<std::uint64_t> emitted_restore_events;
    std::size_t active_handles = 0;
    bool maintenance = false;
    bool live_delete_fault = false;
    std::atomic<bool> faulted{false};
    std::uint64_t event_sequence = 0;
    const std::chrono::steady_clock::time_point started = std::chrono::steady_clock::now();
    const std::string instance;
    PSECURITY_DESCRIPTOR security = nullptr;

    ~Mount() { LocalFree(security); }

    void event(const char* operation, const Handle& handle, ULONG64 offset = 0,
               ULONG length = 0, const std::optional<std::string>& version = {},
               const std::optional<std::uint64_t>& sequence = {}, const wchar_t* old_path = nullptr,
               const wchar_t* new_path = nullptr, FileId replaced = 0,
               const std::optional<std::string>& before = {}, NTSTATUS outcome = STATUS_SUCCESS) {
        if (!log.is_open()) return;
        std::lock_guard lock(log_mutex);
        const auto utc = std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count();
        const auto elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now() - started).count();
        log << operation << '\t' << handle.file << '\t' << handle.id
            << '\t' << offset << '\t' << length << '\t' << version.value_or("")
            << '\t' << sequence.value_or(0) << '\t' << handle.opener.pid.value_or(0)
            << '\t' << (!handle.opener.pid ? "unknown" :
                        handle.opener.evidence == Evidence::request_process ? "request_process" :
                        "opening_process") << '\t';
        write_path(log, old_path);
        log << '\t';
        write_path(log, new_path);
        log << '\t';
        if (replaced) log << replaced;
        log << '\t' << ++event_sequence << '\t' << utc << '\t' << elapsed
            << '\t' << before.value_or("") << '\t' << version.value_or("")
            << '\t';
        if (outcome == STATUS_SUCCESS) log << "SUCCESS";
        else log << "0x" << std::hex << std::uppercase << static_cast<std::uint32_t>(outcome)
                 << std::dec << std::nouppercase;
        log << '\t' << branch << "\t3\t" << instance << '\t';
        if (handle.opener.process_created_filetime) log << *handle.opener.process_created_filetime;
        log << '\t' << handle.opener.tool;
        log << std::endl;
    }
};

Mount& state(FSP_FILE_SYSTEM* fs) { return *static_cast<Mount*>(fs->UserContext); }

NTSTATUS status(Status value) {
    switch (value) {
    case Status::ok: return STATUS_SUCCESS;
    case Status::not_found: return STATUS_OBJECT_NAME_NOT_FOUND;
    case Status::invalid_open: return STATUS_INVALID_HANDLE;
    case Status::access_denied: return STATUS_ACCESS_DENIED;
    case Status::conflict: return STATUS_SHARING_VIOLATION;
    default: return STATUS_UNSUCCESSFUL;
    }
}

bool valid_path(std::wstring_view path) {
    if (path.empty() || path.front() != L'\\' || path.size() > max_path_length) return false;
    path.remove_prefix(1);
    while (!path.empty()) {
        const auto separator = path.find(L'\\');
        const auto part = path.substr(0, separator);
        if (part.empty() || part.size() > max_name_length || part == L"." || part == L".." ||
            part.find_first_of(L"/:*?\"<>|") != std::wstring_view::npos ||
            std::any_of(part.begin(), part.end(), [](wchar_t c) { return c < 32; })) {
            return false;
        }
        if (separator == std::wstring_view::npos) return true;
        path.remove_prefix(separator + 1);
        if (path.empty()) return false;
    }
    return true;
}

void file_info(FSP_FSCTL_FILE_INFO& info, const WorkspaceBackend::FileInfo& file) {
    info = {};
    info.FileAttributes = file.attributes;
    info.FileSize = file.size;
    info.AllocationSize = file.allocated;
    info.IndexNumber = file.id;
    info.CreationTime = file.times.created;
    info.LastAccessTime = file.times.accessed;
    info.LastWriteTime = file.times.written;
    info.ChangeTime = file.times.changed;
}

void handle_info(Mount& mount, const Handle& handle, FSP_FSCTL_FILE_INFO& info) {
    const auto file = mount.workspace.info(handle.id);
    file_info(info, file);
}

NTSTATUS volume_info(FSP_FILE_SYSTEM* fs, FSP_FSCTL_VOLUME_INFO* info) try {
    *info = {};
    info->TotalSize = WorkspaceBackend::capacity;
    info->FreeSize = state(fs).workspace.free_space();
    return STATUS_SUCCESS;
} catch (...) { return STATUS_INSUFFICIENT_RESOURCES; }

bool make_security(PSECURITY_DESCRIPTOR* descriptor) {
    HANDLE token;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return false;
    const std::unique_ptr<void, decltype(&CloseHandle)> token_handle(token, CloseHandle);
    DWORD needed = 0;
    GetTokenInformation(token, TokenUser, nullptr, 0, &needed);
    if (!needed) return false;
    std::vector<BYTE> bytes(needed);
    if (!GetTokenInformation(token, TokenUser, bytes.data(), needed, &needed)) return false;
    auto* user = reinterpret_cast<const TOKEN_USER*>(bytes.data());
    PWSTR sid;
    if (!ConvertSidToStringSidW(user->User.Sid, &sid)) return false;
    const std::unique_ptr<wchar_t, decltype(&LocalFree)> sid_text(sid, LocalFree);
    const std::wstring text = std::wstring(L"O:") + sid +
        L"G:BAD:P(A;;FA;;;SY)(A;;FA;;;BA)(A;;FA;;;AU)";
    return ConvertStringSecurityDescriptorToSecurityDescriptorW(
        text.c_str(), SDDL_REVISION_1, descriptor, nullptr);
}

NTSTATUS copy_security(const Mount& mount, PSECURITY_DESCRIPTOR security, SIZE_T* size) {
    if (!size) return STATUS_SUCCESS;
    const auto needed = GetSecurityDescriptorLength(mount.security);
    const auto available = *size;
    *size = needed;
    if (available < needed) return STATUS_BUFFER_OVERFLOW;
    if (security) std::memcpy(security, mount.security, needed);
    return STATUS_SUCCESS;
}

NTSTATUS security_by_name(FSP_FILE_SYSTEM* fs, PWSTR name, PUINT32 attributes,
                          PSECURITY_DESCRIPTOR security, SIZE_T* size) try {
    if (!valid_path(name)) return STATUS_OBJECT_NAME_INVALID;
    const auto file = state(fs).workspace.lookup(name + 1);
    if (!file) {
        Handle request;
        request.opener = request_actor(Evidence::request_process);
        state(fs).event("lookup_error", request, 0, 0, {}, {}, nullptr, name, 0, {},
                        STATUS_OBJECT_NAME_NOT_FOUND);
        return STATUS_OBJECT_NAME_NOT_FOUND;
    }
    if (attributes) *attributes = file->attributes;
    return copy_security(state(fs), security, size);
} catch (...) { return STATUS_INSUFFICIENT_RESOURCES; }

NTSTATUS get_security(FSP_FILE_SYSTEM* fs, PVOID, PSECURITY_DESCRIPTOR security, SIZE_T* size) {
    return copy_security(state(fs), security, size);
}

NTSTATUS acquire_impl(FSP_FILE_SYSTEM* fs, PWSTR name, UINT32 options, UINT32 access,
                 PVOID* context, FSP_FSCTL_FILE_INFO* info, bool creating, UINT32 attributes = 0) {
    if (!valid_path(name)) return STATUS_OBJECT_NAME_INVALID;
    auto& mount = state(fs);
    std::lock_guard access_lock(mount.access_mutex);
    if (mount.maintenance) return STATUS_DEVICE_BUSY;
    if (mount.faulted.load() && (creating || (access & (FILE_WRITE_DATA | FILE_APPEND_DATA | DELETE)))) {
        return STATUS_IO_DEVICE_ERROR;
    }
    const std::wstring_view path(name + 1);
    if (creating && path.empty()) return STATUS_OBJECT_NAME_COLLISION;
    const bool directory_requested = (options & FILE_DIRECTORY_FILE) != 0;
    const auto type_check = [options](bool directory) -> NTSTATUS {
        if (directory && (options & FILE_NON_DIRECTORY_FILE)) return STATUS_FILE_IS_A_DIRECTORY;
        if (!directory && (options & FILE_DIRECTORY_FILE)) return STATUS_NOT_A_DIRECTORY;
        if (directory && (options & FILE_DELETE_ON_CLOSE)) return STATUS_ACCESS_DENIED;
        return STATUS_SUCCESS;
    };
    if (creating) {
        const auto checked = type_check(directory_requested);
        if (!NT_SUCCESS(checked)) return checked;
    }

    auto handle = std::make_unique<Handle>();
    handle->opener = request_actor(Evidence::opening_process);
    mount.sessions.enrich_actor(handle->opener);
    const bool writable = (access & (FILE_WRITE_DATA | FILE_APPEND_DATA)) != 0;
    // Universal lock order: access_mutex (already held) -> mutation_mutex.
    std::unique_lock mut_guard(mount.mutation_mutex, std::defer_lock);
    if (creating || writable || (access & DELETE)) {
        mut_guard.lock();
        if (mount.faulted.load()) return STATUS_IO_DEVICE_ERROR;
    }
    const bool delete_on_close = (options & FILE_DELETE_ON_CLOSE) != 0;
    WorkspaceBackend::FileInfo opened{};
    const auto result =
        creating
            ? ((delete_on_close && mount.sqlite)
                   ? mount.sqlite->create_with_delete_intent(path, writable, directory_requested,
                                                             attributes, handle->opener)
                   : mount.workspace.create(path, writable, directory_requested, attributes,
                                            handle->opener))
            : mount.workspace.open_file(path, writable, &opened, handle->opener);
    if (creating && result.status == Status::conflict) return STATUS_OBJECT_NAME_COLLISION;
    if (creating && result.status == Status::not_found) return STATUS_OBJECT_PATH_NOT_FOUND;
    if (result.status != Status::ok) return status(result.status);
    if (!creating) {
        const auto checked = type_check(opened.directory);
        if (!NT_SUCCESS(checked)) {
            mount.workspace.close(result.open);
            return checked;
        }
        if (delete_on_close && mount.sqlite) {
            const auto u8p = core::wide_to_utf8_checked(path);
            if (mount.sqlite->persist_delete_intent(result.file, u8p.value_or(""), true, true) != Status::ok) {
                mount.workspace.close(result.open);
                return STATUS_IO_DEVICE_ERROR;
            }
        }
    }
    handle->directory = creating ? directory_requested : opened.directory;
    handle->file = result.file;
    handle->id = result.open;
    handle_info(mount, *handle, *info);
    mount.event(creating ? "create" : "open", *handle, 0, 0, {}, {}, nullptr, name);
    ++mount.active_handles;
    *context = handle.release();
    return STATUS_SUCCESS;
}

NTSTATUS acquire(FSP_FILE_SYSTEM* fs, PWSTR name, UINT32 options, UINT32 access,
                 PVOID* context, FSP_FSCTL_FILE_INFO* info, bool creating, UINT32 attributes = 0) {
    const auto result = acquire_impl(fs, name, options, access, context, info, creating, attributes);
    if (!NT_SUCCESS(result)) {
        Handle request;
        request.opener = request_actor(Evidence::request_process);
        state(fs).event(creating ? "create_error" : "open_error", request, 0, 0, {}, {},
                        nullptr, name, 0, {}, result);
    }
    return result;
}

NTSTATUS create_file(FSP_FILE_SYSTEM* fs, PWSTR name, UINT32 options, UINT32 access, UINT32 attributes,
                     PSECURITY_DESCRIPTOR, UINT64 allocation, PVOID* context,
                     FSP_FSCTL_FILE_INFO* info) try {
    if (allocation > WorkspaceBackend::max_file_size) return STATUS_DISK_FULL;
    return acquire(fs, name, options, access, context, info, true, attributes);
} catch (...) { return STATUS_INSUFFICIENT_RESOURCES; }

NTSTATUS overwrite_file(FSP_FILE_SYSTEM* fs, PVOID context, UINT32, BOOLEAN, UINT64 allocation,
                        FSP_FSCTL_FILE_INFO* info) try {
    auto& mount = state(fs);
    std::lock_guard mut_guard(mount.mutation_mutex);
    if (mount.faulted.load()) return STATUS_IO_DEVICE_ERROR;
    const auto& handle = *static_cast<Handle*>(context);
    if (handle.directory) return STATUS_FILE_IS_A_DIRECTORY;
    if (allocation > WorkspaceBackend::max_file_size) return STATUS_DISK_FULL;
    const auto result = mount.workspace.truncate(handle.id);
    if (result.status != Status::ok) return status(result.status);
    handle_info(mount, handle, *info);
    mount.event("truncate", handle, 0, 0, result.after, result.sequence,
                nullptr, nullptr, 0, result.before);
    return STATUS_SUCCESS;
} catch (...) { return STATUS_INSUFFICIENT_RESOURCES; }

NTSTATUS open_file(FSP_FILE_SYSTEM* fs, PWSTR name, UINT32 options, UINT32 access,
                   PVOID* context, FSP_FSCTL_FILE_INFO* info) try {
    return acquire(fs, name, options, access, context, info, false);
} catch (...) { return STATUS_INSUFFICIENT_RESOURCES; }

NTSTATUS set_delete(FSP_FILE_SYSTEM* fs, PVOID context, PWSTR name, BOOLEAN enabled) try {
    auto& mount = state(fs);
    const auto& handle = *static_cast<Handle*>(context);
    std::lock_guard mut_guard(mount.mutation_mutex);
    if (mount.faulted.load()) {
        mount.event("delete_error", handle, 0, 0, {}, {}, name, nullptr, 0, {}, STATUS_IO_DEVICE_ERROR);
        return STATUS_IO_DEVICE_ERROR;
    }
    if (handle.directory) {
        if (!name) return STATUS_INVALID_PARAMETER;
        const auto result = mount.sqlite
                                ? mount.sqlite->set_directory_delete_persistent(handle.id, name + 1, enabled != FALSE)
                                : mount.workspace.set_directory_delete(handle.id, name + 1, enabled);
        if (result != Status::ok) {
            const auto outcome = result == Status::conflict ? STATUS_DIRECTORY_NOT_EMPTY
                                                            : (result == Status::io_error ? STATUS_IO_DEVICE_ERROR
                                                                                          : status(result));
            mount.event("delete_error", handle, 0, 0, {}, {}, name, nullptr, 0, {}, outcome);
            return outcome;
        }
    } else if (mount.sqlite) {
        // Persist/clear ONLY delete-disposition intent (never clobbers active FILE_DELETE_ON_CLOSE intent!).
        const auto u8p = name ? core::wide_to_utf8_checked(name + 1) : std::optional<std::string>{""};
        if (mount.sqlite->persist_delete_intent(handle.file, u8p.value_or(""), enabled != FALSE, false) != Status::ok) {
            mount.event("delete_error", handle, 0, 0, {}, {}, name, nullptr, 0, {}, STATUS_IO_DEVICE_ERROR);
            return STATUS_IO_DEVICE_ERROR;
        }
    }
    // WinFsp exposes the handle context here, without the disposition caller's PID.
    mount.event(enabled ? "delete_intent" : "delete_cancel", handle, 0, 0, {}, {}, name);
    return STATUS_SUCCESS;
} catch (...) { return STATUS_INSUFFICIENT_RESOURCES; }

void cleanup_file(FSP_FILE_SYSTEM* fs, PVOID context, PWSTR name, ULONG flags) {
    if (!(flags & FspCleanupDelete) || !name) return;
    try {
        const auto& handle = *static_cast<Handle*>(context);
        auto& mount = state(fs);
        // Exclusive mutation_mutex linearizes unlink completion AND faulted state publication
        // with zero concurrency gap for in-flight or newly arriving mutating callbacks (fixes P0-3).
        std::lock_guard mut_guard(mount.mutation_mutex);
        if (mount.faulted.load()) {
            mount.event("delete_error", handle, 0, 0, {}, {}, name, nullptr, 0, {}, STATUS_IO_DEVICE_ERROR);
            return;
        }
        try {
            const auto result = mount.workspace.unlink(handle.id, name + 1);
            if (result.status == Status::ok) {
                mount.event("delete", handle, 0, 0, "v" + std::to_string(result.revision),
                            result.sequence, name);
            } else {
                const auto outcome = status(result.status);
                if (result.status == Status::io_error) {
                    mount.live_delete_fault = true;
                    mount.faulted.store(true);
                    if (mount.sqlite) {
                        const auto p = core::wide_to_utf8_checked(name + 1);
                        mount.sqlite->record_faulted_delete_best_effort(p.value_or("<invalid-path>"));
                    }
                }
                mount.event("delete_error", handle, 0, 0, {}, {}, name, nullptr, 0, {}, outcome);
            }
        } catch (...) {
            mount.live_delete_fault = true;
            mount.faulted.store(true);
            if (mount.sqlite) {
                const auto p = core::wide_to_utf8_checked(name + 1);
                mount.sqlite->record_faulted_delete_best_effort(p.value_or("<invalid-path>"));
            }
            mount.event("delete_error", handle, 0, 0, {}, {}, name, nullptr, 0, {}, STATUS_IO_DEVICE_ERROR);
        }
    } catch (...) {
        // Void WinFsp Cleanup callback MUST NEVER throw across C ABI boundary.
    }
}

NTSTATUS rename_file(FSP_FILE_SYSTEM* fs, PVOID context, PWSTR old_name, PWSTR new_name,
                     BOOLEAN replace) try {
    const auto& handle = *static_cast<Handle*>(context);
    if (!valid_path(old_name) || !valid_path(new_name)) return STATUS_OBJECT_PATH_NOT_FOUND;
    auto& mount = state(fs);
    std::lock_guard mut_guard(mount.mutation_mutex);
    if (mount.faulted.load()) return STATUS_IO_DEVICE_ERROR;
    const auto result = mount.workspace.rename(handle.id, old_name + 1, new_name + 1, replace,
                                              max_path_length - 1);
    if (result.status != Status::ok) {
        const auto outcome = result.status == Status::conflict ? STATUS_OBJECT_NAME_COLLISION : status(result.status);
        mount.event("rename_error", handle, 0, 0, {}, {}, old_name, new_name, 0, {}, outcome);
        return outcome;
    }
    mount.event("rename", handle, 0, 0, "v" + std::to_string(result.revision),
                result.sequence, old_name, new_name, result.replaced);
    return STATUS_SUCCESS;
} catch (...) { return STATUS_INSUFFICIENT_RESOURCES; }

void close_file(FSP_FILE_SYSTEM* fs, PVOID context) {
    const std::unique_ptr<Handle> handle(static_cast<Handle*>(context));
    auto& mount = state(fs);
    std::lock_guard access_lock(mount.access_mutex);
    mount.workspace.close(handle->id);
    mount.event("close", *handle);
    --mount.active_handles;
}

NTSTATUS info_file(FSP_FILE_SYSTEM* fs, PVOID context, FSP_FSCTL_FILE_INFO* info) try {
    handle_info(state(fs), *static_cast<Handle*>(context), *info);
    return STATUS_SUCCESS;
} catch (...) { return STATUS_INSUFFICIENT_RESOURCES; }

NTSTATUS set_basic_info(FSP_FILE_SYSTEM* fs, PVOID context, UINT32 attributes,
                       UINT64 created, UINT64 accessed, UINT64 written, UINT64 changed,
                       FSP_FSCTL_FILE_INFO* info) try {
    auto& mount = state(fs);
    std::lock_guard mut_guard(mount.mutation_mutex);
    if (mount.faulted.load()) return STATUS_IO_DEVICE_ERROR;
    const auto& handle = *static_cast<Handle*>(context);
    file_info(*info, mount.workspace.set_basic_info(
        handle.id, attributes, {created, accessed, written, changed}));
    return STATUS_SUCCESS;
} catch (...) { return STATUS_INSUFFICIENT_RESOURCES; }

NTSTATUS read_data(FSP_FILE_SYSTEM* fs, PVOID context, PVOID buffer, ULONG64 offset,
                   ULONG length, PULONG transferred) try {
    const auto& handle = *static_cast<Handle*>(context);
    *transferred = 0;
    if (handle.directory) return STATUS_FILE_IS_A_DIRECTORY;
    if (!length) {
        state(fs).event("read_empty", handle, offset);
        return STATUS_SUCCESS;
    }
    const auto result = state(fs).workspace.read(handle.id, offset, length, handle.opener);
    if (result.status != Status::ok) {
        const auto outcome = status(result.status);
        state(fs).event("read_error", handle, offset, length, {}, {}, nullptr, nullptr, 0, {}, outcome);
        return outcome;
    }
    *transferred = static_cast<ULONG>(result.bytes.size());
    if (!*transferred) {
        state(fs).event("read_empty", handle, offset, 0, {}, {}, nullptr, nullptr, 0, {}, STATUS_END_OF_FILE);
        return STATUS_END_OF_FILE;
    }
    std::memcpy(buffer, result.bytes.data(), *transferred);
    state(fs).event("read", handle, offset, *transferred, result.version, result.sequence,
                   nullptr, nullptr, 0, result.version);
    return STATUS_SUCCESS;
} catch (...) { return STATUS_INSUFFICIENT_RESOURCES; }

NTSTATUS write_data(FSP_FILE_SYSTEM* fs, PVOID context, PVOID buffer, ULONG64 offset,
                    ULONG length, BOOLEAN append, BOOLEAN constrained, PULONG transferred,
                    FSP_FSCTL_FILE_INFO* info) try {
    const auto& handle = *static_cast<Handle*>(context);
    *transferred = 0;
    if (handle.directory) return STATUS_FILE_IS_A_DIRECTORY;
    auto& mount = state(fs);
    std::lock_guard mut_guard(mount.mutation_mutex);
    if (mount.faulted.load()) {
        mount.event("write_error", handle, offset, length, {}, {}, nullptr, nullptr, 0, {}, STATUS_IO_DEVICE_ERROR);
        return STATUS_IO_DEVICE_ERROR;
    }
    if (length > WorkspaceBackend::max_file_size) {
        mount.event("write_error", handle, offset, length, {}, {}, nullptr, nullptr, 0, {}, STATUS_DISK_FULL);
        return STATUS_DISK_FULL;
    }
    const auto* begin = static_cast<const std::uint8_t*>(buffer);
    if (length) {
        std::uint64_t written_at = 0;
        const auto result = mount.workspace.write_file(handle.id, offset, Bytes(begin, begin + length),
                                                       append, constrained, &written_at, handle.opener);
        if (result.status != Status::ok) {
            const auto outcome = result.status == Status::io_error ? STATUS_DISK_FULL : status(result.status);
            mount.event("write_error", handle, offset, length, {}, {}, nullptr, nullptr, 0, {}, outcome);
            return outcome;
        }
        *transferred = static_cast<ULONG>(result.transferred);
        if (*transferred) {
            mount.event("write", handle, written_at, *transferred, result.after, result.sequence,
                        nullptr, nullptr, 0, result.before);
        }
    }
    handle_info(mount, handle, *info);
    return STATUS_SUCCESS;
} catch (...) { return STATUS_INSUFFICIENT_RESOURCES; }

NTSTATUS flush(FSP_FILE_SYSTEM* fs, PVOID context, FSP_FSCTL_FILE_INFO* info) try {
    const auto open = context ? static_cast<Handle*>(context)->id : 0;
    const auto result = state(fs).workspace.flush(open);
    if (result != Status::ok) return status(result);
    if (context) handle_info(state(fs), *static_cast<Handle*>(context), *info);
    state(fs).event("flush", context ? *static_cast<Handle*>(context) : Handle{});
    return STATUS_SUCCESS;
} catch (...) { return STATUS_INSUFFICIENT_RESOURCES; }

NTSTATUS resize_file(FSP_FILE_SYSTEM* fs, PVOID context, UINT64 size, BOOLEAN allocation_only,
                     FSP_FSCTL_FILE_INFO* info) try {
    auto& mount = state(fs);
    std::lock_guard mut_guard(mount.mutation_mutex);
    if (mount.faulted.load()) return STATUS_IO_DEVICE_ERROR;
    const auto& handle = *static_cast<Handle*>(context);
    const auto result = mount.workspace.resize(handle.id, size, allocation_only);
    if (result.status != Status::ok) {
        const auto outcome = result.status == Status::io_error ? STATUS_DISK_FULL : status(result.status);
        mount.event("resize_error", handle, size, 0, {}, {}, nullptr, nullptr, 0, {}, outcome);
        return outcome;
    }
    if (result.sequence) {
        mount.event("resize", handle, size, 0, result.after, result.sequence,
                    nullptr, nullptr, 0, result.before);
    } else mount.event("allocation", handle, size);
    handle_info(mount, handle, *info);
    return STATUS_SUCCESS;
} catch (...) { return STATUS_INSUFFICIENT_RESOURCES; }

bool fill_directory_entry(FSP_FSCTL_DIR_INFO& entry, const std::wstring& name,
                          const WorkspaceBackend::FileInfo& file) {
    if (name.size() > max_name_length) return false;
    const auto bytes = name.size() * sizeof(wchar_t);
    entry.Size = static_cast<UINT16>(sizeof(entry) + bytes);
    file_info(entry.FileInfo, file);
    std::memcpy(entry.FileNameBuf, name.data(), bytes);
    return true;
}

NTSTATUS get_dir_info_by_name(FSP_FILE_SYSTEM* fs, PVOID context, PWSTR name,
                             FSP_FSCTL_DIR_INFO* entry) try {
    auto& mount = state(fs);
    CallbackTimer profile(mount.named_directory_profile);
    const auto& handle = *static_cast<Handle*>(context);
    if (!handle.directory) return STATUS_NOT_A_DIRECTORY;
    if (!name || !*name || wcslen(name) > max_name_length || wcspbrk(name, L"\\\\/")) {
        return STATUS_OBJECT_NAME_INVALID;
    }
    const auto item = mount.workspace.directory_entry(handle.id, name);
    if (!item) return STATUS_OBJECT_NAME_NOT_FOUND;
    if (!fill_directory_entry(*entry, item->first, item->second)) {
        return STATUS_OBJECT_NAME_INVALID;
    }
    return STATUS_SUCCESS;
} catch (...) { return STATUS_INSUFFICIENT_RESOURCES; }

NTSTATUS read_directory(FSP_FILE_SYSTEM* fs, PVOID context, PWSTR, PWSTR marker,
                        PVOID buffer, ULONG length, PULONG transferred) try {
    *transferred = 0;
    const auto& handle = *static_cast<Handle*>(context);
    if (!handle.directory) return STATUS_NOT_A_DIRECTORY;
    auto& mount = state(fs);
    CallbackTimer profile(mount.directory_profile);
    const auto entries = mount.workspace.directory(handle.id, marker);
    profile.entries = entries.size();
    for (const auto& [name, file] : entries) {
        alignas(FSP_FSCTL_DIR_INFO) BYTE entry[sizeof(FSP_FSCTL_DIR_INFO) +
                                              max_name_length * sizeof(wchar_t)]{};
        auto* info = reinterpret_cast<FSP_FSCTL_DIR_INFO*>(entry);
        if (!fill_directory_entry(*info, name, file)) return STATUS_DATA_ERROR;
        if (!FspFileSystemAddDirInfo(info, buffer, length, transferred)) return STATUS_SUCCESS;
    }
    FspFileSystemAddDirInfo(nullptr, buffer, length, transferred);
    return STATUS_SUCCESS;
} catch (...) { return STATUS_INSUFFICIENT_RESOURCES; }
}

int wmain(int argc, wchar_t** argv) {
    if (argc < 3) {
        std::cerr << "Usage: proj62_mount.exe W: path-to-external-log.tsv|- [profile.json] "
                     "[--legacy-directory] [--db sqlite-path] [--branch name] [--seed-sample] [--pipe name]\n";
        return 2;
    }
    const wchar_t* drive_arg = argv[1];
    const wchar_t* log_arg = argv[2];
    const wchar_t* profile_arg = nullptr;
    bool legacy_directory = false;
    std::string db_path;
    std::string branch_name = "main";
    bool seed_sample = false;
    std::wstring pipe_name;
    std::wstring network_prefix;

    for (int i = 3; i < argc; ++i) {
        const std::wstring_view arg(argv[i]);
        if (arg == L"--legacy-directory") {
            legacy_directory = true;
        } else if (arg == L"--network-prefix" && i + 1 < argc) {
            network_prefix = argv[++i];
        } else if (arg == L"--db" && i + 1 < argc) {
            const auto u8 = core::wide_to_utf8_checked(argv[++i]);
            if (!u8) { std::cerr << "Invalid UTF-16 --db path\n"; return 2; }
            db_path = *u8;
        } else if (arg == L"--branch" && i + 1 < argc) {
            const auto u8 = core::wide_to_utf8_checked(argv[++i]);
            if (!u8) { std::cerr << "Invalid UTF-16 --branch\n"; return 2; }
            branch_name = *u8;
        } else if (arg == L"--seed-sample") {
            seed_sample = true;
        } else if (arg == L"--pipe" && i + 1 < argc) {
            pipe_name = std::wstring(L"\\\\.\\pipe\\") + argv[++i];
        } else if (!arg.empty() && arg[0] != L'-' && !profile_arg) {
            profile_arg = argv[i];
        } else {
            std::cerr << "Invalid argument.\n";
            return 2;
        }
    }

    const std::string instance_id = std::to_string(GetCurrentProcessId()) + "-" +
        std::to_string(std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count());

    std::unique_ptr<MemoryWorkspace> memory_backend;
    std::unique_ptr<SqliteWorkspace> sqlite_backend;
    WorkspaceBackend* backend_ptr = nullptr;
    WorkspaceAdmin* admin_ptr = nullptr;
    try {
        if (!db_path.empty()) {
            CoreOptions opts;
            opts.db_path = db_path;
            opts.branch = branch_name;
            opts.seed_sample = seed_sample;
            opts.instance_id = instance_id;
            opts.default_read_observation_level = "winfsp_callback";
            sqlite_backend = std::make_unique<SqliteWorkspace>(opts);
            backend_ptr = sqlite_backend.get();
            admin_ptr = sqlite_backend.get();
        } else {
            memory_backend = std::make_unique<MemoryWorkspace>();
            backend_ptr = memory_backend.get();
        }
    } catch (const std::exception& error) {
        std::cerr << "Failed to initialize workspace backend: " << error.what() << '\n';
        return 1;
    }

    Mount mount(*backend_ptr, admin_ptr, sqlite_backend.get(), branch_name, instance_id);
    if (sqlite_backend && sqlite_backend->startup_recovery_report().unresolved_delete_faults > 0) {
        // Refuse silent write resumption on remount when a prior accepted delete did not complete!
        mount.faulted.store(true);
    }
    const bool log_enabled = wcscmp(log_arg, L"-") != 0;
    if (log_enabled) mount.log.open(log_arg, std::ios::out | std::ios::app);
    mount.directory_profile.enabled = profile_arg != nullptr;
    mount.named_directory_profile.enabled = profile_arg != nullptr;
    if ((log_enabled && !mount.log) || !make_security(&mount.security)) {
        std::cerr << "Could not open external log or construct security descriptor\n";
        return 1;
    }
    if (log_enabled) mount.log << "op\tfile_id\topen_id\toffset\tlength\tversion\tsequence\topener_pid\tevidence\told_path\tnew_path\treplaced_file_id"
        "\tevent_sequence\tutc_time_ns\telapsed_ns\tbefore_version\tafter_version\tstatus\tbranch\tschema_version\tmount_instance"
        "\topener_created_filetime\topener_executable\n";

    // Must be called while holding access_mutex + mutation_mutex; idempotently projects each
    // newly committed restore event_id into TSV at most once. Cross-remount idempotent replays
    // MUST NOT re-emit another mount instance's restore_file rows into this mount's TSV!
    auto emit_restore_transitions_once = [&](const RestoreResult& rest, const Actor& actor) {
        if (!rest.committed || rest.idempotent_replay || rest.event_id == 0) return;
        if (!mount.emitted_restore_events.insert(rest.event_id).second) return;
        for (const auto& t : rest.file_transitions) {
            Handle fh;
            fh.file = t.file_id;
            fh.opener = actor;
            const auto wide_p = core::utf8_to_wide("\\" + t.path);
            mount.event("restore_file", fh, 0, 0, t.after_version, rest.sequence,
                        nullptr, wide_p ? wide_p->c_str() : nullptr, 0,
                        t.before_version.empty() ? std::optional<std::string>{}
                                                 : std::optional<std::string>{t.before_version});
        }
    };

    auto dispatch_control = [&](const std::string& verb, const std::string& arg1,
                                const std::string& arg2, const std::string& arg3,
                                const Actor& actor) -> json::Value {
        std::string outcome;
        NTSTATUS command_status = STATUS_SUCCESS;
        auto response = json::Value::object();
        std::size_t handles_snapshot = 0;

        try {
            if (verb == "prepare") {
                std::lock_guard access_lock(mount.access_mutex);
                handles_snapshot = mount.active_handles;
                if (mount.maintenance) outcome = "already_prepared";
                else if (mount.active_handles) {
                    outcome = "busy";
                    command_status = STATUS_DEVICE_BUSY;
                } else if (mount.workspace.flush(0) != Status::ok) {
                    outcome = "flush_failed";
                    command_status = STATUS_UNSUCCESSFUL;
                } else {
                    mount.maintenance = true;
                    outcome = "prepared";
                }
            } else if (verb == "resume") {
                std::lock_guard access_lock(mount.access_mutex);
                mount.maintenance = false;
                handles_snapshot = mount.active_handles;
                outcome = "resumed";
            } else if (verb == "checkpoint" && mount.admin) {
                std::lock_guard mut_guard(mount.mutation_mutex);
                if (mount.faulted.load()) {
                    outcome = "volume_faulted";
                    command_status = STATUS_IO_DEVICE_ERROR;
                } else {
                    const auto cp = mount.admin->create_checkpoint(arg1, arg2, actor);
                    outcome = cp.status == Status::ok ? "checkpoint" : "checkpoint_error";
                    if (cp.status != Status::ok) command_status = status(cp.status);
                    response.set("result", core::to_json(cp));
                }
            } else if (verb == "restore" && mount.admin) {
                // Canonical lock order: access_mutex -> mutation_mutex held through tx & TSV emission!
                std::lock_guard access_lock(mount.access_mutex);
                std::lock_guard mut_guard(mount.mutation_mutex);
                handles_snapshot = mount.active_handles;
                if (mount.faulted.load()) {
                    outcome = "volume_faulted";
                    command_status = STATUS_IO_DEVICE_ERROR;
                } else if (!mount.maintenance) {
                    outcome = "maintenance_required";
                    command_status = STATUS_DEVICE_BUSY;
                } else {
                    const auto rest = mount.admin->restore_to(arg1, arg2, actor);
                    outcome = rest.status == Status::ok
                                  ? (rest.idempotent_replay ? "restore_replay" : "restore")
                                  : "restore_error";
                    if (rest.status != Status::ok) command_status = status(rest.status);
                    if (rest.committed) {
                        emit_restore_transitions_once(rest, actor);
                    }
                    response.set("result", core::to_json(rest));
                }
            } else if (verb == "ack_delete_faults" && mount.sqlite) {
                std::lock_guard access_lock(mount.access_mutex);
                std::lock_guard mut_guard(mount.mutation_mutex);
                if (mount.live_delete_fault) {
                    // Never clear an active in-process Cleanup delete fault online!
                    outcome = "remount_required";
                    command_status = STATUS_DEVICE_BUSY;
                    response.set("faulted", true);
                    response.set("error", "cannot clear live in-process delete fault online; unmount and remount first");
                } else {
                    const auto acked = mount.sqlite->acknowledge_delete_faults();
                    if (mount.faulted.load() && acked == 0) {
                        outcome = "no_quarantined_faults";
                        command_status = STATUS_UNSUCCESSFUL;
                        response.set("acknowledged", acked);
                        response.set("faulted", true);
                    } else {
                        mount.faulted.store(false);
                        outcome = "ack_delete_faults";
                        response.set("acknowledged", acked);
                        response.set("faulted", false);
                    }
                }
            } else if (verb == "fork" && mount.admin) {
                std::lock_guard mut_guard(mount.mutation_mutex);
                if (mount.faulted.load()) {
                    outcome = "volume_faulted";
                    command_status = STATUS_IO_DEVICE_ERROR;
                } else {
                    const auto fk = mount.admin->fork_branch(arg1, arg2, arg3, actor);
                    outcome = fk.status == Status::ok ? "fork" : "fork_error";
                    if (fk.status != Status::ok) command_status = status(fk.status);
                    response.set("result", core::to_json(fk));
                }
            } else if (verb == "verify" && mount.admin) {
                const auto vr = mount.admin->verify_integrity();
                outcome = vr.ok ? "verify" : "verify_error";
                if (!vr.ok) command_status = STATUS_UNSUCCESSFUL;
                response.set("result", core::to_json(vr));
            } else if (verb == "status" && mount.admin) {
                bool maint = false;
                {
                    std::lock_guard access_lock(mount.access_mutex);
                    maint = mount.maintenance;
                    handles_snapshot = mount.active_handles;
                }
                outcome = "status";
                response.set("branch", mount.admin->branch_name());
                response.set("head_revision", mount.admin->head_revision());
                response.set("maintenance", maint);
                response.set("faulted", mount.faulted.load());
                response.set("stats", core::to_json(mount.admin->storage_stats()));
            } else {
                outcome = "invalid_command";
                command_status = STATUS_INVALID_PARAMETER;
            }
        } catch (const std::exception& ex) {
            outcome = "control_error";
            command_status = STATUS_UNSUCCESSFUL;
            response.set("error", ex.what());
        }

        Handle control;
        control.opener = actor;
        mount.event(outcome.c_str(), control, 0, 0, {}, {}, nullptr, nullptr, 0, {}, command_status);
        response.set("status", command_status == STATUS_SUCCESS ? "ok" : outcome);
        response.set("control", outcome);
        response.set("active_handles", static_cast<std::uint64_t>(handles_snapshot));
        return response;
    };

    FSP_FSCTL_VOLUME_PARAMS params{};
    if (!network_prefix.empty()) {
        if (network_prefix.front() != L'\\' ||
            network_prefix.size() >= sizeof(params.Prefix) / sizeof(wchar_t)) {
            std::cerr << "Invalid network prefix\n";
            return 2;
        }
        std::memcpy(params.Prefix, network_prefix.data(), network_prefix.size() * sizeof(wchar_t));
    }
    params.SectorSize = WorkspaceBackend::allocation_unit;
    params.SectorsPerAllocationUnit = 1;
    params.FileInfoTimeout = 0;
    params.MaxComponentLength = max_name_length * sizeof(wchar_t);
    params.UnicodeOnDisk = 1;
    params.CasePreservedNames = 1;
    params.PersistentAcls = 1;
    params.UmFileContextIsUserContext2 = 1;
    FSP_FILE_SYSTEM_INTERFACE callbacks{};
    callbacks.GetVolumeInfo = volume_info;
    callbacks.GetSecurityByName = security_by_name;
    callbacks.GetSecurity = get_security;
    callbacks.Create = create_file;
    callbacks.Overwrite = overwrite_file;
    callbacks.Open = open_file;
    callbacks.Cleanup = cleanup_file;
    callbacks.Close = close_file;
    callbacks.SetDelete = set_delete;
    callbacks.Rename = rename_file;
    callbacks.GetFileInfo = info_file;
    callbacks.SetBasicInfo = set_basic_info;
    callbacks.SetFileSize = resize_file;
    callbacks.Read = read_data;
    callbacks.Write = write_data;
    callbacks.ReadDirectory = read_directory;
    if (!legacy_directory) {
        params.PassQueryDirectoryFileName = 1;
        callbacks.GetDirInfoByName = get_dir_info_by_name;
    }
    callbacks.Flush = flush;
    FSP_FILE_SYSTEM* fs = nullptr;
    wchar_t disk_device[] = L"" FSP_FSCTL_DISK_DEVICE_NAME;
    wchar_t net_device[] = L"" FSP_FSCTL_NET_DEVICE_NAME;
    auto device = network_prefix.empty() ? disk_device : net_device;
    auto result = FspFileSystemCreate(device, &params, &callbacks, &fs);
    if (NT_SUCCESS(result)) {
        fs->UserContext = &mount;
        result = FspFileSystemSetMountPoint(fs, const_cast<PWSTR>(drive_arg));
        if (NT_SUCCESS(result)) result = FspFileSystemStartDispatcher(fs, 0);
        if (NT_SUCCESS(result)) {
            std::unique_ptr<core::WinNamedPipeServer> pipe_server;
            if (!pipe_name.empty()) {
                core::RpcHooks hooks;
                hooks.sessions = &mount.sessions;
                hooks.is_faulted = [&]() { return mount.faulted.load(); };
                hooks.is_maintenance = [&]() {
                    std::lock_guard access_lock(mount.access_mutex);
                    return mount.maintenance;
                };
                hooks.active_handles = [&]() {
                    std::lock_guard access_lock(mount.access_mutex);
                    return mount.active_handles;
                };
                hooks.prepare_maintenance = [&](const Actor& actor) {
                    return dispatch_control("prepare", "", "", "", actor);
                };
                hooks.resume_maintenance = [&](const Actor& actor) {
                    return dispatch_control("resume", "", "", "", actor);
                };
                hooks.restore_with_maintenance = [&](const std::string& target,
                                                     const std::string& req_id,
                                                     const Actor& actor) {
                    return dispatch_control("restore", target, req_id, "", actor);
                };
                hooks.ack_delete_faults = [&](const Actor& actor) {
                    return dispatch_control("ack_delete_faults", "", "", "", actor);
                };
                pipe_server = std::make_unique<core::WinNamedPipeServer>(
                    pipe_name, [&, hooks](const json::Value& req, std::uint32_t client_pid) -> json::Value {
                        const auto op = req.get("op") ? req.get("op")->as_string() : "";
                        if (!sqlite_backend) {
                            Actor a;
                            a.pid = client_pid;
                            a.evidence = Evidence::request_process;
                            mount.sessions.enrich_actor(a);
                            return dispatch_control(op, "", "", "", a);
                        }
                        // Hold mutation_mutex ONLY for direct mutating ops that do not acquire access_mutex
                        // (restore acquires access_mutex -> mutation_mutex in canonical order via restore_with_maintenance).
                        std::unique_lock mut_guard(mount.mutation_mutex, std::defer_lock);
                        if (op == "checkpoint" || op == "fork" || op == "knowledge_record") {
                            mut_guard.lock();
                        }
                        return core::dispatch_admin_rpc(*sqlite_backend, req, client_pid, hooks);
                    });
                std::string perr;
                if (!pipe_server->start(&perr)) {
                    std::cerr << "Error: named pipe server failed to start: " << perr << '\n';
                    FspFileSystemStopDispatcher(fs);
                    FspFileSystemDelete(fs);
                    return 1;
                }
            }

            std::wcout << L"Mounted at " << drive_arg << L". Press Enter to stop.\n";
            std::string command;
            while (std::getline(std::cin, command) && !command.empty()) {
                std::istringstream iss(command);
                std::string verb, a1, a2, a3;
                iss >> verb >> a1 >> a2 >> a3;
                const auto resp = dispatch_control(verb, a1, a2, a3, Actor{});
                std::cout << resp.dump() << '\n' << std::flush;
            }
            if (pipe_server) pipe_server->stop();
            FspFileSystemStopDispatcher(fs);
        }
        FspFileSystemDelete(fs);
    }
    if (!NT_SUCCESS(result)) {
        std::cerr << "WinFsp NTSTATUS 0x" << std::hex << static_cast<unsigned>(result) << '\n';
        return 1;
    }
    if (mount.directory_profile.enabled) {
        std::ofstream output(std::filesystem::path(profile_arg), std::ios::out | std::ios::trunc);
        output << "{\"read_directory_calls\":" << mount.directory_profile.calls.load()
               << ",\"read_directory_wall_ns\":" << mount.directory_profile.nanoseconds.load()
               << ",\"directory_entries_prepared\":" << mount.directory_profile.entries.load()
               << ",\"named_directory_calls\":" << mount.named_directory_profile.calls.load()
               << ",\"named_directory_wall_ns\":" << mount.named_directory_profile.nanoseconds.load()
               << "}\n";
        if (!output) return 1;
    }
    return 0;
}
