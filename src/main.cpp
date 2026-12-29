#include "commands.hpp"
#include "generate.hpp"
#include "logger.hpp"
#include "settings.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <optional>
#include <poll.h>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

namespace fs = std::filesystem;

namespace
{

    const char *errnoName(int err)
    {
        switch (err)
        {
        case EACCES:
            return "EACCES";
        case EIO:
            return "EIO";
        case ELOOP:
            return "ELOOP";
        case ENAMETOOLONG:
            return "ENAMETOOLONG";
        case ENOENT:
            return "ENOENT";
        case ENOTDIR:
            return "ENOTDIR";
        default:
            return "UNKNOWN";
        }
    }

    std::string statFailureType(int err)
    {
        switch (err)
        {
        case EACCES:
            return " Permission was denied while reading file metadata.";
        case ELOOP:
            return " The path contains too many symbolic-link indirections.";
        case ENAMETOOLONG:
            return " The path is longer than the operating system allows.";
        case ENOENT:
            return " The file or directory does not exist, or it was removed while Zippy was checking it.";
        case ENOTDIR:
            return " A component of the path is not a directory.";
        default:
            return "";
        }
    }

    std::string toErrorMessage(const std::string &prefix)
    {
        return prefix + ": " + std::strerror(errno);
    }

    std::string toStatErrorMessage(const fs::path &path, int err)
    {
        return "failed to read modification time for \"" + path.string() + "\" (" + errnoName(err) + ", errno " + std::to_string(err) + "): " +
               std::strerror(err) + statFailureType(err);
    }

    std::int64_t statMtimeNs(const fs::path &path)
    {
        struct stat info{};
        if (::stat(path.c_str(), &info) != 0)
        {
            const int err = errno;
            throw std::runtime_error(toStatErrorMessage(path, err));
        }
        return static_cast<std::int64_t>(info.st_mtim.tv_sec) * 1'000'000'000LL + static_cast<std::int64_t>(info.st_mtim.tv_nsec);
    }

    std::string replaceAll(std::string source, std::string_view needle, std::string_view replacement)
    {
        std::size_t pos = 0;
        while ((pos = source.find(needle, pos)) != std::string::npos)
        {
            source.replace(pos, needle.size(), replacement);
            pos += replacement.size();
        }
        return source;
    }

    std::string expandPlaceholders(const std::string &command, const fs::path &filePath, const fs::path &dirPath)
    {
        std::string expanded = replaceAll(command, "{file}", filePath.string());
        return replaceAll(expanded, "{dir}", dirPath.string());
    }

    void outWriteAll(const std::string &text)
    {
        std::cout << text;
        std::cout.flush();
    }

    void printSettingsSummary(const Settings &settings, bool hasFile)
    {
        const std::uint64_t effectiveDelay = settings.delay.value_or(defaultDelayUs);
        std::cout << "Zippy configuration (" << (hasFile ? "from Zippy.json" : "defaults") << "):\n";
        std::cout << "  delay (us): " << effectiveDelay << '\n';
        std::cout << "  cmd      : " << settings.cmd << '\n';
        std::cout << "  save_log : " << (settings.saveLog ? "true" : "false") << '\n';
        std::cout << "  log_path : " << settings.logPath << '\n';
    }

    volatile std::sig_atomic_t stopSignal = 0;

    void requestStop(int signal)
    {
        stopSignal = signal;
    }

    void setSignalHandler(int signal, void (*handler)(int))
    {
        struct sigaction action{};
        action.sa_handler = handler;
        ::sigemptyset(&action.sa_mask);
        if (::sigaction(signal, &action, nullptr) != 0)
        {
            throw std::runtime_error(toErrorMessage("Failed to set signal handler"));
        }
    }

    class ChildProcess
    {
    public:
        explicit ChildProcess(Logger &logger) : logger_(logger) {}
        ChildProcess(const ChildProcess &) = delete;
        ChildProcess &operator=(const ChildProcess &) = delete;

        ~ChildProcess()
        {
            if (group_ > 0)
            {
                ::kill(-group_, SIGKILL);
            }
            closeOutput();
            wait();
        }

