#pragma once
#include <format>
#include <iostream>
#include <mutex>
#include <string>
#include <windows.h>

// Undefine Windows macro that conflicts with enum
#undef ERROR

enum class LogLevel {
  TRACE,
  DEBUG,
  INFO,
  WARN,
  ERROR
};

class Logger {
  std::mutex logMutex;
  LogLevel currentLevel = LogLevel::INFO;

  const char* levelToString(LogLevel level) {
    switch (level) {
      case LogLevel::TRACE:   return "TRACE";
      case LogLevel::DEBUG:   return "DEBUG";
      case LogLevel::INFO:    return "INFO";
      case LogLevel::WARN:    return "WARN";
      case LogLevel::ERROR:   return "ERROR";
      default:                return "UNKNOWN";
    }
  }

  std::string wstringToString(const std::wstring& wstr) {
    if (wstr.empty()) return {};
    int size = WideCharToMultiByte(CP_UTF8, 0, wstr.c_str(), -1, nullptr, 0, nullptr, nullptr);
    std::string result(size - 1, 0);
    WideCharToMultiByte(CP_UTF8, 0, wstr.c_str(), -1, &result[0], size, nullptr, nullptr);
    return result;
  }

  void logMessage(LogLevel level, const std::string& message) {
    std::lock_guard lock(logMutex);
    if (level >= currentLevel) {
      std::cout << "[" << levelToString(level) << "] " << message << std::endl;
    }
  }

public:
  void setLevel(LogLevel level) {
    std::lock_guard lock(logMutex);
    currentLevel = level;
  }

  template<typename... Args>
  void trace(std::format_string<Args...> fmt, Args&&... args) {
    logMessage(LogLevel::TRACE, std::format(fmt, std::forward<Args>(args)...));
  }

  template<typename... Args>
  void debug(std::format_string<Args...> fmt, Args&&... args) {
    logMessage(LogLevel::DEBUG, std::format(fmt, std::forward<Args>(args)...));
  }

  template<typename... Args>
  void info(std::format_string<Args...> fmt, Args&&... args) {
    logMessage(LogLevel::INFO, std::format(fmt, std::forward<Args>(args)...));
  }

  template<typename... Args>
  void warn(std::format_string<Args...> fmt, Args&&... args) {
    logMessage(LogLevel::WARN, std::format(fmt, std::forward<Args>(args)...));
  }

  template<typename... Args>
  void error(std::format_string<Args...> fmt, Args&&... args) {
    logMessage(LogLevel::ERROR, std::format(fmt, std::forward<Args>(args)...));
  }

  // Overloads for wide strings
  void trace(const std::wstring& message) {
    logMessage(LogLevel::TRACE, wstringToString(message));
  }

  void debug(const std::wstring& message) {
    logMessage(LogLevel::DEBUG, wstringToString(message));
  }

  void info(const std::wstring& message) {
    logMessage(LogLevel::INFO, wstringToString(message));
  }

  void warn(const std::wstring& message) {
    logMessage(LogLevel::WARN, wstringToString(message));
  }

  void error(const std::wstring& message) {
    logMessage(LogLevel::ERROR, wstringToString(message));
  }
};

// Global logger instance
inline Logger logger;
