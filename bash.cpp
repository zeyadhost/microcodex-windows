// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#include "bash.h"

#ifdef _WIN32
#include <windows.h>
#else
#include <fcntl.h>
#include <poll.h>    // IWYU pragma: keep
#include <signal.h>  // NOLINT(modernize-deprecated-headers): POSIX declares kill here.
#include <stdlib.h>  // NOLINT(modernize-deprecated-headers): POSIX declares mkstemp here.
#include <sys/wait.h>
#include <unistd.h>
#endif

#include <array>
#include <cerrno>
#include <cctype>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <expected>
#include <filesystem>
#include <future>
#include <optional>
#include <span>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <vector>

#include "bash-safety.h"

#ifndef _WIN32
// glibc declares it in <unistd.h>, macOS in no header. It is the C runtime's
// own variable, so it cannot be const.
// NOLINTNEXTLINE(readability-redundant-declaration,cppcoreguidelines-avoid-non-const-global-variables)
extern char** environ;
#endif

#ifndef _WIN32
namespace {

void closeDescriptor(int& descriptor) {
    if (descriptor != -1) {
        close(descriptor);
        descriptor = -1;
    }
}

void signalProcess(const pid_t pid, const int signal_number) {
    // The child creates its own process group before exec. Signalling the
    // group also reaches commands that spawn descendants. Fall back to the
    // child itself if group creation lost a race or was unavailable.
    if (getpgid(pid) == pid) {
        if (kill(-pid, signal_number) == 0 || errno == ESRCH) {
            return;
        }
    }
    kill(pid, signal_number);
}

void killAndReap(const pid_t pid) {
    signalProcess(pid, SIGKILL);
    int status = 0;
    while (waitpid(pid, &status, 0) == -1 && errno == EINTR) {}
}

std::string systemError(const std::string_view operation, const int error_number) {
    return std::string(operation) + ": " + std::generic_category().message(error_number);
}

using PipeDescriptors = std::array<int, 2>;
constexpr nfds_t stream_count = 2;

void createPipes(PipeDescriptors& stdout_pipe, PipeDescriptors& stderr_pipe) {
    if (pipe(stdout_pipe.data()) == -1) {
        throw std::runtime_error(systemError("pipe failed", errno));
    }
    if (pipe(stderr_pipe.data()) == -1) {
        const int error_number = errno;
        closeDescriptor(stdout_pipe[0]);
        closeDescriptor(stdout_pipe[1]);
        throw std::runtime_error(systemError("pipe failed", error_number));
    }
}

// Runs in the forked child: redirects output into the pipes and execs the
// command. Only async-signal-safe calls are allowed here. A program, run by
// runProgram(), comes with its complete environment.
[[noreturn]] void execChild(PipeDescriptors& stdout_pipe, PipeDescriptors& stderr_pipe, std::vector<char*>& argv,
                            char** program_environment) {
    closeDescriptor(stdout_pipe[0]);
    closeDescriptor(stderr_pipe[0]);

    // A separate group lets interruption terminate the whole command
    // tree instead of leaving grandchildren running in the background.
    setpgid(0, 0);
    if (dup2(stdout_pipe[1], STDOUT_FILENO) == -1 || dup2(stderr_pipe[1], STDERR_FILENO) == -1) {
        _exit(126);
    }
    closeDescriptor(stdout_pipe[1]);
    closeDescriptor(stderr_pipe[1]);
    // The forking thread may block signals (a headless run waits for them
    // with sigwait()), and the mask survives exec.
    sigset_t no_signals;
    sigemptyset(&no_signals);
    // NOLINTNEXTLINE(concurrency-mt-unsafe): the forked child runs a single thread.
    sigprocmask(SIG_SETMASK, &no_signals, nullptr);
    if (program_environment != nullptr) {
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): open(2) is variadic for its mode argument.
        int null_input = open("/dev/null", O_RDONLY);
        if (null_input == -1 || dup2(null_input, STDIN_FILENO) == -1) _exit(126);
        closeDescriptor(null_input);
        // An ignored SIGINT survives exec, as in a background job; a stop
        // must still reach the program. Nothing can report a failure here.
        static_cast<void>(std::signal(SIGINT, SIG_DFL));
        static_cast<void>(std::signal(SIGTERM, SIG_DFL));
        // Replacing the pointer is a plain store, so unlike setenv() it is
        // safe here, and execvp() passes it on.
        environ = program_environment;
    }

    execvp(argv.front(), argv.data());

    // execvp() returns only on failure. Use the C system call here
    // because C++ streams are not safe after fork in a multithreaded process.
    // NOLINTNEXTLINE(concurrency-mt-unsafe): the forked child runs a single thread and must not allocate.
    const char* message = std::strerror(errno);
    // Nothing can report a failed write from here, so the results are dropped.
    [[maybe_unused]] const ssize_t message_written = ::write(STDERR_FILENO, message, std::strlen(message));
    [[maybe_unused]] const ssize_t newline_written = ::write(STDERR_FILENO, "\n", 1);
    _exit(127);
}

// Everything the parent tracks while it waits for the child and drains its
// stdout and stderr pipes.
struct ChildProcess {
    pid_t pid = -1;
    std::array<pollfd, stream_count> descriptors{};
    int open_streams = 2;
    int status = 0;
    bool exited = false;
    bool sent_interrupt = false;
    bool sent_kill = false;
    bool timed_out = false;
    std::chrono::seconds interrupt_grace{1};  // three for a program, which stops its own commands first
    std::chrono::steady_clock::time_point interrupt_time;
};