        void start(const std::string &cmd, const fs::path &cwd, bool captureOutput)
        {
            int stdoutPipe[2] = {-1, -1};
            int stderrPipe[2] = {-1, -1};

            if (captureOutput && (::pipe(stdoutPipe) != 0 || ::pipe(stderrPipe) != 0))
            {
                const auto message = toErrorMessage("Failed to create output pipes");
                closePipe(stdoutPipe);
                closePipe(stderrPipe);
                throw std::runtime_error(message);
            }

            const pid_t pid = ::fork();
            if (pid < 0)
            {
                const auto message = toErrorMessage("Failed to fork command");
                closePipe(stdoutPipe);
                closePipe(stderrPipe);
                throw std::runtime_error(message);
            }

            if (pid == 0)
            {
                // Exec resets caught signals. Reset them before joining the new group
                // so that a restart can also stop a child that has not exec'd yet.
                setSignalHandler(SIGINT, SIG_DFL);
                setSignalHandler(SIGTERM, SIG_DFL);
                if (::setpgid(0, 0) != 0 || ::chdir(cwd.c_str()) != 0)
                {
                    std::cerr << toErrorMessage("Failed to prepare command") << '\n';
                    _exit(126);
                }

                if (captureOutput)
                {
                    if (::dup2(stdoutPipe[1], STDOUT_FILENO) < 0 || ::dup2(stderrPipe[1], STDERR_FILENO) < 0)
                    {
                        std::cerr << toErrorMessage("Failed to redirect command output") << '\n';
                        _exit(126);
                    }
                    closePipe(stdoutPipe);
                    closePipe(stderrPipe);
                }

                ::execl("/bin/sh", "sh", "-c", cmd.c_str(), static_cast<char *>(nullptr));
                std::cerr << toErrorMessage("Failed to execute command") << '\n';
                _exit(127);
            }

            closeFd(stdoutPipe[1]);
            closeFd(stderrPipe[1]);
            output_[0].fd = stdoutPipe[0];
            output_[1].fd = stderrPipe[0];
            pid_ = pid;

            // Set the group from both sides of fork so shutdown can signal it
            // immediately. EACCES means the child has already exec'd.
            if (::setpgid(pid, pid) != 0 && errno != EACCES && errno != ESRCH)
            {
                const auto message = toErrorMessage("Failed to create command process group");
                ::kill(pid, SIGKILL);
                throw std::runtime_error(message);
            }
            group_ = pid;
        }

        std::optional<int> pollExit()
        {
            if (pid_ <= 0)
            {
                return std::nullopt;
            }

            int status = 0;
            const pid_t result = ::waitpid(pid_, &status, WNOHANG);
            if (result == pid_)
            {
                pid_ = -1;
                return status;
            }
            if (result < 0 && errno != EINTR)
            {
                throw std::runtime_error(toErrorMessage("Failed to check command status"));
            }
            return std::nullopt;
        }

        void stop()
        {
            if (group_ <= 0)
            {
                return;
            }

            signalGroup(SIGTERM);
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(500);
            while (groupExists() && std::chrono::steady_clock::now() < deadline)
            {
                readOutput(10);
                pollExit();
            }
            if (groupExists())
            {
                signalGroup(SIGKILL);
            }
            wait();

            // Drain output already in the pipes, with a bound in case a command
            // deliberately detached a descendant holding a pipe open.
            const auto drainDeadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(50);
            while (readOutput(0) && std::chrono::steady_clock::now() < drainDeadline)
            {
            }
            closeOutput();
            group_ = -1;
        }

        bool readOutput(int timeoutMs)
        {
            if (::poll(output_.data(), output_.size(), timeoutMs) <= 0)
            {
                return false;
            }
            for (std::size_t index = 0; index < output_.size(); ++index)
            {
                auto &pipe = output_[index];
                if (pipe.revents == 0)
                {
                    continue;
                }
                std::array<char, 4096> buffer{};
                const ssize_t count = ::read(pipe.fd, buffer.data(), buffer.size());
                if (count > 0)
                {
                    logger_.writeChildOutput(index == 0 ? STDOUT_FILENO : STDERR_FILENO,
                                             std::string_view(buffer.data(), static_cast<std::size_t>(count)));
                }
                else if (count == 0 || errno != EINTR)
                {
                    closeFd(pipe.fd);
                }
            }
            return true;
        }

    private:
        static void closeFd(int &fd)
        {
            if (fd >= 0)
            {
                ::close(fd);
                fd = -1;
            }
        }

        static void closePipe(int (&pipe)[2])
        {
            closeFd(pipe[0]);
            closeFd(pipe[1]);
        }

