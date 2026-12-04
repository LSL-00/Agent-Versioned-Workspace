// SPDX-License-Identifier: GPL-3.0-or-later
// Agent-Versioned-Workspace (proj62, BJTU ZHXZ Team)
#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace proj62 {

using FileId = std::uint64_t;
using OpenId = std::uint64_t;
using Bytes = std::vector<std::uint8_t>;

enum class Status { ok, not_found, invalid_open, access_denied, conflict, io_error };
enum class Evidence { request_process, opening_process, unknown };

struct Actor {
    std::string session;
    std::optional<std::uint32_t> pid;
    std::optional<std::uint64_t> process_created_filetime;
    std::string tool;
    Evidence evidence = Evidence::unknown;
};

struct OpenResult {
    Status status;
    FileId file{};
    OpenId open{};
};

struct ReadResult {
    Status status;
    Bytes bytes;
    std::optional<std::string> version;
    std::optional<std::uint64_t> sequence;
};

struct WriteResult {
    Status status;
    std::uint64_t transferred{};
    std::optional<std::string> before;
    std::optional<std::string> after;
    std::optional<std::uint64_t> sequence;
};

class WorkspaceIo {
public:
    virtual ~WorkspaceIo() = default;
    virtual OpenResult open(const std::string& branch, const std::string& path,
                            bool writable, const Actor& actor) = 0;
    virtual ReadResult read(OpenId open, std::uint64_t offset, std::uint64_t length,
                            const Actor& actor) = 0;
    virtual WriteResult write(OpenId open, std::uint64_t offset, const Bytes& bytes,
                              const Actor& actor) = 0;
    virtual Status close(OpenId open) = 0;
};

} // namespace proj62
