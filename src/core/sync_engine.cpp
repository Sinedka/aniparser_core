#include "sync_engine.hpp"

#include "core.hpp"
using J = nlohmann::json;

SyncEngine::SyncEngine(Core &c)
  : core(c)
  , db(c.save_manager_.storage())
  , account(c.save_manager_.dataDirectory()) {
  if (account.profile() != "guest") {
    switchProfile(false);
    pending = true;
  }
  publish(pending ? "pending" : "local");
  worker = std::thread([this] { run(); });
}
SyncEngine::~SyncEngine() {
  requestStop();
  worker.join();
}
void SyncEngine::requestStop() {
  account.requestStop();
  {
    std::lock_guard lock(wakeMutex);
    stopping = true;
  }
  wake.notify_one();
}
void SyncEngine::flush() {
  {
    std::lock_guard lock(wakeMutex);
    pending = true;
  }
  wake.notify_one();
}
void SyncEngine::run() {
  std::unique_lock lock(wakeMutex);
  while (!stopping) {
    wake.wait_for(lock, std::chrono::seconds(delay.load()),
                  [this] { return stopping || pending; });
    if (stopping) break;
    pending = false;
    lock.unlock();
    try {
      command({{"method", "syncNow"}});
    } catch (...) {}
    lock.lock();
  }
}
void SyncEngine::publish(std::string status) {
  state["status"] = status;
  state["email"] = account.email();
  state["signed_in"] = account.profile() != "guest";
  state["last_sync"] = account.profile() == "guest" ? 0 : db.lastSync();
  std::lock_guard lock(core.mutex_);
  state["library_revision"] = remoteRevision;
  core.sync_state_ = state;
  for (auto &[id, cb] : core.sync_callbacks_)
    core.notifications_.push_back([cb, s = state] { cb(s, true); });
}
void Core::reload_profile() {
  auto result = save_manager_.loadState();
  if (!result) throw std::runtime_error("Cannot load profile");
  auto &s = *result;
  {
    std::lock_guard lock(mutex_);
    history_.load(s.history, kHistoryLimit);
    favorites_.load(s.favorites, kHistoryLimit);
    ++history_revision_;
    ++favorites_revision_;
    for (size_t i = 0; i < 4; i++) {
      anime_states_[i].load(s.anime_states[i], kHistoryLimit);
      ++anime_status_revisions_[i];
    }
    anime_save_data_.clear();
    for (auto &p : s.save_data) anime_save_data_.emplace(p.anime_id, p);
    load_app_settings();
    ++settings_revision_;
    for (auto &[id, cb] : settings_callbacks_)
      notifications_.push_back(
          [cb, snap = app_settings_snapshot_locked()] { cb(snap, true); });
  }
  notify_history_subscribers("sync");
  notify_favorites_subscribers("sync");
  for (size_t i = 0; i < 4; i++)
    notify_anime_status_subscribers(static_cast<AnimeStatus>(i), "sync");
}
void SyncEngine::switchProfile(bool merge) {
  std::scoped_lock lock(core.collection_save_mutex_, core.settings_save_mutex_,
                        core.episode_alert_mutex_);
  db.select(account.profile(), merge);
  core.reload_profile();
  ++remoteRevision;
  state = J::object();
  state["profile"] = db.profile();
}
void SyncEngine::exchange(std::string revoke) {
  bool alerts = true;
  for (int i = 0; i < 32; ++i) {
    auto body = db.batch(alerts);
    body["revoke"] = std::exchange(revoke, {});
    body["profile_revision"] = body.value("snapshot", false)
                                   ? -1LL
                                   : state.at("profile").value("revision", 0LL);
    auto response = account.exchange(body);
    if (!response.contains("alert_changes"))
      throw AccountError(426, "Update sync server");
    if (response.value("reset", false) && response.at("profile").is_null())
      response["profile"] = J::object();
    if (response.contains("profile") && response.at("profile").is_object()) {
      if (response.at("profile").value("revision", 0LL) == 0)
        response["profile"] = J::object();
      db.cacheProfile(response.at("profile"));
      state["profile"] = response.at("profile");
    }
    {
      std::scoped_lock lock(core.collection_save_mutex_,
                            core.settings_save_mutex_,
                            core.episode_alert_mutex_);
      if (db.accept(body, response)) {
        core.reload_profile();
        ++remoteRevision;
      }
    }
    state["unread_notifications"] = response.value("unread_notifications", 0);
    state["friend_requests"] = response.value("friend_requests", 0);
    for (auto field : {"devices", "verified", "smtp"})
      state[field] = response.at(field);
    alerts = response.contains("alert_changes");
    if (response.at("changes").size() < 128 &&
        (!alerts || response.at("alert_changes").size() < 128) &&
        !db.hasPending(alerts)) {
      delay = 30;
      publish("synced");
      return;
    }
  }
  publish("pending");
  flush();
}
J SyncEngine::command(const J &input) {
  auto method = input.at("method").get<std::string>();
  if (method == "getAccount") {
    std::lock_guard l(core.mutex_);
    return core.sync_state_;
  }
  std::unique_lock lock(operation);
  try {
    if (method == "animeLists") return account.animeLists(input);
    if (method == "friends") {
      auto result = account.friends(input);
      auto unread = result.value("unread_notifications", 0);
      bool changed = state.value("unread_notifications", 0) != unread;
      state["unread_notifications"] = unread;
      if (result.contains("people")) {
        int count = 0;
        for (const auto &person : result.at("people"))
          if (person.at("state") == "incoming") ++count;
        if (state.value("friend_requests", 0) != count) {
          state["friend_requests"] = count;
          changed = true;
        }
      }
      if (changed) publish(state.value("status", "pending"));
      lock.unlock();
      core.drain_notifications();
      return result;
    }
    if (method == "getAuthProviders") return account.providers();
    if (method == "beginOAuth")
      return account.beginOAuth(input.at("provider").get<std::string>(),
                                input.value("for_deletion", false));
    if (method == "updateProfile") {
      auto profile = account.updateProfile(input.at("profile"));
      db.cacheProfile(profile);
      state["profile"] = profile;
      publish(state.value("status", "synced"));
    } else if (method == "requestPasswordReset" ||
               method == "requestVerification") {
      bool verify = method == "requestVerification";
      auto address =
          verify ? account.email() : input.at("email").get<std::string>();
      if (address.empty() || address.size() > 254)
        throw AccountError(400, "Invalid email");
      account.mail(address, verify);
    } else if (method == "deleteAccount") {
      const auto previous = account.profile();
      bool cleaned = account.deleteAccount(input);
      switchProfile(false);
      try {
        db.eraseInactive(previous);
      } catch (...) {
        cleaned = false;
      }
      if (!cleaned) state["cleanup_failed"] = true;
      publish("local");
    } else if (method == "logout") {
      if (account.profile() != "guest") {
        const bool revoked = account.logout();
        switchProfile(false);
        state["revocation_confirmed"] = revoked;
        publish("local");
      }
    } else {
      if (method == "revokeDevice" &&
          (!input.contains("device") || !input["device"].is_string() ||
           input["device"].get<std::string>().size() != 26))
        throw AccountError(400, "Invalid device");
      if (method == "register" || method == "login" ||
          method == "finishOAuth") {
        if (input.contains("merge") && !input.at("merge").is_boolean())
          throw AccountError(400, "Invalid merge flag");
        if (method == "finishOAuth") account.finishOAuth(input);
        else account.login(input, method == "register");
        try {
          switchProfile(input.value("merge", true));
        } catch (...) {
          account.logout();
          switchProfile(false);
          throw;
        }
      }
      if (account.profile() != "guest") {
        publish("syncing");
        try {
          exchange(method == "revokeDevice"
                       ? input.at("device").get<std::string>()
                       : "");
        } catch (const AccountError &e) {
          delay = std::min(900, delay * 2);
          publish(e.status == 401 || e.status == 403 ? "expired"
                  : e.status == 429                  ? "limited"
                                                     : "offline");
          if (method == "revokeDevice") throw;
        } catch (...) {
          delay = std::min(900, delay * 2);
          publish("error");
          if (method == "revokeDevice") throw;
        }
      }
    }
  } catch (...) {
    if (!lock.owns_lock()) throw;
    lock.unlock();
    core.drain_notifications();
    throw;
  }
  auto result = state;
  lock.unlock();
  core.drain_notifications();
  return result;
}
J Core::accountCommand(const J &j) {
  if (!sync_) throw AccountError(503, "Storage unavailable");
  return sync_->command(j);
}
void Core::requestSyncStop() {
  if (sync_) sync_->requestStop();
}
void Core::flushSync() {
  if (sync_) sync_->flush();
}
std::uint64_t Core::subscribeSync(SyncCallback cb) {
  std::uint64_t id;
  {
    std::lock_guard lock(mutex_);
    id = ++next_sync_id_;
    sync_callbacks_.emplace(id, cb);
    notifications_.push_back([cb, s = sync_state_] { cb(s, false); });
  }
  drain_notifications();
  return id;
}
void Core::unsubscribeSync(std::uint64_t id) {
  std::lock_guard lock(mutex_);
  sync_callbacks_.erase(id);
}
