#pragma once

#ifdef _WIN32

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <aclapi.h>
#include <sddl.h>

#include "json_utils.hpp"
#include "path_utils.hpp"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <thread>
#include <vector>

namespace proj62::core {

// Local-only, current-user-DACL Windows Named Pipe RPC server for C <-> B control channel.
// - Synchronous FILE_FLAG_FIRST_PIPE_INSTANCE creation in start() guarantees bound endpoint & uniqueness.
// - Overlapped I/O with stop_event + per-session deadlines guarantees stop()/join() never hangs on slow/half-frame clients.
// - Enforces PIPE_REJECT_REMOTE_CLIENTS, protocol_version == 1, bidirectional 64 KiB frame limit,
//   and client-side server owner SID verification (current user or SYSTEM).
class WinNamedPipeServer {
public:
    static constexpr std::size_t kMaxMessageBytes = 64 * 1024;
    static constexpr int kProtocolVersion = 1;
    static constexpr DWORD kSessionIoTimeoutMs = 5000;
    using Handler = std::function<json::Value(const json::Value& request, std::uint32_t client_pid)>;

    WinNamedPipeServer(std::wstring pipe_name, Handler handler)
        : pipe_name_(std::move(pipe_name)), handler_(std::move(handler)) {}

    ~WinNamedPipeServer() { stop(); }

    WinNamedPipeServer(const WinNamedPipeServer&) = delete;
    WinNamedPipeServer& operator=(const WinNamedPipeServer&) = delete;

    bool start(std::string* error = nullptr) {
        if (running_.load()) return true;
        if (!build_current_user_sd(&sd_)) {
            if (error) *error = "failed to build current-user security descriptor for named pipe";
            return false;
        }
        stop_event_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (!stop_event_) {
            if (error) *error = "CreateEventW stop_event failed: win32=" + std::to_string(GetLastError());
            cleanup_resources();
            return false;
        }
        // Synchronously create the FIRST pipe instance with FILE_FLAG_FIRST_PIPE_INSTANCE
        // before returning so duplicate names fail immediately and the endpoint is ready.
        initial_pipe_ = create_pipe_instance(true, error);
        if (initial_pipe_ == INVALID_HANDLE_VALUE) {
            cleanup_resources();
            return false;
        }
        running_.store(true);
        worker_ = std::thread([this]() { serve_loop(); });
        return true;
    }

    void stop() {
        const bool was_running = running_.exchange(false);
        if (stop_event_) SetEvent(stop_event_);
        if (was_running && worker_.joinable()) worker_.join();
        cleanup_resources();
    }

    static std::optional<json::Value> send_request(const std::wstring& pipe_name,
                                                   const json::Value& request,
                                                   std::uint32_t timeout_ms = 5000,
                                                   std::string* error = nullptr) {
        json::Value req = request;
        if (req.is_object() && !req.get("protocol_version")) {
            req.set("protocol_version", kProtocolVersion);
        }
        const auto payload = req.dump() + "\n";
        if (payload.size() > kMaxMessageBytes) {
            if (error) *error = "request exceeds 64 KiB pipe limit";
            return std::nullopt;
        }

        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
        HANDLE pipe = INVALID_HANDLE_VALUE;
        while (true) {
            pipe = CreateFileW(
                pipe_name.c_str(),
                GENERIC_READ | GENERIC_WRITE | READ_CONTROL,
                0,
                nullptr,
                OPEN_EXISTING,
                FILE_FLAG_OVERLAPPED | SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION,
                nullptr);
            if (pipe != INVALID_HANDLE_VALUE) break;
            const DWORD err = GetLastError();
            if (err != ERROR_PIPE_BUSY) {
                if (error) *error = "CreateFileW pipe failed: win32=" + std::to_string(err);
                return std::nullopt;
            }
            const auto rem = remaining_ms(deadline);
            if (rem == 0 || !WaitNamedPipeW(pipe_name.c_str(), rem)) {
                if (error) *error = "WaitNamedPipeW timed out or failed: win32=" + std::to_string(GetLastError());
                return std::nullopt;
            }
        }
        std::unique_ptr<void, decltype(&CloseHandle)> guard(pipe, CloseHandle);

        if (!verify_server_owner_is_self_or_system(pipe, error)) {
            return std::nullopt;
        }

        if (!overlapped_write_all(pipe, payload.data(), payload.size(), nullptr, deadline, error)) {
            return std::nullopt;
        }

        std::string resp;
        bool overflow = false;
        if (!overlapped_read_line(pipe, &resp, &overflow, nullptr, deadline, error)) {
            return std::nullopt;
        }
        if (overflow) {
            if (error) *error = "response exceeded 64 KiB pipe limit";
            return std::nullopt;
        }
        const auto nl = resp.find('\n');
        if (nl == std::string::npos) {
            if (error) *error = "truncated pipe response (missing newline delimiter)";
            return std::nullopt;
        }
        resp.resize(nl);
        auto parsed = json::Value::parse(resp);
        if (!parsed || !parsed->is_object()) {
            if (error) *error = "invalid JSON response from pipe server";
            return std::nullopt;
        }
        return parsed;
    }

private:
    static DWORD remaining_ms(std::chrono::steady_clock::time_point deadline) {
        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline) return 0;
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
        return ms <= 0 ? 0 : static_cast<DWORD>(ms);
    }