        void closeOutput()
        {
            for (auto &pipe : output_)
            {
                closeFd(pipe.fd);
            }
        }

        bool groupExists() const
        {
            return ::kill(-group_, 0) == 0 || errno == EPERM;
        }

        void signalGroup(int signal) const
        {
            if (::kill(-group_, signal) != 0 && errno != ESRCH)
            {
                throw std::runtime_error(toErrorMessage("Failed to stop command process group"));
            }
        }

        void wait()
        {
            if (pid_ > 0)
            {
                while (::waitpid(pid_, nullptr, 0) < 0 && errno == EINTR)
                {
                }
                pid_ = -1;
            }
        }

        Logger &logger_;
        pid_t pid_ = -1;
        pid_t group_ = -1;
        std::array<struct pollfd, 2> output_{{{-1, POLLIN, 0}, {-1, POLLIN, 0}}};
    };

    struct WatchState
    {
        std::int64_t mtime;
        fs::path filePath;
    };

    WatchState computeWatchState(const fs::path &watchDir, const std::optional<fs::path> &maybeFile)
    {
        if (maybeFile.has_value())
        {
            return WatchState{.mtime = statMtimeNs(*maybeFile), .filePath = *maybeFile};
        }

        std::int64_t bestMtime = statMtimeNs(watchDir);
        fs::path bestPath = watchDir;

        for (const auto &entry : fs::directory_iterator(watchDir))
        {
            const std::int64_t entryMtime = statMtimeNs(entry.path());
            if (entryMtime > bestMtime)
            {
                bestMtime = entryMtime;
                bestPath = entry.path();
            }
        }

        return WatchState{.mtime = bestMtime, .filePath = std::move(bestPath)};
    }

