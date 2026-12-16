// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <cstring>
#include <stdexcept>
#include <string>
#include <fcntl.h>
#include <spawn.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <utility>
#include <vector>
#include <crt_externs.h>

#include <dlfcn.h>
#include <filesystem>
#include "FaceProtocol.hpp"

namespace openswmm::twoD::metal {
// A separate process owns the experimental Kokkos runtime. The original
// engine plugin keeps its pinned Kokkos ABI and its FP64 cell and source ledgers.
template <class Input, class Output, FaceOperation Operation> class WorkerClient {
    int channel_ = -1;
    pid_t child_ = -1;

    static void check(int error, const char* operation) {
        if (error)
            throw std::system_error(error, std::generic_category(), operation);
    }
    int close_worker() noexcept {
        int status = -1;
        if (channel_ >= 0)
            ::close(channel_);
        if (child_ > 0) {
            pid_t result;
            do {
                result = ::waitpid(child_, &status, 0);
            } while (result < 0 && errno == EINTR);
            if (result < 0)
                status = -1;
        }
        child_ = -1;
        channel_ = -1;
        return status;
    }

public:
    std::vector<Input> inputs;
    std::vector<Output> outputs;

    std::string device;

    WorkerClient() {
        static int plugin_address;
        Dl_info location{};
        if (!::dladdr(&plugin_address, &location) || !location.dli_fname)
            throw std::runtime_error("cannot locate the OpenSWMM plugin for the Metal worker");
        const auto dir = std::filesystem::absolute(location.dli_fname).parent_path();
        auto executable = dir / "openswmm_metal_faces";
        if (dir.filename() == "Frameworks" && dir.parent_path().filename() == "Contents")
            executable = dir.parent_path() / "MacOS" / "openswmm_metal_faces";
        int sockets[2];
        if (::socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) < 0)
            throw std::system_error(errno, std::generic_category(), "face socketpair");
        channel_ = sockets[0];
        posix_spawn_file_actions_t actions;
        bool initialized = false;
        try {
            int on = 1;
            // macOS gives AF_UNIX streams 8 KB buffers, so a request or result of a few MB
            // crossed in hundreds of hand-offs between the processes (P3.6: about 7 ms of each
            // Bellinge window). 4 MB holds a whole message; the bytes are the same either way.
            int buffer = 4 << 20;
            for (const auto fd : sockets) {
                if (::fcntl(fd, F_SETFD, FD_CLOEXEC) < 0 ||
                    ::setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof(on)) < 0 ||
                    ::setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &buffer, sizeof(buffer)) < 0 ||
                    ::setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &buffer, sizeof(buffer)) < 0)
                    throw std::system_error(errno, std::generic_category(),
                                            "configure face socket");
            }
            check(posix_spawn_file_actions_init(&actions), "initialize spawn");
            initialized = true;
            check(posix_spawn_file_actions_addclose(&actions, channel_),
                  "close parent socket in child");
            check(posix_spawn_file_actions_adddup2(&actions, sockets[1], STDIN_FILENO),
                  "attach face socket");
            char* argv[] = {const_cast<char*>(executable.c_str()),
                            const_cast<char*>(operation_name(Operation)), nullptr};
            pid_t pid;
            check(posix_spawn(&pid, executable.c_str(), &actions, nullptr, argv, *_NSGetEnviron()),
                  "spawn face worker");
            child_ = pid;
            posix_spawn_file_actions_destroy(&actions);
            initialized = false;
            ::close(sockets[1]);
            sockets[1] = -1;
            WorkerHello ready{};
            if (!read_bytes(channel_, &ready.operation, sizeof(ready.operation), true)) {
                const int status = close_worker();
                if (status >= 0 && WIFEXITED(status) && WEXITSTATUS(status) == no_metal_device)
                    throw std::runtime_error("no Metal GPU available for OpenSWMM face flow");
                throw std::runtime_error("Metal face worker exited during startup");
            }
            if (ready.operation != Operation)
                throw std::runtime_error("incompatible Metal face worker");
            read_bytes(channel_, ready.device, sizeof(ready.device));
            if (!std::memchr(ready.device, 0, sizeof(ready.device)))
                throw std::runtime_error("unexpected face protocol version or operation");
            device = ready.device;
        } catch (...) {
            if (initialized)
                posix_spawn_file_actions_destroy(&actions);
            if (sockets[1] >= 0)
                ::close(sockets[1]);
            close_worker();
            throw;
        }
    }
    /// The socket to the worker, for a client that speaks its own request format.
    int channel() const noexcept { return channel_; }
    WorkerClient(const WorkerClient&) = delete;
    WorkerClient& operator=(const WorkerClient&) = delete;
    ~WorkerClient() { close_worker(); }

    void run(const StepParams params) {
        if (inputs.empty()) {
            outputs.clear();
            return;
        }
        if (inputs.size() > INT32_MAX)
            throw std::length_error("too many faces for Metal worker");
        const FaceRequest req{static_cast<std::uint32_t>(inputs.size()), params};
        outputs.resize(req.count);
        write_bytes(channel_, &req, sizeof(req));
        write_bytes(channel_, inputs.data(), inputs.size() * sizeof(Input));
        read_bytes(channel_, outputs.data(), outputs.size() * sizeof(Output));
    }
};
using FaceClient = WorkerClient<FaceInput, FaceOutput, FaceOperation::local_inertial>;
using SurfaceClient = WorkerClient<SurfaceInput, SurfaceOutput, FaceOperation::surface_fv>;
using NetworkClient = WorkerClient<NetworkInput, NetworkOutput, FaceOperation::network_fv>;

