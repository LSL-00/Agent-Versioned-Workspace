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
    } catch (const std::exception& error) {
        std::cerr << "FAIL: " << error.what() << '\n';
        return 1;
    }
}
