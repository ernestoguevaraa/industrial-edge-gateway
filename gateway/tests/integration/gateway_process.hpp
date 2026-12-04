#pragma once

// The real gateway executable as a child process of an integration test, and helpers for its log
// file. Shared by the end-to-end tests (gateway_end_to_end_test.cpp, slmp_end_to_end_test.cpp).

#include "integration/child_process.hpp"

#include <gtest/gtest.h>
#include <sys/wait.h>
#include <unistd.h>

#include <chrono>
#include <csignal>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <optional>
#include <regex>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

// POSIX process environment, passed to the spawned gateway.
// NOLINTNEXTLINE(readability-redundant-declaration,cppcoreguidelines-avoid-non-const-global-variables)
extern char** environ;

namespace ieg::testing {

// Runs the gateway executable (IEG_GATEWAY_BINARY) with its output captured to a file. The
// destructor kills it if it is still running.
class GatewayProcess
{
public:
    GatewayProcess(const std::filesystem::path& config, const std::filesystem::path& log)
    {
        std::string binary = IEG_GATEWAY_BINARY;
        std::string config_arg = config.string();
        std::vector<char*> argv{binary.data(), config_arg.data(), nullptr};
        pid_ = spawn_child(argv.data(), environ, log.string());
    }
    ~GatewayProcess()
    {
        if (pid_ > 0) {
            ::kill(pid_, SIGKILL);
            int status = 0;
            ::waitpid(pid_, &status, 0);
        }
    }
    GatewayProcess(const GatewayProcess&) = delete;
    GatewayProcess& operator=(const GatewayProcess&) = delete;
    GatewayProcess(GatewayProcess&&) = delete;
    GatewayProcess& operator=(GatewayProcess&&) = delete;

    void signal(int signum) const { ::kill(pid_, signum); }

    // True while the process has not exited (does not reap it).
    [[nodiscard]] bool running() const
    {
        if (pid_ <= 0) {
            return false;
        }
        siginfo_t info{};
        return ::waitid(P_PID, static_cast<id_t>(pid_), &info, WEXITED | WNOHANG | WNOWAIT) == 0 &&
               info.si_pid == 0;
    }

    // Exit code if the process exited normally within `timeout`.
    std::optional<int> wait_exit(std::chrono::milliseconds timeout)
    {
        const auto deadline = std::chrono::steady_clock::now() + timeout;
        int status = 0;
        while (std::chrono::steady_clock::now() < deadline) {
            if (::waitpid(pid_, &status, WNOHANG) == pid_) {
                pid_ = -1;
                return WIFEXITED(status) ? std::optional<int>{WEXITSTATUS(status)} : std::nullopt;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds{20});
        }
        return std::nullopt;
    }

private:
    pid_t pid_{-1};
};

inline std::string read_file(const std::filesystem::path& path)
{
    std::error_code error;
    const auto size = std::filesystem::file_size(path, error);
    if (error) {
        return {};
    }
    std::string content(static_cast<std::size_t>(size), '\0');
    std::ifstream file{path, std::ios::binary};
    file.read(content.data(), static_cast<std::streamsize>(content.size()));
    content.resize(static_cast<std::size_t>(file.gcount()));
    return content;
}

// Polls the log until it contains `fragment`.
inline bool wait_for_log(const std::filesystem::path& log, const std::string& fragment,
                         std::chrono::milliseconds timeout)
{
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (read_file(log).find(fragment) == std::string::npos) {
        if (std::chrono::steady_clock::now() >= deadline) {
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds{50});
    }
    return true;
}

// `log` contains every expected fragment.
inline ::testing::AssertionResult log_contains(const std::string& log,
                                               std::initializer_list<const char*> fragments)
{
    for (const char* fragment : fragments) {
        if (log.find(fragment) == std::string::npos) {
            return ::testing::AssertionFailure() << "log lacks '" << fragment << "':\n" << log;
        }
    }
    return ::testing::AssertionSuccess();
}

// Number of (possibly overlapping) occurrences of `fragment` in `text`.
inline std::size_t count_of(const std::string& text, const std::string& fragment)
{
    std::size_t count = 0;
    for (auto at = text.find(fragment); at != std::string::npos; at = text.find(fragment, at + 1)) {
        ++count;
    }
    return count;
}

// First number captured by `pattern` in `text`, or -1.
inline long long first_number(const std::string& text, const std::string& pattern)
{
    std::smatch match;
    const std::regex expression{pattern};
    return std::regex_search(text, match, expression) ? std::stoll(match[1].str()) : -1;
}

} // namespace ieg::testing
