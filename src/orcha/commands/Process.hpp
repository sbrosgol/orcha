//
// Process.hpp - Run a shell command as a cancellable child process.
//
// The command runs as `/bin/sh -c <command>` in its own process group, with
// stdout+stderr optionally captured through a pipe. While it runs, the caller's
// ExecutionControl is polled; once it asks to stop (cancelled or past its
// deadline) the whole group gets SIGTERM, then SIGKILL after a grace period, so
// child processes the shell started are terminated too. Header-only so each
// independently built plugin can include it.
//
// The child does not inherit the server's environment, which holds its
// credentials (ORCHA_ADMIN_PASSWORD, secrets.env_prefix variables, cloud
// keys): it gets a short allowlist (see inherits_variable) plus what the
// caller passes. Nor does it get the server's open descriptors (its listening
// socket, client connections, log file): only 0-2, with stdin on /dev/null.
// That is not a sandbox: it still runs as the server's user.
//
// Windows has no process groups/posix_spawn; there the command runs through
// _popen/system, cannot be cancelled and inherits the whole environment.
//

#pragma once

#include "../core/ExecutionControl.hpp"

#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <stdexcept>
#include <string>
#include <algorithm>
#include <cstring>
#include <filesystem>
#include <map>
#include <string_view>
#include <system_error>
#include <thread>
#include <vector>

#if defined(_WIN32)
  #define ORCHA_POPEN  _popen
  #define ORCHA_PCLOSE _pclose
#else
  #include <cerrno>
  #include <csignal>
  #include <cstring>
  #include <fcntl.h>
  #include <poll.h>
  #include <spawn.h>
  #include <sys/wait.h>
  #include <unistd.h>
  #if defined(__APPLE__)
    #include <crt_externs.h>
  #else
    extern char** environ;
  #endif
#endif

namespace Orcha::Process {

    /// Most output kept from one process: a backstop for the server's memory
    /// (the engine's per-step limit, workflow.max_step_output_bytes, is the
    /// policy; it can't reach plugin code without a plugin ABI change).
    inline constexpr std::size_t kMaxCapturedOutput = 16 * 1024 * 1024;

    struct Result {
        int exit_code = -1;      ///< Exit status, 128+N if killed by signal N.
        std::string output;      ///< Merged stdout/stderr (when captured).
        bool timed_out = false;  ///< Killed because the deadline passed.
        bool cancelled = false;  ///< Killed because the run was cancelled.
        bool output_truncated = false;   ///< More than the limit was written; the rest was discarded.
    };

    /// Variables set for the child, on top of (and over) the inherited ones.
    using Environment = std::map<std::string, std::string>;

    /// The server variables a child process sees: what shells and common tools
    /// need to run, never anything that may hold a credential. An allowlist,
    /// since a plugin cannot know which names hold secrets
    /// (secrets.env_prefix is configurable).
    [[nodiscard]] inline bool inherits_variable(std::string_view name) {
        constexpr std::array<std::string_view, 12> kAllowed{
            "PATH", "HOME", "USER", "LOGNAME", "SHELL", "LANG", "LANGUAGE",
            "TZ", "TMPDIR", "TERM", "SSL_CERT_FILE", "SSL_CERT_DIR"};
        return name.starts_with("LC_") || std::ranges::find(kAllowed, name) != kAllowed.end();
    }

    /// [A-Za-z_][A-Za-z0-9_]*: a name every shell can expand.
    [[nodiscard]] inline bool valid_variable_name(std::string_view name) {
        const auto alpha = [](char c) { return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '_'; };
        if (name.empty() || !alpha(name.front())) return false;
        return std::ranges::all_of(name, [&](char c) { return alpha(c) || (c >= '0' && c <= '9'); });
    }

