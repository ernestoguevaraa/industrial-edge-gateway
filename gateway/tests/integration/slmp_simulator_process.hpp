#pragma once

// The Python SLMP PLC simulator (slmp-simulator/, standard library only) as a child process of
// an integration test: `python -m slmp_simulator` on a loopback port, with its log captured.

#include "integration/child_process.hpp"

#include <netinet/in.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <unistd.h>

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

// POSIX process environment, passed to the spawned simulator.
// NOLINTNEXTLINE(readability-redundant-declaration,cppcoreguidelines-avoid-non-const-global-variables)
extern char** environ;

namespace ieg::testing {

class SlmpSimulatorProcess
{
public:
    // `args` are extra command-line flags (e.g. "--idle-timeout-ms", "300"). Every launch writes
    // its own log file `<log_prefix>-<n>.log`; log() returns all of them.
    SlmpSimulatorProcess(std::string python, std::uint16_t port, std::vector<std::string> args,
                         std::filesystem::path log_prefix)
        : python_(std::move(python)), port_(port), args_(std::move(args)),
          log_prefix_(std::move(log_prefix))
    {}
    ~SlmpSimulatorProcess() { kill(); }
    SlmpSimulatorProcess(const SlmpSimulatorProcess&) = delete;
    SlmpSimulatorProcess& operator=(const SlmpSimulatorProcess&) = delete;
    SlmpSimulatorProcess(SlmpSimulatorProcess&&) = delete;
    SlmpSimulatorProcess& operator=(SlmpSimulatorProcess&&) = delete;

    // Starts the simulator and waits until it answers a real SLMP Device Read of D0.
    void launch()
    {
        std::vector<std::string> storage{
            python_,     "-m",     "slmp_simulator",      "--host",
            "127.0.0.1", "--port", std::to_string(port_), "--log-format",
            "text"};
        storage.insert(storage.end(), args_.begin(), args_.end());
        std::vector<char*> argv;
        argv.reserve(storage.size() + 1);
        for (auto& arg : storage) {
            argv.push_back(arg.data());
        }
        argv.push_back(nullptr);

        std::vector<std::string> env_storage{"PYTHONPATH=" IEG_SLMP_SIMULATOR_DIR "/src",
                                             "PYTHONUNBUFFERED=1"};
        for (char** entry = environ; *entry != nullptr; ++entry) { // NOLINT(*-pointer-arithmetic)
            const std::string value{*entry};
            if (!value.starts_with("PYTHONPATH=")) {
                env_storage.push_back(value);
            }
        }
        std::vector<char*> envp;
        envp.reserve(env_storage.size() + 1);
        for (auto& entry : env_storage) {
            envp.push_back(entry.data());
        }
        envp.push_back(nullptr);

        const auto log = log_prefix_.string() + "-" + std::to_string(logs_.size()) + ".log";
        logs_.emplace_back(log);
        pid_ = spawn_child(argv.data(), envp.data(), log);
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{20};
        while (!answers_read()) {
            if (std::chrono::steady_clock::now() > deadline || !running()) {
                kill();
                throw std::runtime_error("SLMP simulator did not answer on port " +
                                         std::to_string(port_) + ":\n" + this->log());
            }
            std::this_thread::sleep_for(std::chrono::milliseconds{50});
        }
    }

    // SIGTERM (a clean stop: connections closed), escalating to SIGKILL after 5 s, then reap.
    void terminate() { stop_with(SIGTERM); }
    // Abrupt death, like a PLC power loss: the kernel resets the connections.
    void kill() { stop_with(SIGKILL); }
    // Freezes the simulator (a hung PLC): TCP connections stay open and new ones are still
    // accepted by the kernel, but nothing is answered.
    void pause() const { signal(SIGSTOP); }
    void resume() const { signal(SIGCONT); }

    [[nodiscard]] std::uint16_t port() const noexcept { return port_; }

    // The output of every launch, in order.
    [[nodiscard]] std::string log() const
    {
        std::ostringstream text;
        for (const auto& path : logs_) {
            text << std::ifstream{path}.rdbuf();
        }
        return text.str();
    }

private:
    void signal(int signum) const
    {
        if (pid_ > 0) {
            ::kill(pid_, signum);
        }
    }

    void stop_with(int signum)
    {
        if (pid_ <= 0) {
            return;
        }
        ::kill(pid_, signum);
        ::kill(pid_, SIGCONT); // a paused process must run to handle SIGTERM
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{5};
        int status = 0;
        while (::waitpid(pid_, &status, WNOHANG) == 0) {
            if (std::chrono::steady_clock::now() > deadline) {
                std::cerr << "[slmp-simulator] pid " << pid_
                          << " ignored signal; sending SIGKILL\n";
                ::kill(pid_, SIGKILL);
                ::waitpid(pid_, &status, 0);
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds{20});
        }
        pid_ = -1;
    }

    [[nodiscard]] bool running() const
    {
        int status = 0;
        return pid_ > 0 && ::waitpid(pid_, &status, WNOHANG) == 0;
    }

    // One 3E binary Device Read of D0 (1 word) to the own station, answered with end code 0.
    [[nodiscard]] bool answers_read() const
    {
        const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
        if (fd < 0) {
            return false;
        }
        timeval timeout{.tv_sec = 1, .tv_usec = 0};
        ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        address.sin_port = htons(port_);
        // NOLINTNEXTLINE(*-reinterpret-cast): BSD sockets API.
        const auto* generic = reinterpret_cast<const sockaddr*>(&address);
        constexpr std::array<std::uint8_t, 21> request{0x50, 0x00, 0x00, 0xFF, 0xFF, 0x03, 0x00,
                                                       0x0C, 0x00, 0x04, 0x00, 0x01, 0x04, 0x00,
                                                       0x00, 0x00, 0x00, 0x00, 0xA8, 0x01, 0x00};
        std::array<std::uint8_t, 13> response{};
        std::size_t received = 0;
        bool ok = ::connect(fd, generic, sizeof(address)) == 0 &&
                  ::send(fd, request.data(), request.size(), MSG_NOSIGNAL) ==
                      static_cast<ssize_t>(request.size());
        while (ok && received < response.size()) {
            const auto n = ::recv(fd, response.data() + received, response.size() - received, 0);
            ok = n > 0;
            received += ok ? static_cast<std::size_t>(n) : 0U;
        }
        ::close(fd);
        // D0 00 | route | length 4 | end code 0 | one word
        return ok && response[0] == 0xD0 && response[7] == 0x04 && response[9] == 0x00 &&
               response[10] == 0x00;
    }

    std::string python_;
    std::uint16_t port_;
    std::vector<std::string> args_;
    std::filesystem::path log_prefix_;
    std::vector<std::string> logs_;
    pid_t pid_{-1};
};

} // namespace ieg::testing