    int monitorScript(Logger &logger, std::uint64_t delayUs, const fs::path &watchDir, const std::optional<fs::path> &watchFile,
                      const Settings &settings)
    {
        setSignalHandler(SIGINT, requestStop);
        setSignalHandler(SIGTERM, requestStop);

        using Clock = std::chrono::steady_clock;
        WatchState state = computeWatchState(watchDir, watchFile);
        auto lastCheck = Clock::now();
        ChildProcess child(logger);
        unsigned int runNumber = 0;
        const auto startRun = [&]
        {
            const std::string cmd = expandPlaceholders(settings.cmd, state.filePath, watchDir);
            logger.watchRun(++runNumber, cmd);
            child.start(cmd, watchDir, settings.saveLog || logger.hasWatchDashboard());
            logger.setWatchStatus("Running #" + std::to_string(runNumber));
        };

        if (!stopSignal)
        {
            startRun();
        }

        while (!stopSignal)
        {
            if (const auto status = child.pollExit())
            {
                child.stop();
                logger.setWatchStatus({});
                const bool exited = WIFEXITED(*status);
                const int code = exited ? WEXITSTATUS(*status) : WTERMSIG(*status);
                const std::string message = "Run #" + std::to_string(runNumber) +
                                            (exited ? " exited with code " : " stopped by signal ") +
                                            std::to_string(code) + "; watching for changes";
                if (exited && code == 0)
                {
                    logger.success(message);
                }
                else
                {
                    logger.err(message);
                }
                logger.setWatchStatus("Waiting for changes");
            }

            const auto now = Clock::now();
            const auto elapsed = static_cast<std::uint64_t>(
                std::chrono::duration_cast<std::chrono::microseconds>(now - lastCheck).count());
            if (elapsed < delayUs)
            {
                const auto remaining = std::min<std::uint64_t>(delayUs - elapsed, 50'000);
                child.readOutput(static_cast<int>((remaining + 999) / 1000));
                continue;
            }

            lastCheck = now;
            WatchState next = computeWatchState(watchDir, watchFile);
            if (next.mtime != state.mtime)
            {
                const auto changedPath = next.filePath.lexically_relative(watchDir);
                logger.setWatchStatus({});
                if (logger.hasWatchDashboard())
                {
                    logger.warn(changedPath.string() + " changed  /  restarting as #" + std::to_string(runNumber + 1));
                }
                else
                {
                    logger.warn("Changed " + changedPath.string() + " -> restarting");
                }
                logger.setWatchStatus("Restarting");
                child.stop();
                state = std::move(next);
                if (!stopSignal)
                {
                    startRun();
                }
            }
            child.readOutput(0);
        }

        const bool hadDashboard = logger.hasWatchDashboard();
        logger.setWatchStatus({});
        child.stop();
        if (stopSignal == SIGINT && !hadDashboard && ::isatty(STDERR_FILENO))
        {
            std::cerr << '\n';
        }
        logger.info("Stopped");
        return 128 + stopSignal;
    }

    std::string readFile(const fs::path &path)
    {
        std::ifstream file(path, std::ios::in | std::ios::binary);
        if (!file.is_open())
        {
            throw std::runtime_error("failed to open file: " + path.string());
        }
        std::ostringstream buffer;
        buffer << file.rdbuf();
        return buffer.str();
    }

    void clearFile(const fs::path &path)
    {
        std::ofstream file(path, std::ios::out | std::ios::trunc | std::ios::binary);
        if (!file.is_open())
        {
            throw std::runtime_error("failed to clear file: " + path.string());
        }
    }

} // namespace

int main(int argc, char **argv)
{
    Logger logger("zippy");

    try
    {
        if (argc == 1)
        {
            logger.err("No path provided. Examples: zippy ./Main.hs or zippy .");
            return 1;
        }

        const std::string arg1 = argv[1];

        if (arg1 == "--help" || arg1 == "--h")
        {
            commands::displayHelpData();
            return 0;
        }
        if (arg1 == "--generate" || arg1 == "--gen")
        {
            generate::generateConfig();
            return 0;
        }
        if (arg1 == "--version" || arg1 == "--v")
        {
            commands::displayVersionData();
            return 0;
        }
        if (arg1 == "--credits")
        {
            commands::displayCreditsData();
            return 0;
        }

        const fs::path jsonPath = "Zippy.json";
        const std::optional<Settings> hasSettings = loadSettings(jsonPath);
        Settings settings = hasSettings.value_or(defaultSettings());

        const bool configCommand = arg1 == "--config" || arg1 == "--log" || arg1 == "--clear";
        if (configCommand && hasSettings.has_value())
        {
            logger.success("Loaded settings from Zippy.json");
        }
        else if (!hasSettings.has_value())
        {
            logger.warn("No Zippy.json found; using defaults");
        }

        const std::uint64_t delayUs = settings.delay.value_or(defaultDelayUs);

        if (settings.saveLog)
        {
            try
            {
                logger.enableFileLogging(settings.logPath);
            }
            catch (const std::exception &ex)
            {
                logger.warn("Could not open log file " + settings.logPath + ": " + ex.what());
            }
        }

        if (arg1 == "--config")
        {
            printSettingsSummary(settings, hasSettings.has_value());
            return 0;
        }
        if (arg1 == "--log")
        {
            if (settings.saveLog)
            {
                try
                {
                    outWriteAll(readFile(settings.logPath));
                }
                catch (...)
                {
                    logger.warn("Log file not found: " + settings.logPath);
                }
            }
            else
            {
                logger.warn("Logging is disabled (save_log=false)");
            }
            return 0;
        }
        if (arg1 == "--clear")
        {
            if (settings.saveLog)
            {
                try
                {
                    clearFile(settings.logPath);
                    logger.info("Log cleared: " + settings.logPath);
                }
                catch (...)
                {
                    logger.warn("Log file not found: " + settings.logPath);
                }
            }
            else
            {
                logger.warn("Logging is disabled (save_log=false)");
            }
            return 0;
        }

        const fs::path cwd = fs::current_path();
        const fs::path targetPath = fs::absolute(cwd / arg1);

        if (!fs::exists(targetPath))
        {
            throw std::runtime_error("path not found: " + targetPath.string());
        }

        const bool isDir = fs::is_directory(targetPath);
        const fs::path watchDir = isDir ? targetPath : targetPath.parent_path();
        const std::optional<fs::path> watchFile = isDir ? std::nullopt : std::optional<fs::path>(targetPath);

        if (settings.cmd.empty())
        {
            throw std::runtime_error("Set \"cmd\" in Zippy.json before starting watch mode");
        }

        logger.beginWatch(arg1);
        if (settings.saveLog)
        {
            logger.info("Logging to: " + settings.logPath);
        }
        return monitorScript(logger, delayUs, watchDir, watchFile, settings);
    }
    catch (const std::exception &ex)
    {
        logger.err(ex.what());
        return 1;
    }
}