// Kills the child at the deadline, interrupts it on stop, and escalates an
// interrupt that has been ignored for its grace period.
void signalChild(ChildProcess& child, const std::stop_token& stop_token,
                 const std::optional<std::chrono::steady_clock::time_point>& deadline) {
    if (child.exited) return;
    if (deadline && std::chrono::steady_clock::now() >= *deadline && !child.sent_kill) {
        signalProcess(child.pid, SIGKILL);
        child.sent_kill = true;
        child.timed_out = true;
    }
    if (stop_token.stop_requested() && !child.sent_interrupt) {
        signalProcess(child.pid, SIGINT);
        child.sent_interrupt = true;
        child.interrupt_time = std::chrono::steady_clock::now();
    }
    if (child.sent_interrupt && !child.sent_kill &&
        std::chrono::steady_clock::now() - child.interrupt_time >= child.interrupt_grace) {
        // SIGINT gives well-behaved commands time to clean up. SIGKILL
        // guarantees that interrupt() cannot wait forever otherwise.
        signalProcess(child.pid, SIGKILL);
        child.sent_kill = true;
    }
}

void reapChild(ChildProcess& child) {
    if (child.exited) return;
    const pid_t wait_result = waitpid(child.pid, &child.status, WNOHANG);
    if (wait_result == child.pid) {
        child.exited = true;
    } else if (wait_result == -1 && errno != EINTR) {
        const int error_number = errno;
        closeDescriptor(child.descriptors[0].fd);
        closeDescriptor(child.descriptors[1].fd);
        throw std::runtime_error(systemError("waitpid failed", error_number));
    }
}

// Waits briefly for output. Returns false when there is nothing to read yet.
bool waitForOutput(ChildProcess& child) {
    if (child.open_streams == 0) {
        // poll() with no live descriptors provides a short cancellable
        // wait while the process finishes after closing its streams.
        poll(nullptr, 0, 50);
        return false;
    }

    const int poll_result = poll(child.descriptors.data(), stream_count, 100);
    if (poll_result == -1) {
        if (errno == EINTR) {
            return false;
        }
        const int error_number = errno;
        closeDescriptor(child.descriptors[0].fd);
        closeDescriptor(child.descriptors[1].fd);
        killAndReap(child.pid);
        throw std::runtime_error(systemError("poll failed", error_number));
    }
    return true;
}

void readStream(pollfd& descriptor, std::string& destination, const std::span<char> buffer, int& open_streams) {
    if (descriptor.fd == -1) {
        return;
    }

    if ((descriptor.revents & (POLLIN | POLLHUP)) != 0) {
        const ssize_t count = ::read(descriptor.fd, buffer.data(), buffer.size());
        if (count > 0) {
            destination.append(buffer.data(), static_cast<std::size_t>(count));
        } else if (count == 0 || errno != EINTR) {
            closeDescriptor(descriptor.fd);
            --open_streams;
        }
    }

    if (descriptor.fd != -1 && (descriptor.revents & (POLLERR | POLLNVAL)) != 0) {
        closeDescriptor(descriptor.fd);
        --open_streams;
    }
}

// status stays non-const: macOS's W* macros cast its address to int*.
int exitCode(int status) {
    if (WIFEXITED(status)) {
        return WEXITSTATUS(status);
    }
    if (WIFSIGNALED(status)) {
        return 128 + WTERMSIG(status);
    }
    return -1;
}

microcodex::BashCommandResult runProcess(
    const std::vector<std::string>& arguments, const std::stop_token stop_token,
    const std::optional<std::chrono::steady_clock::time_point> deadline = std::nullopt,
    char** program_environment = nullptr) {
    if (stop_token.stop_requested()) {
        throw std::runtime_error("Command interrupted");
    }
    if (arguments.empty()) {
        throw std::invalid_argument("command must not be empty");
    }

    // execvp() takes mutable strings, so it gets its own copies.
    std::vector<std::string> writable_arguments = arguments;
    std::vector<char*> argv;
    argv.reserve(writable_arguments.size() + 1);
    for (std::string& argument : writable_arguments) {
        argv.push_back(argument.data());
    }
    // execvp() requires a null-terminated argument vector.
    argv.push_back(nullptr);

    PipeDescriptors stdout_pipe{-1, -1};
    PipeDescriptors stderr_pipe{-1, -1};
    createPipes(stdout_pipe, stderr_pipe);

    const pid_t pid = fork();
    if (pid == -1) {
        const int error_number = errno;
        closeDescriptor(stdout_pipe[0]);
        closeDescriptor(stdout_pipe[1]);
        closeDescriptor(stderr_pipe[0]);
        closeDescriptor(stderr_pipe[1]);
        throw std::runtime_error(systemError("fork failed", error_number));
    }
    if (pid == 0) {
        execChild(stdout_pipe, stderr_pipe, argv, program_environment);
    }

    closeDescriptor(stdout_pipe[1]);
    closeDescriptor(stderr_pipe[1]);
    // The child also calls setpgid(); doing it in the parent closes the
    // short race before the child reaches that line. EACCES/ESRCH are safe
    // here because the child has either exec'd or already exited.
    setpgid(pid, pid);

    microcodex::BashCommandResult result{};
    std::array<char, 4096> buffer{};
    ChildProcess child{
        .pid = pid,
        .descriptors = {{{.fd = stdout_pipe[0], .events = POLLIN, .revents = 0},
                         {.fd = stderr_pipe[0], .events = POLLIN, .revents = 0}}},
    };
    if (program_environment != nullptr) child.interrupt_grace = std::chrono::seconds(3);

    while (child.open_streams > 0 || !child.exited) {
        signalChild(child, stop_token, deadline);
        reapChild(child);
        if (!waitForOutput(child)) {
            continue;
        }
        readStream(child.descriptors[0], result.standard_output, buffer, child.open_streams);
        readStream(child.descriptors[1], result.standard_error, buffer, child.open_streams);
    }

    if (child.timed_out) {
        throw std::runtime_error("Command timed out");
    }
    result.error_code = exitCode(child.status);
    return result;
}