// Surface window mode (FaceProtocol.hpp): requests the plugin packs go out whole; responses come
// back as the window's scalars and its arrays by wire id.
class WindowClient {
    WorkerClient<std::uint8_t, std::uint8_t, FaceOperation::surface_window> worker_;

public:
    const std::string& device() const noexcept { return worker_.device; }
    /**
     * @brief Send one packed request and read the worker's response.
     * @param[in] message A whole request: WindowHeader, the op's scalars and its arrays.
     * @param[out] arrays For a window, every returned array by wire id (others empty).
     * @return The window's scalars (zero for init and reset).
     * @throws std::invalid_argument The worker refused an init outside its scope (its message).
     * @throws std::runtime_error Any other refusal or a broken stream.
     */
    WindowResult request(const std::vector<char>& message,
                         std::vector<std::vector<std::uint32_t>>* arrays = nullptr) {
        const int fd = worker_.channel();
        WindowHeader sent;
        std::memcpy(&sent, message.data(), sizeof(sent));
        write_bytes(fd, message.data(), message.size());
        WindowHeader h;
        read_bytes(fd, &h, sizeof(h));
        if (h.op != sent.op || h.version != kSurfaceWindowVersion)
            throw std::runtime_error("unexpected Metal surface window response");
        if (h.status != WindowStatus::ok) {
            WindowError e;
            read_bytes(fd, &e, sizeof(e));
            e.message[sizeof(e.message) - 1] = 0;
            if (h.status == WindowStatus::refused)
                throw std::invalid_argument(e.message);
            throw std::runtime_error(std::string("Metal surface window: ") + e.message);
        }
        WindowResult r{};
        if (h.op != WindowOp::window)
            return r;
        read_bytes(fd, &r, sizeof(r));
        if (arrays)
            arrays->assign(kWindowArrayCount, {});
        for (std::uint32_t k = 0; k < h.n_arrays; ++k) {
            ArrayHeader a;
            read_bytes(fd, &a, sizeof(a));
            if (a.id >= kWindowArrayCount || a.count > INT32_MAX)
                throw std::runtime_error("unexpected Metal surface window array");
            std::vector<std::uint32_t> words(a.count);
            read_bytes(fd, words.data(), words.size() * sizeof(std::uint32_t));
            if (arrays)
                (*arrays)[a.id] = std::move(words);
        }
        return r;
    }
};
}
