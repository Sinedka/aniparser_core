#include <iostream>
#include <stdexcept>
#include <utility>

#include "core.hpp"

namespace {
using Json = nlohmann::json;

Json default_settings() {
  return {{"player",
           {{"autoNext", true},
            {"opening", "automatic"},
            {"seekSeconds", 10},
            {"bufferSeconds", 50},
            {"speed", 1.0},
            {"quality", nullptr}}}};
}

Json merge_settings(Json current, const Json &patch) {
  if (!patch.is_object() || patch.size() != 1 || !patch.contains("player") ||
      !patch.at("player").is_object() || patch.at("player").empty())
    throw std::runtime_error("settings must have a nonempty player object");
  for (const auto &[key, value] : patch.at("player").items()) {
    if (key == "autoNext") {
      if (!value.is_boolean())
        throw std::runtime_error("autoNext must be boolean");
    } else if (key == "opening") {
      if (value != "automatic" && value != "manual" && value != "disabled")
        throw std::runtime_error("Invalid opening mode");
    } else if (key == "speed") {
      if (!value.is_number() ||
          (value != 0.5 && value != 0.75 && value != 1.0 && value != 1.25 &&
           value != 1.5 && value != 2.0))
        throw std::runtime_error("Invalid playback speed");
    } else if (key == "quality") {
      if (!value.is_null() &&
          (!value.is_string() || value.get_ref<const std::string &>().empty() ||
           value.get_ref<const std::string &>().size() > 64))
        throw std::runtime_error("Invalid preferred quality");
    } else if (key == "seekSeconds" || key == "bufferSeconds") {
      if (!value.is_number_integer() ||
          (value.is_number_unsigned() && value.get<std::uint64_t>() > 120))
        throw std::runtime_error("Expected an in-range integer for " + key);
      const auto seconds = value.get<std::int64_t>();
      const bool valid =
          key == "seekSeconds"
              ? seconds == 5 || seconds == 10 || seconds == 15 || seconds == 30
              : seconds >= 50 && seconds <= 120 && seconds % 10 == 0;
      if (!valid) throw std::runtime_error("Invalid " + key);
    } else {
      throw std::runtime_error("Unknown player setting: " + key);
    }
    current["player"][key] = value;
  }
  return current;
}
} // namespace

void Core::load_app_settings() {
  settings_load_error_.reset();
  settings_stored_ = false;
  app_settings_ = default_settings();
  const auto stored = save_manager_.loadAppSettings();
  if (!stored) {
    settings_load_error_ = stored.error();
  } else if (*stored) {
    try {
      app_settings_ = merge_settings(app_settings_, **stored);
      if (!save_manager_.storage().migrated("settings")) {
        auto result = save_manager_.saveAppSettings(**stored);
        if (!result) settings_load_error_ = result.error();
      }
      settings_stored_ = true;
    } catch (const std::exception &error) {
      settings_load_error_ = yani::ApiError{.message = error.what()};
    }
  }
  if (settings_load_error_)
    std::cerr << "[core] settings are read-only: "
              << settings_load_error_->message << '\n';
}

Core::AppSettingsSnapshot Core::app_settings_snapshot_locked() const {
  return {app_settings_, settings_stored_, settings_revision_};
}

Core::AppSettingsSnapshot Core::getAppSettings() const {
  std::lock_guard lock(mutex_);
  return app_settings_snapshot_locked();
}

yani::Result<Core::AppSettingsSnapshot>
Core::updateAppSettings(const Json &patch, bool ifUnset) {
  std::unique_lock save_lock(settings_save_mutex_);
  if (settings_load_error_) return std::unexpected(*settings_load_error_);

  Json next;
  {
    std::lock_guard lock(mutex_);
    try {
      next = merge_settings(app_settings_, patch);
    } catch (const std::exception &error) {
      return std::unexpected(yani::ApiError{.message = error.what()});
    }
    if (settings_stored_ && (ifUnset || next == app_settings_))
      return app_settings_snapshot_locked();
  }

  auto saved = save_manager_.saveAppSettings(next);
  if (!saved && !(saved.error().data.is_object() &&
                  saved.error().data.value("committed", false)))
    return std::unexpected(saved.error());

  AppSettingsSnapshot snapshot;
  {
    std::lock_guard lock(mutex_);
    app_settings_.swap(next);
    settings_stored_ = true;
    ++settings_revision_;
    snapshot = app_settings_snapshot_locked();
    try {
      for (const auto &[id, callback] : settings_callbacks_)
        notifications_.push_back(
            [callback, snapshot] { callback(snapshot, true); });
    } catch (...) {
      std::cerr << "[core] saved settings; notification preparation failed\n";
    }
    save_lock.unlock();
  }
  drain_notifications();
  if (!saved) return std::unexpected(saved.error());
  return snapshot;
}

std::uint64_t Core::subscribeAppSettings(AppSettingsCallback callback) {
  std::uint64_t id;
  {
    std::lock_guard lock(mutex_);
    id = ++next_settings_id_;
    settings_callbacks_.emplace(id, callback);
    try {
      notifications_.push_back([callback = std::move(callback),
                                snapshot = app_settings_snapshot_locked()] {
        callback(snapshot, false);
      });
    } catch (...) {
      settings_callbacks_.erase(id);
      throw;
    }
  }
  drain_notifications();
  return id;
}

void Core::unsubscribeAppSettings(std::uint64_t id) {
  std::lock_guard lock(mutex_);
  settings_callbacks_.erase(id);
}