std::string shellSingleQuote(const std::string_view value) {
    std::string quoted;
    quoted.reserve(value.size() + 8);
    for (const char character : value) {
        if (character == '\'') {
            quoted += "'\\''";
        } else {
            quoted += character;
        }
    }
    return quoted;
}

std::string shellRcPrefix(const std::filesystem::path& shell) {
    const std::string name = shell.filename().string();
    if (name == "zsh") {
        return R"(if [[ -n "$ZDOTDIR" ]]; then __microcodex_rc="$ZDOTDIR/.zshrc"; else __microcodex_rc="$HOME/.zshrc"; fi; [[ -r "$__microcodex_rc" ]] && . "$__microcodex_rc"; unset __microcodex_rc; )";
    }
    if (name == "bash") {
        return R"(if [[ -z "$BASH_ENV" && -r "$HOME/.bashrc" ]]; then . "$HOME/.bashrc"; fi; )";
    }
    return R"(if [ -n "$ENV" ] && [ -r "$ENV" ]; then . "$ENV"; fi; )";
}

class UserShellContext {
public:
    explicit UserShellContext(const std::stop_token stop_token) {
        const char* configured = std::getenv("SHELL");
        const std::string_view configured_shell = configured != nullptr ? configured : "";
        shell_ = configured_shell.empty() ? std::filesystem::path("/bin/sh") : std::filesystem::path(configured_shell);
        std::error_code error;
        if (!std::filesystem::is_regular_file(shell_, error)) {
            shell_ = "/bin/sh";
        }

        std::string pattern =
            (std::filesystem::temp_directory_path(error) / "microcodex-shell-snapshot.XXXXXX").string();
        if (error) return;
        std::vector<char> writable(pattern.begin(), pattern.end());
        writable.push_back('\0');
        const int descriptor = mkstemp(writable.data());
        if (descriptor == -1) return;
        close(descriptor);
        snapshot_ = writable.data();

        const std::string snapshot_path = shellSingleQuote(snapshot_.string());
        const std::string script = shellRcPrefix(shell_) + "unset PWD OLDPWD; export -p > '" + snapshot_path + "'";
        if (captureSnapshot(script, stop_token)) {
            valid_snapshot_ = true;
            return;
        }
        std::filesystem::remove(snapshot_, error);
        snapshot_.clear();
    }

    UserShellContext(const UserShellContext&) = delete;
    UserShellContext& operator=(const UserShellContext&) = delete;
    UserShellContext(UserShellContext&&) = delete;
    UserShellContext& operator=(UserShellContext&&) = delete;

    ~UserShellContext() {
        if (!snapshot_.empty()) {
            std::error_code error;
            std::filesystem::remove(snapshot_, error);
        }
    }

    [[nodiscard]] std::vector<std::string> command(const std::string_view script) const {
        if (valid_snapshot_) {
            const std::string snapshot_path = shellSingleQuote(snapshot_.string());
            return {
                shell_.string(),
                "-c",
                "if . '" + snapshot_path + "' >/dev/null 2>&1; then :; fi\n\n" + std::string(script),
            };
        }
        return {
            shell_.string(),
            "-lc",
            shellRcPrefix(shell_) + std::string(script),
        };
    }

private:
    // Runs the login shell once to export its environment into snapshot_.
    // Shell startup is best-effort: on any failure the caller falls back to
    // the user's login shell, which still sources its interactive rc file.
    [[nodiscard]] bool captureSnapshot(const std::string& script, const std::stop_token stop_token) const {
        try {
            const auto captured = runProcess({shell_.string(), "-lc", script}, stop_token,
                                             std::chrono::steady_clock::now() + std::chrono::seconds(10));
            std::error_code error;
            return captured.error_code == 0 && std::filesystem::file_size(snapshot_, error) != 0 && !error;
        } catch (...) {
            return false;
        }
    }

    std::filesystem::path shell_;
    std::filesystem::path snapshot_;
    bool valid_snapshot_ = false;
};

const UserShellContext& userShellContext(const std::stop_token stop_token) {
    // Static initialization is thread-safe. Passing the first caller's stop
    // token keeps the one-time snapshot capture interruptible as well.
    static const UserShellContext context(stop_token);
    return context;
}

}  // namespace

#else

namespace {

class WindowsHandle {
public:
    WindowsHandle() = default;
    explicit WindowsHandle(HANDLE handle) : handle_(handle) {}
    WindowsHandle(const WindowsHandle&) = delete;
    WindowsHandle& operator=(const WindowsHandle&) = delete;
    WindowsHandle(WindowsHandle&& other) noexcept : handle_(other.handle_) { other.handle_ = nullptr; }
    WindowsHandle& operator=(WindowsHandle&& other) noexcept {
        if (this != &other) {
            reset();
            handle_ = other.handle_;
            other.handle_ = nullptr;
        }
        return *this;
    }
    ~WindowsHandle() { reset(); }

