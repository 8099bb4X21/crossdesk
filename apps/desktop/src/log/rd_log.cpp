#include "rd_log.h"
#include "build_identity.h"
#include "filesystem_utf8.h"

#if __has_include("build_identity_generated.h")
#include "build_identity_generated.h"
#else
#define CROSSDESK_BUILD_REVISION "unknown"
#define CROSSDESK_BUILD_STATE "unknown"
#define MINIRTC_BUILD_REVISION "unknown"
#define MINIRTC_BUILD_STATE "unknown"
#endif

#include <filesystem>
#include <mutex>
#include <vector>

#include "spdlog/sinks/dist_sink.h"
#include "spdlog/sinks/rotating_file_sink.h"
#if defined(_WIN32)
#include "spdlog/sinks/msvc_sink.h"
#elif defined(__OHOS__)
#include <hilog/log.h>
#include "spdlog/sinks/base_sink.h"
#else
#include "spdlog/sinks/stdout_color_sinks.h"
#endif

namespace crossdesk {

namespace {

#if defined(__OHOS__)
class HarmonyLogSink final : public spdlog::sinks::base_sink<std::mutex> {
  void sink_it_(const spdlog::details::log_msg& message) override {
    spdlog::memory_buf_t formatted;
    formatter_->format(message, formatted);
    const std::string text(formatted.data(), formatted.size());
    const auto level = message.level >= spdlog::level::err ? LOG_ERROR :
        message.level >= spdlog::level::warn ? LOG_WARN : LOG_INFO;
    OH_LOG_Print(LOG_APP, level, 0, "CrossDeskDesktop", "%{public}s", text.c_str());
  }
  void flush_() override {}
};
#endif

std::filesystem::path g_log_dir = "logs";
std::string g_logger_name = LOGGER_NAME;
std::once_flag g_logger_once_flag;
std::mutex g_logger_mutex;
std::shared_ptr<spdlog::logger> g_logger;
std::shared_ptr<spdlog::sinks::dist_sink_mt> g_output;
spdlog::level::level_enum g_level = spdlog::level::info;

std::filesystem::path NormalizeLogDirectory(const std::filesystem::path& log_dir) {
  const std::filesystem::path path = log_dir.empty() ? "logs" : log_dir;
  std::error_code ec;
  const auto absolute = std::filesystem::absolute(path, ec);
  return (ec ? path : absolute).lexically_normal();
}

}  // namespace

const BuildIdentity& GetBuildIdentity() {
  static constexpr BuildIdentity identity{CROSSDESK_BUILD_REVISION,
                                           CROSSDESK_BUILD_STATE,
                                           MINIRTC_BUILD_REVISION,
                                           MINIRTC_BUILD_STATE};
  return identity;
}

void InitLogger(const std::filesystem::path& log_dir, const std::string& logger_name) {
  const auto directory = NormalizeLogDirectory(log_dir);
  std::lock_guard<std::mutex> lock(g_logger_mutex);
  if (g_logger) {
    if (directory != g_log_dir || logger_name != g_logger_name) {
      g_logger->warn(
          "InitLogger called after logger initialized. Keeping existing "
          "logger");
      SPDLOG_LOGGER_DEBUG(g_logger, "Keeping logger {} in {}", g_logger_name,
                          PathToUtf8(g_log_dir));
    }
    return;
  }

  g_log_dir = directory;
  g_logger_name = logger_name;
}

std::vector<spdlog::sink_ptr> BuildSinks() {
  std::vector<spdlog::sink_ptr> sinks;
#if defined(_WIN32)
  // A paused console can hold spdlog's shared console lock indefinitely.
  // GUI and connection callbacks log synchronously on their own threads.
  sinks.push_back(std::make_shared<spdlog::sinks::msvc_sink_mt>());
#elif defined(__OHOS__)
  sinks.push_back(std::make_shared<HarmonyLogSink>());
#else
  sinks.push_back(std::make_shared<spdlog::sinks::stdout_color_sink_mt>());
#endif
  // Reuse the same rotation set across restarts.
  const auto filename = PathToUtf8(g_log_dir / (g_logger_name + ".log"));
  try {
    sinks.push_back(std::make_shared<spdlog::sinks::rotating_file_sink_mt>(
        filename, 5 * 1024 * 1024, 3));
  } catch (const spdlog::spdlog_ex& error) {
#ifdef __APPLE__
    // Finder launches can fail to access both the profile and ~/Library/Logs.
    // Keep startup diagnostics available without requiring a writable file.
    (void)error;
#else
    throw;
#endif
  }
  return sinks;
}

std::shared_ptr<spdlog::logger> get_logger() {
  std::call_once(g_logger_once_flag, []() {
    std::lock_guard<std::mutex> lock(g_logger_mutex);
    g_log_dir = NormalizeLogDirectory(g_log_dir);

    std::error_code ec;
    std::filesystem::create_directories(g_log_dir, ec);

    // A dist sink lets the settings switch close and reopen file sinks so the
    // existing logs can be removed while the process keeps running.
    auto output = std::make_shared<spdlog::sinks::dist_sink_mt>();
    output->set_sinks(BuildSinks());
    auto logger = std::make_shared<spdlog::logger>(g_logger_name, output);
    logger->set_level(g_level);
    logger->flush_on(spdlog::level::info);
    spdlog::register_logger(logger);
    logger->info("Logger initialized");
    const auto& identity = GetBuildIdentity();
    logger->info("Build identity: CrossDesk={} ({}) MiniRTC={} ({})",
                 identity.crossdesk_revision, identity.crossdesk_state,
                 identity.minirtc_revision, identity.minirtc_state);
    g_output = std::move(output);
    g_logger = std::move(logger);
  });

  return g_logger;
}

void SetDebugLogEnabled(bool enabled) {
  std::lock_guard<std::mutex> lock(g_logger_mutex);
  g_level = enabled ? spdlog::level::debug : spdlog::level::info;
  if (g_logger) g_logger->set_level(g_level);
}

bool IsDebugLogEnabled() {
  std::lock_guard<std::mutex> lock(g_logger_mutex);
  return g_level <= spdlog::level::debug;
}

void ClearLogFiles() {
  std::lock_guard<std::mutex> lock(g_logger_mutex);
  if (g_output) {
    // Releasing the sinks closes our log file so it can be removed.
    g_output->set_sinks({});
  }
  std::error_code ec;
  const auto directory = NormalizeLogDirectory(g_log_dir);
  if (std::filesystem::exists(directory, ec)) {
    for (auto it = std::filesystem::recursive_directory_iterator(
             directory, std::filesystem::directory_options::skip_permission_denied, ec);
         !ec && it != std::filesystem::recursive_directory_iterator(); it.increment(ec)) {
      if (!it->is_regular_file(ec)) continue;
      if (it->path().extension() != ".log") continue;
      std::error_code remove_ec;
      std::filesystem::remove(it->path(), remove_ec);
    }
  }
  if (g_output) {
    // Keep the same logger alive and reopen fresh files.
    g_output->set_sinks(BuildSinks());
  }
}
}  // namespace crossdesk
