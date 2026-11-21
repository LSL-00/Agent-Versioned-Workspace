#include "../src/windows-fs/memory_workspace.hpp"

#include <algorithm>
#include <iostream>
#include <stdexcept>
#include <unordered_map>

using namespace proj62;

static void require(bool condition, const char* description) {
    if (!condition) {
        throw std::runtime_error(description);
    }
}

static void verify(WorkspaceIo& io) {
    const Actor alpha{"alpha", {}, {}, "", Evidence::unknown};
    const Actor beta{"beta", {}, {}, "", Evidence::unknown};
    const auto writer = io.open("main", "sample.bin", true, alpha);
    const auto reader = io.open("main", "sample.bin", false, beta);
    require(writer.status == Status::ok && reader.status == Status::ok &&
            writer.file == reader.file && writer.open != reader.open,
            "same file must have distinct opens");

    const auto old = io.read(reader.open, 1, 2, beta);
    const auto change = io.write(writer.open, 0, {'W', 'X', 'Y', 'Z'}, alpha);
    const auto current = io.read(reader.open, 1, 2, beta);
    require(old.status == Status::ok && old.bytes == Bytes{'B', 'C'} &&
            old.version && old.sequence, "old read");
    require(change.status == Status::ok && change.transferred == 4 &&
            change.before == old.version && change.after && change.after != change.before &&
            change.sequence && *change.sequence > *old.sequence, "write publication");
    require(current.status == Status::ok && current.bytes == Bytes{'X', 'Y'} &&
            current.version == change.after && current.sequence &&
            *current.sequence > *change.sequence, "new read");
    require(io.write(reader.open, 0, {'!'}, beta).status == Status::access_denied,
            "read-only handle");
    require(io.close(writer.open) == Status::ok && io.close(reader.open) == Status::ok &&
            io.read(reader.open, 0, 1, beta).status == Status::invalid_open, "close");
    std::cout << "PASS: distinct opens; BC@" << *old.version
              << " -> XY@" << *current.version
              << "; ordered publication; access checks; close\n";
}

int main() {
    try {
        MemoryWorkspace fixture;
        verify(fixture);
        WorkspaceBackend& backend = fixture;
        const auto folder = backend.create(L"nested", false, true, FILE_ATTRIBUTE_DIRECTORY);
        const auto created = backend.create(L"nested\\data.bin", true, false, FILE_ATTRIBUTE_NORMAL);
        require(folder.status == Status::ok && created.status == Status::ok, "backend create");
        std::uint64_t offset = 99;
        require(backend.write_file(created.open, 0, {'a'}, false, false, &offset).status == Status::ok &&
                offset == 0, "backend write");
        require(backend.write_file(created.open, 0, {'b'}, true, false, &offset).status == Status::ok &&
                offset == 1, "atomic append offset");
        const auto content = backend.read(created.open, 0, 10, {});
        require(content.bytes == Bytes{'a', 'b'} && content.version == "v3", "backend read version");
        const auto free_before_reserve = backend.free_space();
        const auto reserve = backend.resize(created.open, 8192, true);
        require(reserve.status == Status::ok && !reserve.sequence &&
                backend.info(created.open).allocated == 8192 &&
                backend.free_space() + 4096 == free_before_reserve, "backend allocation accounting");
        require(backend.resize(created.open, 2, false).status == Status::ok &&
                backend.free_space() == free_before_reserve, "release reserved allocation");
        const auto expanded = backend.resize(created.open, 6, false);
        require(expanded.before == "v3" && expanded.after == "v4" &&
                backend.read(created.open, 0, 10, {}).bytes == Bytes{'a', 'b', 0, 0, 0, 0},
                "resize advances version and zero fills");
        require(backend.directory(folder.open, nullptr).size() == 1 &&
                backend.directory_entry(folder.open, L"DATA.BIN")->second.id == created.file,
                "backend directory and named lookup");
        require(backend.flush(created.open) == Status::ok && backend.flush(0) == Status::ok,
                "backend file and volume flush");
        require(backend.rename(created.open, L"nested\\data.bin", L"nested\\moved.bin", false, 1023).status
                    == Status::ok, "backend rename");
        require(backend.truncate(created.open).before == "v4", "backend truncate before version");
        require(backend.unlink(created.open, L"nested\\moved.bin").status == Status::ok &&
                backend.close(created.open) == Status::ok && backend.close(folder.open) == Status::ok,
                "backend unlink and close");
        require(backend.flush(created.open) == Status::invalid_open, "flush closed handle");
        std::cout << "PASS: extended backend interface, append, directories, rename, flush and truncate\n";
    } catch (const std::exception& error) {
        std::cerr << "FAIL: " << error.what() << '\n';
        return 1;
    }
}
