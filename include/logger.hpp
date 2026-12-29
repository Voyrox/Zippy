#pragma once

#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <string_view>

enum class Level
{
  info,
  warn,
  err,
  success,
  debug,
};

class Logger
{
public:
  explicit Logger(std::string name = "zippy");
  ~Logger();

  Logger(const Logger &) = delete;
  Logger &operator=(const Logger &) = delete;

  void enableFileLogging(const std::filesystem::path &path);
  void deinit();
  void setColor(bool enabled);
  void beginWatch(const std::string &target);
  bool hasWatchDashboard() const;
  void setWatchStatus(std::string message);
  void watchRun(unsigned int number, const std::string &command);

  void info(const std::string &message);
  void warn(const std::string &message);
  void err(const std::string &message);
  void success(const std::string &message);
  void debug(const std::string &message);
  void writeChildOutput(int fd, std::string_view data);

private:
  void log(Level level, const std::string &message, bool showInTerminal = true);
  void writeRaw(std::string_view data);
  void clearWatchStatus();
  void drawWatchStatus();
  static const char *levelTag(Level level);
  static const char *levelColor(Level level);
  static std::string formatTimestamp();

  std::string name_;
  bool useColor_;
  bool watchMode_ = false;
  bool watchDashboard_ = false;
  bool statusVisible_ = false;
  bool atLineStart_ = true;
  std::string watchStatus_;
  std::string lastWatchCommand_;
  std::ofstream file_;
  std::filesystem::path logPath_;
  std::mutex mutex_;
};