    [[nodiscard]] HANDLE get() const { return handle_; }
    [[nodiscard]] explicit operator bool() const { return handle_ != nullptr && handle_ != INVALID_HANDLE_VALUE; }
    void reset(HANDLE handle = nullptr) {
        if (handle_ != nullptr && handle_ != INVALID_HANDLE_VALUE) CloseHandle(handle_);
        handle_ = handle;
    }

private:
    HANDLE handle_ = nullptr;
};

std::string windowsError(const std::string_view operation, const DWORD error = GetLastError()) {
    return std::string(operation) + ": Windows error " + std::to_string(error);
}

std::wstring wideString(const std::string_view value, const UINT code_page) {
    if (value.empty()) return {};
    const DWORD flags = code_page == CP_UTF8 ? MB_ERR_INVALID_CHARS : 0;
    int length = MultiByteToWideChar(code_page, flags, value.data(), static_cast<int>(value.size()), nullptr, 0);
    UINT actual_page = code_page;
    if (length <= 0 && code_page == CP_UTF8) {
        actual_page = CP_ACP;
        length = MultiByteToWideChar(actual_page, 0, value.data(), static_cast<int>(value.size()), nullptr, 0);
    }
    if (length <= 0) throw std::runtime_error(windowsError("Could not convert command text", GetLastError()));
    std::wstring wide(static_cast<std::size_t>(length), L'\0');
    MultiByteToWideChar(actual_page, actual_page == CP_UTF8 ? MB_ERR_INVALID_CHARS : 0, value.data(),
                        static_cast<int>(value.size()), wide.data(), length);
    return wide;
}

std::wstring wideEnvironmentBlock(char** program_environment) {
    if (program_environment == nullptr) return {};
    std::wstring block;
    for (char** entry = program_environment; *entry != nullptr; ++entry) {
        block += wideString(*entry, CP_ACP);
        block += L'\0';
    }
    block += L'\0';
    return block;
}

std::string quoteArgument(const std::string_view argument) {
    if (!argument.empty() && argument.find_first_of(" \t\n\v\"") == std::string_view::npos) {
        return std::string(argument);
    }
    std::string quoted = "\"";
    std::size_t backslashes = 0;
    for (const char character : argument) {
        if (character == '\\') {
            ++backslashes;
            continue;
        }
        if (character == '"') {
            quoted.append(backslashes * 2 + 1, '\\');
            quoted += '"';
        } else {
            quoted.append(backslashes, '\\');
            quoted += character;
        }
        backslashes = 0;
    }
    quoted.append(backslashes * 2, '\\');
    quoted += '"';
    return quoted;
}

std::string commandLine(const std::vector<std::string>& arguments) {
    std::string line;
    for (const std::string& argument : arguments) {
        if (!line.empty()) line += ' ';
        line += quoteArgument(argument);
    }
    return line;
}

void createPipePair(WindowsHandle& read_end, WindowsHandle& write_end, const std::string_view name) {
    SECURITY_ATTRIBUTES security{.nLength = sizeof(security), .lpSecurityDescriptor = nullptr, .bInheritHandle = TRUE};
    HANDLE raw_read = nullptr;
    HANDLE raw_write = nullptr;
    if (!CreatePipe(&raw_read, &raw_write, &security, 0)) {
        throw std::runtime_error(windowsError(std::string(name) + " pipe creation failed"));
    }
    read_end.reset(raw_read);
    write_end.reset(raw_write);
    if (!SetHandleInformation(read_end.get(), HANDLE_FLAG_INHERIT, 0)) {
        throw std::runtime_error(windowsError("Could not configure pipe inheritance"));
    }
}

std::string readPipe(const HANDLE pipe) {
    std::string output;
    std::array<char, 4096> buffer{};
    while (true) {
        DWORD count = 0;
        if (!ReadFile(pipe, buffer.data(), static_cast<DWORD>(buffer.size()), &count, nullptr) || count == 0) break;
        output.append(buffer.data(), count);
    }
    return output;
}

microcodex::BashCommandResult runProcess(
    const std::vector<std::string>& arguments, const std::stop_token stop_token,
    const std::optional<std::chrono::steady_clock::time_point> deadline = std::nullopt,
    char** program_environment = nullptr, const std::string* raw_command_line = nullptr) {
    if (stop_token.stop_requested()) throw std::runtime_error("Command interrupted");
    if (arguments.empty()) throw std::invalid_argument("command must not be empty");

    WindowsHandle stdout_read;
    WindowsHandle stdout_write;
    WindowsHandle stderr_read;
    WindowsHandle stderr_write;
    createPipePair(stdout_read, stdout_write, "stdout");
    createPipePair(stderr_read, stderr_write, "stderr");

    SECURITY_ATTRIBUTES security{.nLength = sizeof(security), .lpSecurityDescriptor = nullptr, .bInheritHandle = TRUE};
    WindowsHandle null_input(CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &security,
                                         OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));

    if (!null_input) throw std::runtime_error("Could not open NUL for command input");

