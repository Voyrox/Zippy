#include "logger.hpp"

#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <ctime>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace
{

    constexpr const char *reset = "\x1b[0m";
    constexpr const char *dim = "\x1b[2m";
    constexpr const char *red = "\x1b[31m";
    constexpr const char *yellow = "\x1b[33m";
    constexpr const char *green = "\x1b[32m";
    constexpr const char *cyan = "\x1b[36m";

    bool supportsColor()
    {
        const char *term = std::getenv("TERM");
        return ::isatty(STDERR_FILENO) && (!term || std::string_view(term) != "dumb") && std::getenv("NO_COLOR") == nullptr;
    }

    bool supportsDashboard()
    {
        const char *term = std::getenv("TERM");
        struct stat out{}, err{};
        return term && *term && ::isatty(STDOUT_FILENO) &&
               ::fstat(STDOUT_FILENO, &out) == 0 && ::fstat(STDERR_FILENO, &err) == 0 &&
               out.st_rdev == err.st_rdev;
    }

}

Logger::Logger(std::string name)
    : name_(std::move(name)), useColor_(supportsColor())
{
}

Logger::~Logger()
{
    clearWatchStatus();
    deinit();
}

void Logger::enableFileLogging(const std::filesystem::path &path)
{
    deinit();
    file_.open(path, std::ios::out | std::ios::app | std::ios::binary);
    if (!file_.is_open())
    {
        throw std::runtime_error("failed to open log file");
    }
    logPath_ = path;
}

void Logger::deinit()
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (file_.is_open())
    {
        file_.flush();
        file_.close();
    }
    logPath_.clear();
}

void Logger::setColor(bool enabled)
{
    useColor_ = enabled;
}

void Logger::beginWatch(const std::string &target)
{
    watchMode_ = true;
    watchDashboard_ = useColor_ && supportsDashboard();
    if (watchDashboard_)
    {
        std::cerr << cyan << "Zippy" << reset << "  /  " << target << '\n';
    }
    else
    {
        std::cerr << "Zippy  Watching " << target << "\n       Ctrl+C to stop\n\n";
    }
    writeRaw(formatTimestamp() + " [INFO] " + name_ + " Watching " + target + '\n');
}

bool Logger::hasWatchDashboard() const
{
    return watchDashboard_;
}

void Logger::setWatchStatus(std::string message)
{
    if (watchDashboard_)
    {
        clearWatchStatus();
        watchStatus_ = std::move(message);
        drawWatchStatus();
    }
}

void Logger::watchRun(unsigned int number, const std::string &command)
{
    if (watchDashboard_ && command != lastWatchCommand_)
    {
        clearWatchStatus();
        std::cerr << dim << "  $ " << command << reset << "\n\n";
        lastWatchCommand_ = command;
    }
    log(Level::info, "Run #" + std::to_string(number) + ": " + command, !watchDashboard_);
}

void Logger::clearWatchStatus()
{
    if (statusVisible_)
    {
        std::cerr << "\r\x1b[2K";
        statusVisible_ = false;
    }
}

void Logger::drawWatchStatus()
{
    if (!watchDashboard_ || !atLineStart_ || watchStatus_.empty())
    {
        return;
    }

    constexpr std::string_view hint = "  |  Ctrl+C to stop";
    struct winsize size{};
    if (::ioctl(STDERR_FILENO, TIOCGWINSZ, &size) == 0 && size.ws_col > watchStatus_.size() + hint.size())
    {
        std::cerr << cyan << watchStatus_ << reset << dim << hint << reset;
        statusVisible_ = true;
    }
}

void Logger::info(const std::string &message)
{
    log(Level::info, message);
}

void Logger::warn(const std::string &message)
{
    log(Level::warn, message);
}

void Logger::err(const std::string &message)
{
    log(Level::err, message);
}

void Logger::success(const std::string &message)
{
    log(Level::success, message);
}

void Logger::debug(const std::string &message)
{
    log(Level::debug, message);
}

void Logger::writeChildOutput(int fd, std::string_view data)
{
    if (data.empty())
    {
        return;
    }
    clearWatchStatus();
    auto remaining = data;
    while (!remaining.empty())
    {
        const ssize_t count = ::write(fd, remaining.data(), remaining.size());
        if (count < 0 && errno == EINTR)
        {
            continue;
        }
        if (count <= 0)
        {
            break;
        }
        remaining.remove_prefix(static_cast<std::size_t>(count));
    }
    // A chunk may end halfway through a line. Leave the cursor there until
    // there is a complete line to put the status row beneath.
    atLineStart_ = data.back() == '\n';
    drawWatchStatus();
    writeRaw(data);
}

void Logger::writeRaw(std::string_view data)
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (!file_.is_open())
    {
        return;
    }
    file_.write(data.data(), static_cast<std::streamsize>(data.size()));
    file_.flush();
}

void Logger::log(Level level, const std::string &message, bool showInTerminal)
{
    const std::string ts = formatTimestamp();
    const char *tag = levelTag(level);
    const char *tagColor = levelColor(level);

    std::ostringstream plain;
    plain << ts << " [" << tag << "] " << name_ << ' ' << message << '\n';

    if (!showInTerminal)
    {
        writeRaw(plain.str());
        return;
    }

    clearWatchStatus();
    if (watchDashboard_ && !atLineStart_)
    {
        std::cerr << '\n';
        atLineStart_ = true;
    }

    if (watchMode_)
    {
        const std::string time = ts.substr(11, 8);
        if (useColor_)
        {
            std::cerr << dim << time << reset << "  " << tagColor << message << reset << '\n';
        }
        else
        {
            std::cerr << time << "  " << message << '\n';
        }
    }
    else if (useColor_)
    {
        std::cerr << dim << ts << reset << ' ' << tagColor << '[' << tag << ']' << reset << ' ' << cyan << name_ << reset << ' '
                  << message << '\n';
    }
    else
    {
        std::cerr << plain.str();
    }
    std::cerr.flush();
    drawWatchStatus();

    writeRaw(plain.str());
}

const char *Logger::levelTag(Level level)
{
    switch (level)
    {
    case Level::info:
        return "INFO";
    case Level::warn:
        return "WARN";
    case Level::err:
        return "ERROR";
    case Level::success:
        return "SUCCESS";
    case Level::debug:
        return "DEBUG";
    }
    return "INFO";
}

const char *Logger::levelColor(Level level)
{
    switch (level)
    {
    case Level::info:
        return cyan;
    case Level::warn:
        return yellow;
    case Level::err:
        return red;
    case Level::success:
        return green;
    case Level::debug:
        return dim;
    }
    return cyan;
}

std::string Logger::formatTimestamp()
{
    const auto now = std::chrono::system_clock::now();
    const auto millis = std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()) % 1000;
    const std::time_t current = std::chrono::system_clock::to_time_t(now);

    std::tm parts{};
    if (localtime_r(&current, &parts) == nullptr)
    {
        std::ostringstream fallback;
        fallback << current << '.' << std::setw(3) << std::setfill('0') << millis.count();
        return fallback.str();
    }

    std::ostringstream stream;
    stream << std::put_time(&parts, "%Y-%m-%d %H:%M:%S") << '.' << std::setw(3) << std::setfill('0') << millis.count();
    return stream.str();
}