    namespace detail {
        /// Append @p n bytes, keeping at most @p max in @p out (the rest is
        /// dropped and flagged, so the child keeps writing without blocking).
        inline void keep(std::string& out, const char* data, std::size_t n, std::size_t max, bool& truncated) {
            const std::size_t room = out.size() < max ? max - out.size() : 0;
            out.append(data, std::min(n, room));
            if (n > room) truncated = true;
        }
    } // namespace detail

#if defined(_WIN32)

    inline Result run_shell(const std::string& command, bool capture,
                            const Core::ExecutionControl& /*control*/,
                            std::chrono::milliseconds /*grace*/ = std::chrono::seconds(2),
                            std::size_t max_output = kMaxCapturedOutput,
                            const Environment& extra = {}) {
        if (!extra.empty()) {
            throw std::runtime_error("Setting environment variables is not supported on Windows");
        }
        Result result;
        if (capture) {
            FILE* raw = ORCHA_POPEN((command + " 2>&1").c_str(), "r");
            if (!raw) {
                throw std::runtime_error("Failed to launch process");
            }
            std::array<char, 4096> buf{};
            while (std::fgets(buf.data(), static_cast<int>(buf.size()), raw) != nullptr) {
                detail::keep(result.output, buf.data(), std::strlen(buf.data()), max_output, result.output_truncated);
            }
            result.exit_code = ORCHA_PCLOSE(raw);
        } else {
            result.exit_code = std::system(command.c_str());
        }
        return result;
    }

#else

    namespace detail {

        inline char** environment() {
  #if defined(__APPLE__)
            return *_NSGetEnviron();
  #else
            return environ;
  #endif
        }

        /// The child's environment as NAME=value strings: the allowed part of
        /// the server's, then @p extra, which wins.
        inline std::vector<std::string> child_environment(const Environment& extra) {
            Environment vars;
            for (char** entry = environment(); entry && *entry; ++entry) {
                const std::string_view text(*entry);
                const auto eq = text.find('=');
                if (eq == std::string_view::npos || !inherits_variable(text.substr(0, eq))) continue;
                vars.emplace(text.substr(0, eq), text.substr(eq + 1));
            }
            for (const auto& [name, value] : extra) {
                // Names only in messages: a value may be a secret.
                if (!valid_variable_name(name)) {
                    throw std::runtime_error("Invalid environment variable name '" + name + "'");
                }
                if (value.find('\0') != std::string::npos) {
                    throw std::runtime_error("Environment variable '" + name + "' contains a NUL byte");
                }
                vars.insert_or_assign(name, value);
            }
            std::vector<std::string> entries;
            entries.reserve(vars.size());
            for (const auto& [name, value] : vars) entries.push_back(name + "=" + value);
            return entries;
        }

        inline int decode_status(int status) {
            if (WIFEXITED(status)) return WEXITSTATUS(status);
            if (WIFSIGNALED(status)) return 128 + WTERMSIG(status);
            return -1;
        }

        /// Keep every descriptor above 2 from the child, whoever opened it and
        /// with or without close-on-exec. Call last: on Linux it closes them
        /// in the child, after the other actions ran.
        inline void close_other_descriptors(posix_spawn_file_actions_t& actions) {
  #if defined(__APPLE__)
            (void)actions;   // POSIX_SPAWN_CLOEXEC_DEFAULT, see run_shell
  #elif defined(__GLIBC__) && __GLIBC_PREREQ(2, 34) && !defined(ORCHA_TEST_CLOEXEC_FALLBACK)
            posix_spawn_file_actions_addclosefrom_np(&actions, STDERR_FILENO + 1);
  #else
            // Mark them instead. One opened by another thread between here and
            // the spawn can slip through unless it was opened close-on-exec.
            (void)actions;
            std::error_code ec;
            for (std::filesystem::directory_iterator it("/dev/fd", ec), end; !ec && it != end; it.increment(ec)) {
                const int fd = std::atoi(it->path().filename().c_str());
                if (fd > STDERR_FILENO) ::fcntl(fd, F_SETFD, FD_CLOEXEC);
            }
  #endif
        }