    static bool get_current_user_sid(std::vector<BYTE>* out_buf, PSID* out_sid) {
        HANDLE token = nullptr;
        if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return false;
        std::unique_ptr<void, decltype(&CloseHandle)> tok(token, CloseHandle);
        DWORD needed = 0;
        GetTokenInformation(token, TokenUser, nullptr, 0, &needed);
        if (!needed) return false;
        out_buf->resize(needed);
        if (!GetTokenInformation(token, TokenUser, out_buf->data(), needed, &needed)) return false;
        *out_sid = reinterpret_cast<const TOKEN_USER*>(out_buf->data())->User.Sid;
        return true;
    }

    static bool verify_server_owner_is_self_or_system(HANDLE pipe, std::string* error) {
        std::vector<BYTE> self_buf;
        PSID self_sid = nullptr;
        if (!get_current_user_sid(&self_buf, &self_sid)) {
            if (error) *error = "failed to query current user SID";
            return false;
        }
        BYTE sys_sid[SECURITY_MAX_SID_SIZE];
        DWORD sys_len = sizeof(sys_sid);
        const bool has_sys = CreateWellKnownSid(WinLocalSystemSid, nullptr, sys_sid, &sys_len) != FALSE;

        // First check the live server process's TokenUser SID directly via GetNamedPipeServerProcessId.
        ULONG server_pid = 0;
        if (GetNamedPipeServerProcessId(pipe, &server_pid) && server_pid != 0) {
            HANDLE proc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, server_pid);
            if (proc) {
                std::unique_ptr<void, decltype(&CloseHandle)> pg(proc, CloseHandle);
                HANDLE tok = nullptr;
                if (OpenProcessToken(proc, TOKEN_QUERY, &tok)) {
                    std::unique_ptr<void, decltype(&CloseHandle)> tg(tok, CloseHandle);
                    DWORD needed = 0;
                    GetTokenInformation(tok, TokenUser, nullptr, 0, &needed);
                    if (needed > 0) {
                        std::vector<BYTE> sbuf(needed);
                        if (GetTokenInformation(tok, TokenUser, sbuf.data(), needed, &needed)) {
                            PSID srv_user = reinterpret_cast<const TOKEN_USER*>(sbuf.data())->User.Sid;
                            if (EqualSid(srv_user, self_sid) || (has_sys && EqualSid(srv_user, sys_sid))) {
                                return true;
                            }
                            if (error) *error = "pipe server process user SID does not match current user or SYSTEM";
                            return false;
                        }
                    }
                }
            }
        }

