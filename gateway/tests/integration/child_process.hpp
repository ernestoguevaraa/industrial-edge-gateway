#pragma once

#include <fcntl.h>
#include <sys/prctl.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include <array>
#include <cerrno>
#include <csignal>
#include <cstring>
#include <stdexcept>
#include <string>
#include <system_error>

namespace ieg::testing {

// strerror() is not thread-safe; the test process has other threads.
inline std::string error_text(int error)
{
    return std::generic_category().message(error);
}

// Child side of spawn_child(): tells the parent why the child cannot exec, then exits.
// Async-signal-safe. Nothing else can be done if the write fails: the parent then sees the
// child's exit instead of the reason.
[[noreturn]] inline void report_and_exit(int fd, int error) noexcept
{
    const ssize_t written = ::write(fd, &error, sizeof(error));
    static_cast<void>(written);
    ::_exit(127);
}

// Starts a helper process of an integration test (simulator, broker, gateway) that never outlives
// the test process: the child asks for SIGKILL when its parent dies (PR_SET_PDEATHSIG) before it
// execs. Without that, a test process that dies on its own (a sanitizer report, a crash,
// std::terminate) leaves its helpers running; the CTest timeout only kills the processes that
// are still its descendants, and a helper that inherited the test's output keeps CTest waiting.
//
// The death signal follows the thread that called spawn_child(), so call it from the test's main
// thread (SetUp or the test body), as every helper does.
//
// `argv` and `envp` are null-terminated; argv[0] is searched in PATH if it contains no '/'. If
// `output` is not empty, stdout and stderr both go to that file (created or truncated);
// otherwise they are inherited. Throws std::runtime_error if the process cannot be started
// (fork or exec failed, e.g. a missing binary), as posix_spawn did.
inline pid_t spawn_child(char* const* argv, char* const* envp, const std::string& output = {})
{
    // The child reports an exec failure (its errno) through this pipe; a successful exec closes
    // it (O_CLOEXEC) without writing.
    std::array<int, 2> report{-1, -1};
    if (::pipe2(report.data(), O_CLOEXEC) != 0) {
        throw std::runtime_error("pipe2: " + error_text(errno));
    }
    const pid_t parent = ::getpid();
    const pid_t pid = ::fork();
    if (pid < 0) {
        const int error = errno;
        ::close(report[0]);
        ::close(report[1]);
        throw std::runtime_error("fork: " + error_text(error));
    }
    if (pid == 0) {
        // Child: async-signal-safe calls only (the test process has other threads).
        ::close(report[0]);
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): prctl() is the only interface.
        if (::prctl(PR_SET_PDEATHSIG, SIGKILL) != 0 || ::getppid() != parent) {
            ::_exit(127); // the parent died before the death signal was armed
        }
        if (!output.empty()) {
            const int fd = ::creat(output.c_str(), 0644); // O_WRONLY | O_CREAT | O_TRUNC
            if (fd < 0 || ::dup2(fd, STDOUT_FILENO) < 0 || ::dup2(fd, STDERR_FILENO) < 0) {
                report_and_exit(report[1], errno);
            }
            ::close(fd);
        }
        if (std::strchr(argv[0], '/') != nullptr) {
            ::execve(argv[0], argv, envp);
        } else {
            ::execvpe(argv[0], argv, envp);
        }
        report_and_exit(report[1], errno);
    }
    ::close(report[1]);
    int error = 0;
    ssize_t received = ::read(report[0], &error, sizeof(error));
    while (received < 0 && errno == EINTR) {
        received = ::read(report[0], &error, sizeof(error));
    }
    ::close(report[0]);
    if (received > 0) {
        int status = 0;
        ::waitpid(pid, &status, 0);
        throw std::runtime_error("could not start " + std::string{argv[0]} + ": " +
                                 error_text(error));
    }
    return pid;
}

} // namespace ieg::testing