    // Inheriting every open inheritable handle would leak unrelated pipe ends
    // into concurrent child processes and keep their readers stuck at EOF.
    // Windows therefore requires an explicit handle list for this process.
    HANDLE inherited[]{null_input.get(), stdout_write.get(), stderr_write.get()};
    SIZE_T attribute_size = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &attribute_size);
    std::vector<unsigned char> attribute_storage(attribute_size);
    auto* attribute_list = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attribute_storage.data());
    if (!InitializeProcThreadAttributeList(attribute_list, 1, 0, &attribute_size)) {
        throw std::runtime_error(windowsError("Could not initialize process attributes"));
    }
    if (!UpdateProcThreadAttribute(attribute_list, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherited, sizeof(inherited),
                                   nullptr, nullptr)) {
        const DWORD error = GetLastError();
        DeleteProcThreadAttributeList(attribute_list);
        throw std::runtime_error(windowsError("Could not configure process handle inheritance", error));
    }

    STARTUPINFOEXW startup{};
    startup.StartupInfo.cb = sizeof(startup);
    startup.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    startup.StartupInfo.hStdInput = null_input.get();
    startup.StartupInfo.hStdOutput = stdout_write.get();
    startup.StartupInfo.hStdError = stderr_write.get();
    startup.lpAttributeList = attribute_list;

    const std::string line = raw_command_line != nullptr ? *raw_command_line : commandLine(arguments);
    const std::wstring wide_line = wideString(line, CP_UTF8);
    std::vector<wchar_t> writable(wide_line.begin(), wide_line.end());
    writable.push_back(L'\0');
    std::wstring environment = wideEnvironmentBlock(program_environment);
    DWORD creation_flags = CREATE_NEW_PROCESS_GROUP | CREATE_SUSPENDED | EXTENDED_STARTUPINFO_PRESENT;
    if (!environment.empty()) creation_flags |= CREATE_UNICODE_ENVIRONMENT;
    PROCESS_INFORMATION process{};
    const BOOL created = CreateProcessW(nullptr, writable.data(), nullptr, nullptr, TRUE, creation_flags,
                                        environment.empty() ? nullptr : environment.data(), nullptr, &startup.StartupInfo,
                                        &process);
    const DWORD create_error = GetLastError();
    DeleteProcThreadAttributeList(attribute_list);
    if (!created) {
        throw std::runtime_error(windowsError("Could not start command", create_error));
    }
    stdout_write.reset();
    stderr_write.reset();
    WindowsHandle process_handle(process.hProcess);
    WindowsHandle thread_handle(process.hThread);
    WindowsHandle job(CreateJobObjectA(nullptr, nullptr));
    auto failSuspendedProcess = [&](const std::string& message) {
        TerminateProcess(process_handle.get(), 1);
        throw std::runtime_error(message);
    };
    if (!job) failSuspendedProcess(windowsError("Could not create command job", GetLastError()));
    if (!AssignProcessToJobObject(job.get(), process_handle.get())) {
        failSuspendedProcess(windowsError("Could not assign command job", GetLastError()));
    }
    if (ResumeThread(thread_handle.get()) == static_cast<DWORD>(-1)) {
        const DWORD resume_error = GetLastError();
        TerminateProcess(process_handle.get(), 1);
        throw std::runtime_error(windowsError("Could not resume command", resume_error));
    }

    microcodex::BashCommandResult result{};
    // ReadFile is the reliable EOF signal on Windows: PeekNamedPipe may report
    // success with zero available bytes even after the last writer has closed.
    // Blocking reader threads also preserve output written by grandchildren
    // that inherited the pipe, matching POSIX pipe semantics.
    auto stdout_reader = std::async(std::launch::async, [&stdout_read] { return readPipe(stdout_read.get()); });
    auto stderr_reader = std::async(std::launch::async, [&stderr_read] { return readPipe(stderr_read.get()); });
    bool process_exited = false;
    bool interrupted = false;
    bool timed_out = false;
    const auto terminate_tree = [&job, &process_handle] {
        if (job) {
            TerminateJobObject(job.get(), 1);
        } else {
            TerminateProcess(process_handle.get(), 1);
        }
    };

    while (true) {
        if (stop_token.stop_requested() && !interrupted) {
            interrupted = true;
            terminate_tree();
        }
        if (deadline && std::chrono::steady_clock::now() >= *deadline && !timed_out) {
            timed_out = true;
            terminate_tree();
        }

        if (!process_exited && WaitForSingleObject(process_handle.get(), 0) == WAIT_OBJECT_0) {
            process_exited = true;
        }
        const bool stdout_done = stdout_reader.wait_for(std::chrono::seconds(0)) == std::future_status::ready;
        const bool stderr_done = stderr_reader.wait_for(std::chrono::seconds(0)) == std::future_status::ready;
        if (process_exited && stdout_done && stderr_done) break;
        Sleep(10);
    }

    result.standard_output = stdout_reader.get();
    result.standard_error = stderr_reader.get();
    DWORD exit_code = 1;
    GetExitCodeProcess(process_handle.get(), &exit_code);
    if (timed_out) throw std::runtime_error("Command timed out");
    result.error_code = static_cast<int>(exit_code);
    return result;
}