        /// Owns a pipe's file descriptors.
        struct Pipe {
            int read_fd = -1;
            int write_fd = -1;
            ~Pipe() { close_read(); close_write(); }
            void close_read() { if (read_fd >= 0) { ::close(read_fd); read_fd = -1; } }
            void close_write() { if (write_fd >= 0) { ::close(write_fd); write_fd = -1; } }
        };

        /// Owns posix_spawn attribute/file-action objects.
        struct SpawnSetup {
            posix_spawnattr_t attr{};
            posix_spawn_file_actions_t actions{};
            SpawnSetup() {
                posix_spawnattr_init(&attr);
                posix_spawn_file_actions_init(&actions);
            }
            ~SpawnSetup() {
                posix_spawn_file_actions_destroy(&actions);
                posix_spawnattr_destroy(&attr);
            }
            SpawnSetup(const SpawnSetup&) = delete;
            SpawnSetup& operator=(const SpawnSetup&) = delete;
        };

        /// Read whatever is available on a non-blocking fd, keeping at most
        /// @p max bytes in @p out. Returns false on EOF.
        inline bool drain(int fd, std::string& out, std::size_t max, bool& truncated) {
            std::array<char, 4096> buf{};
            for (;;) {
                const ssize_t n = ::read(fd, buf.data(), buf.size());
                if (n > 0) { keep(out, buf.data(), static_cast<size_t>(n), max, truncated); continue; }
                if (n == 0) return false;                       // EOF
                if (errno == EINTR) continue;
                return true;                                    // EAGAIN: nothing more now
            }
        }

    } // namespace detail

