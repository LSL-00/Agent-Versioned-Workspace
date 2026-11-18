#include <windows.h>
#if defined(__MINGW32__)
#undef _ReadWriteBarrier
#endif
#include <winfsp/winfsp.h>
#include <sddl.h>

#include "memory_workspace.hpp"

#include <cstring>
#include <fstream>
#include <iostream>
#include <memory>

namespace {
using namespace proj62;
constexpr wchar_t root[] = L"\\";
constexpr wchar_t sample[] = L"\\sample.bin";

struct Handle {
    bool directory;
    FileId file;
    OpenId id;
    Actor opener;
};

struct Mount {
    MemoryWorkspace workspace;
    WorkspaceIo& io = workspace;
    std::ofstream log;
    std::mutex log_mutex;
    PSECURITY_DESCRIPTOR security = nullptr;

    ~Mount() { LocalFree(security); }

    void event(const char* operation, const Handle& handle, ULONG64 offset = 0,
               ULONG length = 0, const std::optional<std::string>& version = {},
               const std::optional<std::uint64_t>& sequence = {}) {
        std::lock_guard lock(log_mutex);
        log << operation << '\t' << handle.file << '\t' << handle.id
            << '\t' << offset << '\t' << length << '\t' << version.value_or("")
            << '\t' << sequence.value_or(0) << '\t' << handle.opener.pid.value_or(0)
            << '\t' << (handle.opener.pid ? "opening_process" : "unknown") << std::endl;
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

int node(PWSTR name) {
    if (!wcscmp(name, root)) return 0;
    if (!_wcsicmp(name, sample)) return 1;
    return -1;
}

void file_info(bool directory, FSP_FSCTL_FILE_INFO& info) {
    info = {};
    info.FileAttributes = directory ? FILE_ATTRIBUTE_DIRECTORY : FILE_ATTRIBUTE_NORMAL;
    info.FileSize = directory ? 0 : MemoryWorkspace::file_size;
    info.AllocationSize = directory ? 0 : 4096;
    info.IndexNumber = directory ? 2 : 1;
}

NTSTATUS volume_info(FSP_FILE_SYSTEM*, FSP_FSCTL_VOLUME_INFO* info) {
    *info = {};
    info->TotalSize = 4096;
    return STATUS_SUCCESS;
}

NTSTATUS security_by_name(FSP_FILE_SYSTEM* fs, PWSTR name, PUINT32 attributes,
                          PSECURITY_DESCRIPTOR security, SIZE_T* size) {
    const auto kind = node(name);
    if (kind < 0) return STATUS_OBJECT_NAME_NOT_FOUND;
    if (attributes) *attributes = kind == 0 ? FILE_ATTRIBUTE_DIRECTORY : FILE_ATTRIBUTE_NORMAL;
    if (!size) return STATUS_SUCCESS;
    auto descriptor = state(fs).security;
    const auto needed = GetSecurityDescriptorLength(descriptor);
    const auto available = *size;
    *size = needed;
    if (available < needed) return STATUS_BUFFER_OVERFLOW;
    if (security) std::memcpy(security, descriptor, needed);
    return STATUS_SUCCESS;
}

NTSTATUS open_file(FSP_FILE_SYSTEM* fs, PWSTR name, UINT32, UINT32 access,
                   PVOID* context, FSP_FSCTL_FILE_INFO* info) try {
    const auto kind = node(name);
    if (kind < 0) return STATUS_OBJECT_NAME_NOT_FOUND;
    auto handle = std::make_unique<Handle>();
    handle->directory = kind == 0;
    if (const auto pid = FspFileSystemOperationProcessId()) {
        handle->opener.pid = pid;
        handle->opener.evidence = Evidence::opening_process;
    }
    if (!handle->directory) {
        const auto result = state(fs).io.open("main", "sample.bin",
                           (access & FILE_WRITE_DATA) != 0, handle->opener);
        if (result.status != Status::ok) return status(result.status);
        handle->file = result.file;
        handle->id = result.open;
    }
    file_info(handle->directory, *info);
    state(fs).event("open", *handle);
    *context = handle.release();
    return STATUS_SUCCESS;
} catch (...) { return STATUS_INSUFFICIENT_RESOURCES; }

void close_file(FSP_FILE_SYSTEM* fs, PVOID context) {
    const std::unique_ptr<Handle> handle(static_cast<Handle*>(context));
    if (!handle->directory) state(fs).io.close(handle->id);
    state(fs).event("close", *handle);
}

NTSTATUS info_file(FSP_FILE_SYSTEM*, PVOID context, FSP_FSCTL_FILE_INFO* info) {
    file_info(static_cast<Handle*>(context)->directory, *info);
    return STATUS_SUCCESS;
}

NTSTATUS read_data(FSP_FILE_SYSTEM* fs, PVOID context, PVOID buffer, ULONG64 offset,
                   ULONG length, PULONG transferred) try {
    const auto& handle = *static_cast<Handle*>(context);
    *transferred = 0;
    if (handle.directory) return STATUS_FILE_IS_A_DIRECTORY;
    if (offset >= MemoryWorkspace::file_size && length) return STATUS_END_OF_FILE;
    const auto result = state(fs).io.read(handle.id, offset, length, handle.opener);
    if (result.status != Status::ok) return status(result.status);
    *transferred = static_cast<ULONG>(result.bytes.size());
    if (*transferred) std::memcpy(buffer, result.bytes.data(), *transferred);
    state(fs).event("read", handle, offset, *transferred, result.version, result.sequence);
    return STATUS_SUCCESS;
} catch (...) { return STATUS_INSUFFICIENT_RESOURCES; }

NTSTATUS write_data(FSP_FILE_SYSTEM* fs, PVOID context, PVOID buffer, ULONG64 offset,
                    ULONG length, BOOLEAN append, BOOLEAN constrained, PULONG transferred,
                    FSP_FSCTL_FILE_INFO* info) try {
    const auto& handle = *static_cast<Handle*>(context);
    *transferred = 0;
    if (handle.directory) return STATUS_FILE_IS_A_DIRECTORY;
    file_info(false, *info);
    if (!length) return STATUS_SUCCESS;
    if (constrained) {
        if (offset >= MemoryWorkspace::file_size) return STATUS_SUCCESS;
        const auto available = static_cast<ULONG>(MemoryWorkspace::file_size - offset);
        if (length > available) length = available;
    }
    if (append || offset > MemoryWorkspace::file_size ||
        length > MemoryWorkspace::file_size - offset) return STATUS_DISK_FULL;
    const auto* begin = static_cast<const std::uint8_t*>(buffer);
    const auto result = state(fs).io.write(handle.id, offset, Bytes(begin, begin + length), handle.opener);
    if (result.status != Status::ok) return status(result.status);
    *transferred = static_cast<ULONG>(result.transferred);
    state(fs).event("write", handle, offset, *transferred, result.after, result.sequence);
    return STATUS_SUCCESS;
} catch (...) { return STATUS_INSUFFICIENT_RESOURCES; }

NTSTATUS flush(FSP_FILE_SYSTEM*, PVOID context, FSP_FSCTL_FILE_INFO* info) {
    if (context) file_info(static_cast<Handle*>(context)->directory, *info);
    return STATUS_SUCCESS;
}
NTSTATUS read_directory(FSP_FILE_SYSTEM*, PVOID context, PWSTR, PWSTR marker,
                        PVOID buffer, ULONG length, PULONG transferred) {
    *transferred = 0;
    if (!static_cast<Handle*>(context)->directory) return STATUS_NOT_A_DIRECTORY;
    if (!marker || _wcsicmp(marker, sample + 1) < 0) {
        alignas(FSP_FSCTL_DIR_INFO) BYTE entry[sizeof(FSP_FSCTL_DIR_INFO) + sizeof(sample)]{};
        auto* info = reinterpret_cast<FSP_FSCTL_DIR_INFO*>(entry);
        const auto name_bytes = wcslen(sample + 1) * sizeof(wchar_t);
        info->Size = static_cast<UINT16>(sizeof(*info) + name_bytes);
        file_info(false, info->FileInfo);
        std::memcpy(info->FileNameBuf, sample + 1, name_bytes);
        if (!FspFileSystemAddDirInfo(info, buffer, length, transferred)) return STATUS_SUCCESS;
    }
    FspFileSystemAddDirInfo(nullptr, buffer, length, transferred);
    return STATUS_SUCCESS;
}
}

int wmain(int argc, wchar_t** argv) {
    if (argc != 3) {
        std::cerr << "Usage: proj62_mount.exe W: path-to-external-log.tsv\n";
        return 2;
    }
    Mount mount;
    mount.log.open(argv[2], std::ios::out | std::ios::app);
    if (!mount.log || !ConvertStringSecurityDescriptorToSecurityDescriptorW(
        L"O:BAG:BAD:P(A;;FA;;;OW)(A;;FA;;;SY)(A;;FA;;;BA)(A;;GRGWGX;;;AU)",
        SDDL_REVISION_1, &mount.security, nullptr)) {
        std::cerr << "Could not open external log or construct security descriptor\n";
        return 1;
    }
    mount.log << "op\tfile_id\topen_id\toffset\tlength\tversion\tsequence\topener_pid\tevidence\n";
    FSP_FSCTL_VOLUME_PARAMS params{};
    params.SectorSize = 4096;
    params.SectorsPerAllocationUnit = 1;
    params.FileInfoTimeout = 0;
    params.UnicodeOnDisk = 1;
    params.CasePreservedNames = 1;
    params.PersistentAcls = 1;
    params.UmFileContextIsUserContext2 = 1;
    FSP_FILE_SYSTEM_INTERFACE callbacks{};
    callbacks.GetVolumeInfo = volume_info;
    callbacks.GetSecurityByName = security_by_name;
    callbacks.Open = open_file;
    callbacks.Close = close_file;
    callbacks.GetFileInfo = info_file;
    callbacks.Read = read_data;
    callbacks.Write = write_data;
    callbacks.ReadDirectory = read_directory;
    callbacks.Flush = flush;
    FSP_FILE_SYSTEM* fs = nullptr;
    wchar_t device[] = L"" FSP_FSCTL_DISK_DEVICE_NAME;
    auto result = FspFileSystemCreate(device, &params, &callbacks, &fs);
    if (NT_SUCCESS(result)) {
        fs->UserContext = &mount;
        result = FspFileSystemSetMountPoint(fs, argv[1]);
        if (NT_SUCCESS(result)) result = FspFileSystemStartDispatcher(fs, 0);
        if (NT_SUCCESS(result)) {
            std::wcout << L"Mounted at " << argv[1] << L". Press Enter to stop.\n";
            std::cin.get();
            FspFileSystemStopDispatcher(fs);
        }
        FspFileSystemDelete(fs);
    }
    if (!NT_SUCCESS(result)) {
        std::cerr << "WinFsp NTSTATUS 0x" << std::hex << static_cast<unsigned>(result) << '\n';
        return 1;
    }
    return 0;
}