// Executes a small, non-interactive POSIX shell builtin subset natively.
// Scripts using expansion, pipelines, redirection, or external commands
// return nullopt and continue through the external shell below.
std::optional<std::vector<std::vector<std::string>>> parseBuiltinShell(const std::string_view script) {
    std::vector<std::vector<std::string>> commands;
    std::vector<std::string> command;
    std::string token;
    bool started = false;
    bool single = false;
    bool doubled = false;
    const auto finish = [&] {
        if (started) {
            command.push_back(token);
            token.clear();
            started = false;
        }
        if (!command.empty()) {
            commands.push_back(command);
            command.clear();
        }
    };
    for (std::size_t index = 0; index < script.size(); ++index) {
        const char c = script[index];
        if (single) {
            if (c == '\'') single = false; else token += c;
            started = true;
            continue;
        }
        if (doubled) {
            if (c == '"') doubled = false;
            else if (c == '$' || c == '`') return std::nullopt;
            else if (c == static_cast<char>(92) && index + 1 < script.size() &&
                     (script[index + 1] == '"' || script[index + 1] == static_cast<char>(92))) {
                token += script[++index];
            }
            else token += c;
            started = true;
            continue;
        }
        if (c == '\'') { single = true; started = true; }
        else if (c == '"') { doubled = true; started = true; }
        else if (c == static_cast<char>(92)) {
            if (++index == script.size()) return std::nullopt;
            token += script[index];
            started = true;
        } else if (c == ' ' || c == '\t' || c == '\r') {
            if (started) {
                command.push_back(token);
                token.clear();
                started = false;
            }
        } else if (c == ';' || c == '\n') {
            finish();
        } else if (std::string_view("|&<>$`*?[]()").find(c) != std::string_view::npos) {
            return std::nullopt;
        } else {
            token += c;
            started = true;
        }
    }
    if (single || doubled) return std::nullopt;
    finish();
    if (commands.empty()) return std::nullopt;
    return commands;
}

std::optional<std::string> printfEscapeOutput(const std::string& format, const std::vector<std::string>& arguments) {
    std::string output;
    std::size_t argument = 0;
    const char* locale = std::getenv("LC_ALL");
    if (locale == nullptr || *locale == 0) locale = std::getenv("LC_CTYPE");
    if (locale == nullptr || *locale == 0) locale = std::getenv("LANG");
    std::string locale_name = locale != nullptr ? locale : "";
    for (char& c : locale_name) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    const bool utf8_locale = locale_name.find("utf-8") != std::string::npos || locale_name.find("utf8") != std::string::npos;
    while (true) {
        bool consumed = false;
        for (std::size_t index = 0; index < format.size(); ++index) {
            if (format[index] == static_cast<char>(92) && index + 1 < format.size()) {
                const char escape = format[++index];
                auto appendUtf8 = [&output](const unsigned int codepoint) {
                    if (codepoint < 0x80) output += static_cast<char>(codepoint);
                    else if (codepoint < 0x800) {
                        output += static_cast<char>(0xc0 | (codepoint >> 6));
                        output += static_cast<char>(0x80 | (codepoint & 0x3f));
                    } else if (codepoint < 0x10000) {
                        output += static_cast<char>(0xe0 | (codepoint >> 12));
                        output += static_cast<char>(0x80 | ((codepoint >> 6) & 0x3f));
                        output += static_cast<char>(0x80 | (codepoint & 0x3f));
                    } else {
                        output += static_cast<char>(0xf0 | (codepoint >> 18));
                        output += static_cast<char>(0x80 | ((codepoint >> 12) & 0x3f));
                        output += static_cast<char>(0x80 | ((codepoint >> 6) & 0x3f));
                        output += static_cast<char>(0x80 | (codepoint & 0x3f));
                    }
                };
                auto hexValue = [](const char digit) -> int {
                    if (digit >= '0' && digit <= '9') return digit - '0';
                    if (digit >= 'a' && digit <= 'f') return digit - 'a' + 10;
                    if (digit >= 'A' && digit <= 'F') return digit - 'A' + 10;
                    return -1;
                };
                if (escape == 'n') output += '\n';
                else if (escape == 't') output += '\t';
                else if (escape == 'r') output += '\r';
                else if (escape == 'a') output += '\a';
                else if (escape == 'b') output += '\b';
                else if (escape == 'e') output += static_cast<char>(27);
                else if (escape == 'f') output += '\f';
                else if (escape == 'v') output += '\v';
                else if (escape == static_cast<char>(92)) output += static_cast<char>(92);
                else if (escape >= '0' && escape <= '7') {
                    unsigned int value = static_cast<unsigned int>(escape - '0');
                    int digits = 1;
                    while (digits < 3 && index + 1 < format.size() && format[index + 1] >= '0' && format[index + 1] <= '7') {
                        value = value * 8 + static_cast<unsigned int>(format[++index] - '0');
                        ++digits;
                    }
                    output += static_cast<char>(value & 0xff);
                } else if (escape == 'x' || escape == 'u' || escape == 'U') {
                    const int maximum_digits = escape == 'x' ? 2 : escape == 'u' ? 4 : 8;
                    unsigned int value = 0;
                    int digits = 0;
                    while (digits < maximum_digits && index + 1 < format.size() && hexValue(format[index + 1]) >= 0) {
                        value = value * 16 + static_cast<unsigned int>(hexValue(format[++index]));
                        ++digits;
                    }
                    if (digits == 0) {
                        output += static_cast<char>(92);
                        output += escape;
                    } else if (escape == 'x') output += static_cast<char>(value & 0xff);
                    else if (utf8_locale) appendUtf8(value);
                    else if (value <= 0xff) output += static_cast<char>(value);
                    else {
                        // Bash preserves non-representable Unicode escapes in
                        // single-byte locales, normalized to uppercase hex.
                        output += static_cast<char>(92);
                        output += value <= 0xffff ? 'u' : 'U';
                        const int width = value <= 0xffff ? 4 : 8;
                        constexpr char uppercase_hex[] = "0123456789ABCDEF";
                        for (int shift = (width - 1) * 4; shift >= 0; shift -= 4) {
                            output += uppercase_hex[(value >> shift) & 0xf];
                        }
                    }
                } else {
                    // Bash leaves unknown escapes intact (for example, a
                    // Windows path like C:\logs keeps its backslash before l).
                    output += static_cast<char>(92);
                    output += escape;
                }
                continue;
            }
            if (format[index] != '%' || index + 1 == format.size()) {
                output += format[index];
                continue;
            }
            const char conversion = format[++index];
            if (conversion == '%') {
                output += '%';
                continue;
            }
            const std::string value = argument < arguments.size() ? arguments[argument++] : std::string{};
            consumed = true;
            if (conversion == 's') {
                output += value;
            } else if (conversion == 'd' || conversion == 'i' || conversion == 'u') {
                try {
                    output += std::to_string(value.empty() ? 0 : std::stoll(value, nullptr, 0));
                } catch (...) {
                    output += '0';
                }
            } else {
                return std::nullopt;
            }
        }
        if (argument >= arguments.size() || !consumed) break;
    }
    return output;
}