        // Fallback: check the pipe kernel object's OWNER security descriptor.
        PSID owner_sid = nullptr;
        PSECURITY_DESCRIPTOR sd = nullptr;
        const DWORD rc = GetSecurityInfo(pipe, SE_KERNEL_OBJECT, OWNER_SECURITY_INFORMATION,
                                         &owner_sid, nullptr, nullptr, nullptr, &sd);
        if (rc != ERROR_SUCCESS || !owner_sid) {
            if (error) *error = "GetSecurityInfo failed for pipe server identity: win32=" + std::to_string(rc);
            return false;
        }
        std::unique_ptr<void, decltype(&LocalFree)> sd_guard(sd, LocalFree);
        if (EqualSid(owner_sid, self_sid) || (has_sys && EqualSid(owner_sid, sys_sid))) {
            return true;
        }
        if (error) *error = "pipe server owner SID does not match current user or SYSTEM";
        return false;
    }

    static bool build_current_user_sd(PSECURITY_DESCRIPTOR* out_sd) {
        std::vector<BYTE> buf;
        PSID self_sid = nullptr;
        if (!get_current_user_sid(&buf, &self_sid)) return false;
        PWSTR sid = nullptr;
        if (!ConvertSidToStringSidW(self_sid, &sid)) return false;
        std::unique_ptr<wchar_t, decltype(&LocalFree)> sid_guard(sid, LocalFree);
        // Set explicit owner + strict DACL for current user + SYSTEM (handles both standard & elevated admin).
        const std::wstring sddl =
            std::wstring(L"O:") + sid + L"D:P(A;;GA;;;" + sid + L")(A;;GA;;;SY)";
        return ConvertStringSecurityDescriptorToSecurityDescriptorW(
                   sddl.c_str(), SDDL_REVISION_1, out_sd, nullptr) != FALSE;
    }

    static bool wait_overlapped(HANDLE pipe, OVERLAPPED* ov, HANDLE stop_event,
                                std::chrono::steady_clock::time_point deadline,
                                DWORD* out_bytes, std::string* error) {
        const DWORD rem = remaining_ms(deadline);
        if (rem == 0) {
            CancelIoEx(pipe, ov);
            DWORD dummy = 0;
            GetOverlappedResult(pipe, ov, &dummy, TRUE);
            if (error) *error = "pipe I/O timed out";
            return false;
        }
        HANDLE waits[2] = {ov->hEvent, stop_event};
        const DWORD count = stop_event ? 2 : 1;
        const DWORD w = WaitForMultipleObjects(count, waits, FALSE, rem);
        if (w == WAIT_OBJECT_0) {
            DWORD bytes = 0;
            if (!GetOverlappedResult(pipe, ov, &bytes, FALSE)) {
                const DWORD err = GetLastError();
                if (error) *error = "GetOverlappedResult failed: win32=" + std::to_string(err);
                return false;
            }
            if (out_bytes) *out_bytes = bytes;
            return true;
        }
        CancelIoEx(pipe, ov);
        DWORD dummy = 0;
        GetOverlappedResult(pipe, ov, &dummy, TRUE);
        if (error) {
            *error = (w == WAIT_TIMEOUT) ? "pipe I/O timed out" : "pipe I/O cancelled";
        }
        return false;
    }

    static bool overlapped_write_all(HANDLE pipe, const char* data, std::size_t size,
                                     HANDLE stop_event,
                                     std::chrono::steady_clock::time_point deadline,
                                     std::string* error) {
        HANDLE ev = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (!ev) return false;
        std::unique_ptr<void, decltype(&CloseHandle)> ev_guard(ev, CloseHandle);

        std::size_t sent = 0;
        while (sent < size) {
            ResetEvent(ev);
            OVERLAPPED ov{};
            ov.hEvent = ev;
            DWORD chunk_written = 0;
            const BOOL ok = WriteFile(pipe, data + sent, static_cast<DWORD>(size - sent),
                                      &chunk_written, &ov);
            if (!ok) {
                const DWORD err = GetLastError();
                if (err != ERROR_IO_PENDING) {
                    if (error) *error = "WriteFile pipe failed: win32=" + std::to_string(err);
                    return false;
                }
                if (!wait_overlapped(pipe, &ov, stop_event, deadline, &chunk_written, error)) {
                    return false;
                }
            }
            if (chunk_written == 0) {
                if (error) *error = "WriteFile wrote 0 bytes";
                return false;
            }
            sent += chunk_written;
        }
        return true;
    }

    static bool overlapped_read_line(HANDLE pipe, std::string* out, bool* overflow,
                                     HANDLE stop_event,
                                     std::chrono::steady_clock::time_point deadline,
                                     std::string* error) {
        HANDLE ev = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (!ev) return false;
        std::unique_ptr<void, decltype(&CloseHandle)> ev_guard(ev, CloseHandle);

        char chunk[4096];
        *overflow = false;
        while (true) {
            ResetEvent(ev);
            OVERLAPPED ov{};
            ov.hEvent = ev;
            DWORD got = 0;
            const BOOL ok = ReadFile(pipe, chunk, sizeof(chunk), &got, &ov);
            if (!ok) {
                const DWORD err = GetLastError();
                if (err == ERROR_BROKEN_PIPE || err == ERROR_PIPE_NOT_CONNECTED) {
                    return true;
                }
                if (err != ERROR_IO_PENDING) {
                    if (error) *error = "ReadFile pipe failed: win32=" + std::to_string(err);
                    return false;
                }
                if (!wait_overlapped(pipe, &ov, stop_event, deadline, &got, error)) {
                    return false;
                }
            }
            if (got == 0) return true;
            if (out->size() + got > kMaxMessageBytes) {
                *overflow = true;
                return true;
            }
            out->append(chunk, got);
            if (out->find('\n') != std::string::npos) return true;
        }
    }

    HANDLE create_pipe_instance(bool first_instance, std::string* error) {
        SECURITY_ATTRIBUTES sa{};
        sa.nLength = sizeof(sa);
        sa.lpSecurityDescriptor = sd_;
        sa.bInheritHandle = FALSE;

        DWORD open_mode = PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED;
        if (first_instance) open_mode |= FILE_FLAG_FIRST_PIPE_INSTANCE;
        HANDLE pipe = CreateNamedPipeW(
            pipe_name_.c_str(),
            open_mode,
            PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
            PIPE_UNLIMITED_INSTANCES,
            static_cast<DWORD>(kMaxMessageBytes),
            static_cast<DWORD>(kMaxMessageBytes),
            kSessionIoTimeoutMs,
            &sa);
        if (pipe == INVALID_HANDLE_VALUE && error) {
            *error = "CreateNamedPipeW failed: win32=" + std::to_string(GetLastError());
        }
        return pipe;
    }

    void cleanup_resources() {
        if (initial_pipe_ != INVALID_HANDLE_VALUE) {
            CloseHandle(initial_pipe_);
            initial_pipe_ = INVALID_HANDLE_VALUE;
        }
        if (stop_event_) {
            CloseHandle(stop_event_);
            stop_event_ = nullptr;
        }
        if (sd_) {
            LocalFree(sd_);
            sd_ = nullptr;
        }
    }

    void serve_loop() {
        HANDLE conn_ev = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (!conn_ev) return;
        std::unique_ptr<void, decltype(&CloseHandle)> conn_ev_guard(conn_ev, CloseHandle);

        // Keep the single FILE_FLAG_FIRST_PIPE_INSTANCE handle alive across the entire lifetime
        // of the server (DisconnectNamedPipe -> ConnectNamedPipe) so there is NEVER a window where
        // the endpoint disappears or a second server can steal the pipe name!
        HANDLE pipe = initial_pipe_;
        initial_pipe_ = INVALID_HANDLE_VALUE;
        if (pipe == INVALID_HANDLE_VALUE) return;
        std::unique_ptr<void, decltype(&CloseHandle)> pipe_guard(pipe, CloseHandle);

        while (running_.load()) {
            ResetEvent(conn_ev);
            OVERLAPPED ov{};
            ov.hEvent = conn_ev;
            bool connected = false;
            if (ConnectNamedPipe(pipe, &ov)) {
                connected = true;
            } else {
                const DWORD err = GetLastError();
                if (err == ERROR_PIPE_CONNECTED) {
                    connected = true;
                } else if (err == ERROR_IO_PENDING) {
                    HANDLE waits[2] = {conn_ev, stop_event_};
                    const DWORD w = WaitForMultipleObjects(2, waits, FALSE, INFINITE);
                    if (w == WAIT_OBJECT_0) {
                        DWORD dummy = 0;
                        connected = GetOverlappedResult(pipe, &ov, &dummy, FALSE) != FALSE;
                    } else {
                        CancelIoEx(pipe, &ov);
                        DWORD dummy = 0;
                        GetOverlappedResult(pipe, &ov, &dummy, TRUE);
                    }
                } else {
                    if (WaitForSingleObject(stop_event_, 50) == WAIT_OBJECT_0) break;
                }
            }

            if (connected && running_.load()) {
                handle_client(pipe);
            }
            DisconnectNamedPipe(pipe);
        }
    }

    void handle_client(HANDLE pipe) {
        ULONG client_pid = 0;
        GetNamedPipeClientProcessId(pipe, &client_pid);

        const auto deadline =
            std::chrono::steady_clock::now() + std::chrono::milliseconds(kSessionIoTimeoutMs);
        std::string raw;
        bool overflow = false;
        if (!overlapped_read_line(pipe, &raw, &overflow, stop_event_, deadline, nullptr)) {
            return;
        }
        if (raw.empty() && !overflow) return;

        json::Value response = json::Value::object();
        response.set("protocol_version", kProtocolVersion);
        if (overflow) {
            response.set("status", "access_denied");
            response.set("error", "request exceeded 64 KiB frame limit");
        } else {
            const auto nl = raw.find('\n');
            if (nl == std::string::npos) {
                response.set("status", "access_denied");
                response.set("error", "incomplete request frame (missing newline)");
            } else {
                raw.resize(nl);
                const auto req = json::Value::parse(raw);
                if (!req || !req->is_object()) {
                    response.set("status", "access_denied");
                    response.set("error", "malformed JSON request");
                } else if (req->get("protocol_version") &&
                           (!req->get("protocol_version")->is_number() ||
                            req->get("protocol_version")->as_int64() != kProtocolVersion)) {
                    response.set("status", "access_denied");
                    response.set("error", "unsupported protocol_version (expected 1)");
                } else {
                    try {
                        response = handler_(*req, static_cast<std::uint32_t>(client_pid));
                        response.set("protocol_version", kProtocolVersion);
                    } catch (const std::exception& ex) {
                        response = json::Value::object();
                        response.set("protocol_version", kProtocolVersion);
                        response.set("status", "io_error");
                        response.set("error", ex.what());
                    } catch (...) {
                        response = json::Value::object();
                        response.set("protocol_version", kProtocolVersion);
                        response.set("status", "io_error");
                        response.set("error", "unhandled internal error");
                    }
                }
            }
        }

        std::string wire = response.dump() + "\n";
        if (wire.size() > kMaxMessageBytes) {
            json::Value too_big = json::Value::object();
            too_big.set("protocol_version", kProtocolVersion);
            too_big.set("status", "io_error");
            too_big.set("error", "response exceeded 64 KiB pipe frame limit");
            wire = too_big.dump() + "\n";
        }
        if (overlapped_write_all(pipe, wire.data(), wire.size(), stop_event_, deadline, nullptr)) {
            // Wait (cancellably, within remaining session deadline) for client to finish reading
            // and close its pipe handle (EOF/ERROR_BROKEN_PIPE) before DisconnectNamedPipe, so
            // delayed-read clients never have unread response bytes discarded by Windows!
            HANDLE drain_ev = CreateEventW(nullptr, TRUE, FALSE, nullptr);
            if (drain_ev) {
                std::unique_ptr<void, decltype(&CloseHandle)> deg(drain_ev, CloseHandle);
                OVERLAPPED dov{};
                dov.hEvent = drain_ev;
                char dummy_buf[16];
                DWORD dummy_got = 0;
                const BOOL ok = ReadFile(pipe, dummy_buf, sizeof(dummy_buf), &dummy_got, &dov);
                if (!ok && GetLastError() == ERROR_IO_PENDING) {
                    wait_overlapped(pipe, &dov, stop_event_, deadline, &dummy_got, nullptr);
                }
            }
        }
    }

    std::wstring pipe_name_;
    Handler handler_;
    PSECURITY_DESCRIPTOR sd_ = nullptr;
    HANDLE stop_event_ = nullptr;
    HANDLE initial_pipe_ = INVALID_HANDLE_VALUE;
    std::atomic<bool> running_{false};
    std::thread worker_;
};

} // namespace proj62::core

#endif