    /**
     * @brief Run `/bin/sh -c command`, honouring @p control. Its stdin is
     *        /dev/null and it inherits no other descriptor of the server.
     * @param capture Merge stdout/stderr into Result::output (else inherited).
     * @param grace   Time between SIGTERM and SIGKILL when stopping.
     * @param max_output Most output kept; more is read and discarded
     *        (Result::output_truncated), so the process is never blocked.
     * @param extra Variables for the child beyond the inherited allowlist.
     * @throws std::runtime_error if the process cannot be started.
     */
    inline Result run_shell(const std::string& command, bool capture,
                            const Core::ExecutionControl& control,
                            std::chrono::milliseconds grace = std::chrono::seconds(2),
                            std::size_t max_output = kMaxCapturedOutput,
                            const Environment& extra = {}) {
        using namespace std::chrono_literals;
        max_output = control.output_cap(max_output);   // never keep more than the step may return

        auto variables = detail::child_environment(extra);
        std::vector<char*> envp;
        envp.reserve(variables.size() + 1);
        for (auto& v : variables) envp.push_back(v.data());
        envp.push_back(nullptr);

        detail::Pipe pipe_fds;
        detail::SpawnSetup setup;

        if (capture) {
            int fds[2];
            if (::pipe(fds) != 0) {
                throw std::runtime_error(std::string("pipe() failed: ") + std::strerror(errno));
            }
            pipe_fds.read_fd = fds[0];
            pipe_fds.write_fd = fds[1];
            posix_spawn_file_actions_adddup2(&setup.actions, pipe_fds.write_fd, STDOUT_FILENO);
            posix_spawn_file_actions_adddup2(&setup.actions, pipe_fds.write_fd, STDERR_FILENO);
        }
  #if defined(__APPLE__)
        else {
            for (int fd : {STDOUT_FILENO, STDERR_FILENO}) {
                if (::fcntl(fd, F_GETFD) != -1) posix_spawn_file_actions_addinherit_np(&setup.actions, fd);
            }
        }
  #endif
        // After the dup2s: the pipe itself may be descriptor 0.
        posix_spawn_file_actions_addopen(&setup.actions, STDIN_FILENO, "/dev/null", O_RDONLY, 0);
        detail::close_other_descriptors(setup.actions);

        // Own process group (so the whole tree can be signalled), default
        // signal dispositions and an empty mask regardless of the host's.
        sigset_t defaults;
        sigemptyset(&defaults);
        for (int sig : {SIGPIPE, SIGINT, SIGTERM, SIGHUP, SIGQUIT}) sigaddset(&defaults, sig);
        sigset_t empty_mask;
        sigemptyset(&empty_mask);
        posix_spawnattr_setsigdefault(&setup.attr, &defaults);
        posix_spawnattr_setsigmask(&setup.attr, &empty_mask);
        posix_spawnattr_setpgroup(&setup.attr, 0);
        short flags = POSIX_SPAWN_SETPGROUP | POSIX_SPAWN_SETSIGDEF | POSIX_SPAWN_SETSIGMASK;
  #if defined(__APPLE__)
        flags |= POSIX_SPAWN_CLOEXEC_DEFAULT;   // only descriptors the actions set up
  #endif
        posix_spawnattr_setflags(&setup.attr, flags);

        std::string shell = "/bin/sh";
        std::string dash_c = "-c";
        std::string cmd = command;
        char* argv[] = {shell.data(), dash_c.data(), cmd.data(), nullptr};

        pid_t pid = -1;
        const int rc = posix_spawn(&pid, "/bin/sh", &setup.actions, &setup.attr,
                                   argv, envp.data());
        if (rc != 0) {
            throw std::runtime_error(std::string("Failed to launch process: ") + std::strerror(rc));
        }
        pipe_fds.close_write();
        if (capture) {
            ::fcntl(pipe_fds.read_fd, F_SETFL, ::fcntl(pipe_fds.read_fd, F_GETFL) | O_NONBLOCK);
        }

        Result result;
        int status = 0;
        bool exited = false;
        bool pipe_open = capture;

        while (!exited) {
            if (pipe_open) {
                pollfd pfd{pipe_fds.read_fd, POLLIN, 0};
                if (::poll(&pfd, 1, 50) > 0) {
                    pipe_open = detail::drain(pipe_fds.read_fd, result.output, max_output, result.output_truncated);
                }
            } else {
                std::this_thread::sleep_for(20ms);
            }

            const pid_t w = ::waitpid(pid, &status, WNOHANG);
            if (w == pid) {
                exited = true;
                break;
            }

            if (control.should_stop()) {
                result.cancelled = control.stop_requested();
                result.timed_out = !result.cancelled;
                ::kill(-pid, SIGTERM);
                const auto kill_at = std::chrono::steady_clock::now() + grace;
                while (::waitpid(pid, &status, WNOHANG) == 0) {
                    if (std::chrono::steady_clock::now() >= kill_at) {
                        ::kill(-pid, SIGKILL);
                        ::waitpid(pid, &status, 0);
                        break;
                    }
                    std::this_thread::sleep_for(20ms);
                }
                ::kill(-pid, SIGKILL);   // stragglers in the group, if any
                exited = true;
            }
        }

        // Collect output still buffered in the pipe. Do not wait for EOF:
        // a background grandchild may hold the write end open indefinitely.
        if (pipe_open) {
            (void)detail::drain(pipe_fds.read_fd, result.output, max_output, result.output_truncated);
        }
        result.exit_code = detail::decode_status(status);
        return result;
    }

#endif

    /**
     * @brief Extract a .tar.gz into the existing directory @p directory.
     *        Both are file names chosen by the plugin, not workflow input:
     *        they go into the command line as they are.
     * @throws std::runtime_error if it fails or @p control asks to stop.
     */
    inline void extract_tar_gz(const std::string& archive, const std::string& directory,
                               const Core::ExecutionControl& control) {
        const auto run = run_shell("tar -xzf \"" + archive + "\" -C \"" + directory + "\"", true, control);
        if (run.timed_out) throw std::runtime_error("Timed out while extracting " + archive);
        if (run.cancelled) throw std::runtime_error("Cancelled while extracting " + archive);
        if (run.exit_code != 0) throw std::runtime_error("Untar failed.");
    }

} // namespace Orcha::Process