std::optional<microcodex::BashCommandResult> runBuiltinShell(const std::string& script, const std::stop_token stop_token) {
    const auto commands = parseBuiltinShell(script);
    if (!commands) return std::nullopt;
    microcodex::BashCommandResult combined{};
    for (const std::vector<std::string>& command : *commands) {
        if (command.empty()) return std::nullopt;
        microcodex::BashCommandResult current{};
        const std::string& name = command.front();
        if (name == "true" && command.size() == 1) {
        } else if (name == "false" && command.size() == 1) {
            current.error_code = 1;
        } else if (name == "pwd" && command.size() == 1) {
            current.standard_output = std::filesystem::current_path().generic_string() + '\n';
        } else if (name == "echo") {
            bool newline = true;
            std::size_t first = 1;
            if (first < command.size() && command[first] == "-n") {
                newline = false;
                ++first;
            }
            for (std::size_t index = first; index < command.size(); ++index) {
                if (index != first) current.standard_output += ' ';
                current.standard_output += command[index];
            }
            if (newline) current.standard_output += '\n';
        } else if (name == "printf" && command.size() >= 2) {
            auto output = printfEscapeOutput(command[1], std::vector<std::string>(command.begin() + 2, command.end()));
            if (!output) return std::nullopt;
            current.standard_output = *output;
        } else if (name == "sleep" && command.size() == 2) {
            double seconds = 0;
            try {
                seconds = std::stod(command[1]);
            } catch (...) {
                current.standard_error = "sleep: invalid time interval '" + command[1] + "'\n";
                current.error_code = 1;
                combined.standard_output += current.standard_output;
                combined.standard_error += current.standard_error;
                combined.error_code = current.error_code;
                continue;
            }
            const auto end = std::chrono::steady_clock::now() + std::chrono::duration<double>(seconds);
            while (!stop_token.stop_requested() && std::chrono::steady_clock::now() < end) {
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
        } else {
            return std::nullopt;
        }
        combined.standard_output += current.standard_output;
        combined.standard_error += current.standard_error;
        combined.error_code = current.error_code;
        if (stop_token.stop_requested()) break;
    }
    return combined;
}


// Search only absolute PATH entries. Windows otherwise includes the process
// working directory, which would let a repository-supplied bash.exe run.
std::string findBashOnPath() {
    const char* path = std::getenv("PATH");
    if (path == nullptr) return {};
    std::string search_path;
    std::string_view remaining(path);
    while (true) {
        const std::size_t separator = remaining.find(';');
        std::string entry(remaining.substr(0, separator));
        remaining = separator == std::string_view::npos ? std::string_view{} : remaining.substr(separator + 1);
        if (entry.size() >= 2 && entry.front() == '"' && entry.back() == '"') {
            entry = entry.substr(1, entry.size() - 2);
        }
        const std::filesystem::path entry_path(entry);
        if (!entry.empty() && entry != "." && entry_path.is_absolute()) {
            if (!search_path.empty()) search_path += ';';
            search_path += entry;
        }
        if (separator == std::string_view::npos) break;
    }
    if (search_path.empty()) return {};
    std::array<char, MAX_PATH> found{};
    if (SearchPathA(search_path.c_str(), "bash.exe", nullptr, static_cast<DWORD>(found.size()), found.data(), nullptr) == 0) {
        return {};
    }
    return found.data();
}

std::string shellSingleQuoted(const std::string_view value) {
    std::string quoted("'");
    for (const char character : value) {
        if (character == '\'') {
            quoted += "'\\''";
        } else {
            quoted += character;
        }
    }
    quoted += '\'';
    return quoted;
}

// Source startup in the current shell, but keep it from changing the command's
// working directory or output. eval delays parsing the user's script until
// after startup, so shell options enabled there (such as extglob) apply.
std::string bashStartupCommand(const std::string_view script) {
    return R"(__microcodex_pwd=$PWD; if [ -n "${HOME:-}" ] && [ -z "${BASH_ENV:-}" ] && [ -r "${HOME:-}/.bashrc" ]; then . "${HOME:-}/.bashrc" >/dev/null 2>&1; fi; builtin cd -- "$__microcodex_pwd" 2>/dev/null || exit 1; unset __microcodex_pwd; eval )" +
           shellSingleQuoted(script);
}

class UserShellContext {
public:
    explicit UserShellContext(const std::stop_token) {
        // Use bash when available because tool commands are POSIX shell
        // scripts; fall back to cmd.exe on minimal Windows installations.
        constexpr std::string_view fixed_shells[] = {
            "C:\\Program Files\\Git\\bin\\bash.exe",
            "C:\\tools\\msys64\\usr\\bin\\bash.exe",
        };
        for (const std::string_view fixed_shell : fixed_shells) {
            if (GetFileAttributesA(fixed_shell.data()) != INVALID_FILE_ATTRIBUTES) {
                shell_ = fixed_shell;
                bash_syntax_ = true;
                return;
            }
        }
        if (std::string found = findBashOnPath(); !found.empty()) {
            shell_ = std::move(found);
            bash_syntax_ = true;
            return;
        }
        const char* configured = std::getenv("ComSpec");
        if (configured != nullptr && std::filesystem::path(configured).is_absolute()) {
            shell_ = configured;
        } else {
            char system_directory[MAX_PATH]{};
            const UINT length = GetSystemDirectoryA(system_directory, static_cast<UINT>(std::size(system_directory)));
            shell_ = length != 0 && length < std::size(system_directory) ? std::string(system_directory) + "\\cmd.exe"
                                                                         : "C:\\Windows\\System32\\cmd.exe";
        }
    }

    [[nodiscard]] std::vector<std::string> command(const std::string_view script) const {
        // Source bash's interactive startup file without paying for a login
        // shell. This keeps PATH and exported variables available to tools.
        if (bash_syntax_) return {shell_, "-c", bashStartupCommand(script)};
        return {shell_, "/d", "/s", "/c", std::string(script)};
    }

    [[nodiscard]] bool usesCmd() const { return !bash_syntax_; }

    // cmd.exe parses the remainder of its own raw command line rather than
    // C-runtime argv; escaping inner quotes would leave literal backslashes.
    [[nodiscard]] std::string rawCommandLine(const std::string_view script) const {
        return quoteArgument(shell_) + " /d /s /c \"" + std::string(script) + "\"";
    }

private:
    std::string shell_;
    bool bash_syntax_ = false;
};

const UserShellContext& userShellContext(const std::stop_token stop_token) {
    static const UserShellContext context(stop_token);
    return context;
}

}  // namespace

#endif

namespace microcodex {

std::expected<BashCommandResult, std::string> bash(const std::string& cmd) { return bash(cmd, {}); }

std::expected<BashCommandResult, std::string> bash(const std::string& cmd, const std::stop_token stop_token) {
    try {
        if (cmd.empty()) {
            return std::unexpected("command must not be empty");
        }
        // Block lexically recognized destructive commands before starting the user's shell,
        // for example: `rm -rf path`, `git reset --hard`, `git clean -fd`, or `mkfs.ext4 device`.
        if (const auto reason = deniedBashCommandReason(cmd)) {
            return std::unexpected("command denied: " + std::string(*reason));
        }
#ifdef _WIN32
        if (auto builtin_result = runBuiltinShell(cmd, stop_token)) {
            if (stop_token.stop_requested()) {
                return std::unexpected("Command interrupted");
            }
            return *builtin_result;
        }
#endif
#ifdef _WIN32
        const UserShellContext& shell_context = userShellContext(stop_token);
        std::vector<std::string> invocation = shell_context.command(cmd);
        const std::optional<std::string> raw_command =
            shell_context.usesCmd() ? std::optional<std::string>(shell_context.rawCommandLine(cmd)) : std::nullopt;
        BashCommandResult result = runProcess(invocation, stop_token, std::nullopt, nullptr,
                                              raw_command ? &*raw_command : nullptr);
#else
        BashCommandResult result = runProcess(userShellContext(stop_token).command(cmd), stop_token);
#endif
        if (stop_token.stop_requested()) {
            return std::unexpected("Command interrupted");
        }
        return result;
    } catch (const std::exception& error) {
        return std::unexpected(error.what());
    }
}

std::expected<BashCommandResult, std::string> runProgramWithTimeout(const std::vector<std::string>& arguments,
                                                         std::string variable, const std::stop_token stop_token,
                                                         std::optional<std::chrono::seconds> timeout) {
    try {
        // getenv() returns the first match, so the variable goes first.
        std::vector<char*> environment{variable.data()};
        // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-pointer-arithmetic): environ is a null-terminated C array.
        for (char** entry = environ; *entry != nullptr; ++entry) environment.push_back(*entry);
        environment.push_back(nullptr);
        std::optional<std::chrono::steady_clock::time_point> deadline;
        if (timeout) deadline = std::chrono::steady_clock::now() + *timeout;
        BashCommandResult result = runProcess(arguments, stop_token, deadline, environment.data());
        if (stop_token.stop_requested()) {
            return std::unexpected("Command interrupted");
        }
        return result;
    } catch (const std::exception& error) {
        return std::unexpected(error.what());
    }
}

std::expected<BashCommandResult, std::string> runProgram(const std::vector<std::string>& arguments,
                                                         std::string variable, const std::stop_token stop_token) {
    return runProgramWithTimeout(arguments, std::move(variable), stop_token, std::nullopt);
}

}  // namespace microcodex
