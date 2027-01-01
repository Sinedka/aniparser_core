#include "account_manager.hpp"

#include <cpr/cpr.h>

#include <cstdlib>
using J = nlohmann::json;
namespace {
const std::string users = "/api/collections/users/";
[[noreturn]] void locked() {
  throw AccountError(503, "Secure storage unavailable");
}
} // namespace
#ifdef __ANDROID__
std::string androidSession(const std::string*);
static std::string vault(const std::string &, const std::string* value) {
  return androidSession(value);
}
constexpr auto platform = "Android";
#elif defined(__linux__)
#include <libsecret/secret.h>
constexpr auto platform = "Linux";
static std::string vault(const std::string &key, const std::string* value) {
  static const SecretSchema schema = {
      "org.aniparser.Session",
      SECRET_SCHEMA_NONE,
      {{"path", SECRET_SCHEMA_ATTRIBUTE_STRING},
       {nullptr, SECRET_SCHEMA_ATTRIBUTE_STRING}}};
  GError* error = nullptr;
  std::string result;
  if (!value) {
    auto secret = secret_password_lookup_sync(&schema, nullptr, &error, "path",
                                              key.c_str(), nullptr);
    if (secret) {
      result = secret;
      secret_password_free(secret);
    }
  } else if (value->empty())
    secret_password_clear_sync(&schema, nullptr, &error, "path", key.c_str(),
                               nullptr);
  else if (!secret_password_store_sync(&schema, SECRET_COLLECTION_DEFAULT,
                                       "AniParser", value->c_str(), nullptr,
                                       &error, "path", key.c_str(), nullptr) &&
           !error)
    locked();
  if (error) {
    g_error_free(error);
    locked();
  }
  return result;
}
#elif defined(_WIN32)
#include <wincred.h>
#include <windows.h>
constexpr auto platform = "Windows";
static std::string vault(const std::string &key, const std::string* value) {
  std::string name = "AniParser:" + key;
  if (!value) {
    PCREDENTIALA c = nullptr;
    if (!CredReadA(name.c_str(), CRED_TYPE_GENERIC, 0, &c)) {
      if (GetLastError() == ERROR_NOT_FOUND) return {};
      locked();
    }
    std::string result(reinterpret_cast<char*>(c->CredentialBlob),
                       c->CredentialBlobSize);
    CredFree(c);
    return result;
  }
  if (value->empty()) {
    if (!CredDeleteA(name.c_str(), CRED_TYPE_GENERIC, 0) &&
        GetLastError() != ERROR_NOT_FOUND)
      locked();
  } else {
    CREDENTIALA c{};
    c.Type = CRED_TYPE_GENERIC;
    c.TargetName = name.data();
    c.Persist = CRED_PERSIST_LOCAL_MACHINE;
    c.CredentialBlobSize = DWORD(value->size());
    c.CredentialBlob = (LPBYTE)value->data();
    if (!CredWriteA(&c, 0)) locked();
  }
  return {};
}
#else
constexpr auto platform = "AniParser";
static std::string vault(const std::string &, const std::string*) { locked(); }
#endif
AccountManager::AccountManager(const std::filesystem::path &path)
  : key(path.string()) {
  try {
    auto raw = vault(key, nullptr);
    if (!raw.empty()) {
      auto j = J::parse(raw);
      for (auto field : {"id", "email", "token", "session"})
        if (!j.at(field).is_string()) return;
      session = std::move(j);
    }
  } catch (...) {}
}
std::string AccountManager::profile() const {
  return session.is_null() ? "guest" : session.at("id").get<std::string>();
}
std::string AccountManager::email() const {
  return session.is_null() ? "" : session.at("email").get<std::string>();
}
J AccountManager::post(std::string path, const J &data, bool authenticated) {
  if (cancelled.load()) throw AccountError(0, "Service stopping");
  std::string base = "https://sync.aniparser.site";
#ifdef ANIPARSER_SYNC_TEST
  if (auto url = std::getenv("ANIPARSER_SYNC_TEST_URL")) base = url;
#endif
  cpr::Header headers{{"Content-Type", "application/json"},
                      {"X-Device", platform}};
  if (authenticated) {
    headers["Authorization"] = session.at("token").get<std::string>();
    headers["X-Session"] = session.at("session").get<std::string>();
  }
  auto r = cpr::Post(cpr::Url{base + path}, headers, cpr::Body{data.dump()},
                     cpr::Redirect{false}, cpr::Timeout{12000},
                     cpr::ConnectTimeout{4000},
                     cpr::ProgressCallback{[this](auto, auto, auto, auto, auto) {
                       return !cancelled.load();
                     }});
  if (r.status_code < 200 || r.status_code >= 300)
    throw AccountError(int(r.status_code), "Account request failed");
  if (r.text.empty()) return J::object();
  return J::parse(r.text);
}
void AccountManager::login(const J &input, bool signup) {
  if (!session.is_null()) throw AccountError(409, "Sign out first");
  auto email = input.at("email").get<std::string>(),
       password = input.at("password").get<std::string>();
  if (email.empty() || email.size() > 254 || password.size() < 8 ||
      password.size() > 72)
    throw AccountError(400, "Invalid credentials");
  if (signup)
    post(users + "records", {{"email", email},
                             {"password", password},
                             {"passwordConfirm", password}});
  auto auth = post(users + "auth-with-password",
                   {{"identity", email}, {"password", password}});
  storeLogin(auth);
}
void AccountManager::storeLogin(const J &auth) {
  pending = nullptr;
  J next = {{"id", auth.at("record").at("id")},
            {"email", auth.at("record").at("email")},
            {"token", auth.at("token")},
            {"session", auth.at("meta").at("session")}};
  auto data = next.dump();
  try {
    vault(key, &data);
  } catch (...) {
    session = next;
    try {
      exchange({{"revoke", "self"}});
    } catch (...) {}
    session = nullptr;
    locked();
  }
  session = std::move(next);
}
J AccountManager::animeLists(const J &input) {
  return post("/api/ani/lists", input.at("selection"), !session.is_null());
}
J AccountManager::friends(const J &input) {
  if (session.is_null()) throw AccountError(401, "Sign in first");
  J body = J::object();
  for (auto k : {"action", "seq", "relation", "suggestion", "code", "anime_id",
                 "title", "push_token", "profile_id", "section", "visibility",
                 "online", "liked", "before"})
    if (input.contains(k)) body[k] = input.at(k);
  return post("/api/ani/friends", body, true);
}
J AccountManager::providers() {
  auto result = post("/api/ani/providers", J::object());
  return {{"providers", result.at("providers")}, {"smtp", result.at("smtp")}};
}
J AccountManager::beginOAuth(const std::string &provider, bool deleting) {
  if (deleting == session.is_null())
    throw AccountError(409, "Unexpected account state");
  if (provider != "google" && provider != "github")
    throw AccountError(400, "Invalid provider");
  pending = post("/api/ani/providers", {{"provider", provider}});
  if (deleting) pending["deleteFor"] = profile();
  auto url = pending.at("url").get<std::string>();
  if (!url.starts_with(provider == "google" ? "https://accounts.google.com/"
                                            : "https://github.com/"))
    throw AccountError(400, "Invalid authorization URL");
  deadline = std::chrono::steady_clock::now() + std::chrono::minutes(5);
  return {{"url", url}};
}
void AccountManager::finishOAuth(const J &input) {
  if (!session.is_null() || pending.is_null() || pending.contains("deleteFor") ||
      std::chrono::steady_clock::now() > deadline ||
      input.at("state") != pending.at("state"))
    throw AccountError(400, "Invalid authorization state");
  auto code = input.at("code").get<std::string>();
  if (code.empty() || code.size() > 4096)
    throw AccountError(400, "Invalid authorization code");
  auto body = std::exchange(pending, J(nullptr));
  body.erase("url");
  body.erase("state");
  body["code"] = code;
  storeLogin(post(users + "auth-with-oauth2", body));
}
J AccountManager::updateProfile(const J &input) {
  if (session.is_null()) throw AccountError(401, "Sign in first");
  J body = {{"username", input.at("username")},
            {"display_name", input.at("display_name")},
            {"avatar", input.at("avatar")},
            {"revision", input.at("revision")}};
  if (input.contains("bio")) body["bio"] = input.at("bio");
  return post("/api/ani/profile", body, true);
}
bool AccountManager::deleteAccount(const J &input) {
  if (session.is_null()) throw AccountError(401, "Sign in first");
  if (input.value("email", "") != email() || !input.value("confirm", false))
    throw AccountError(400, "Confirmation required");
  J body = {{"email", email()}};
  if (input.contains("code")) {
    if (pending.is_null() || pending.value("deleteFor", "") != profile() ||
        std::chrono::steady_clock::now() > deadline ||
        input.at("state") != pending.at("state"))
      throw AccountError(400, "Invalid deletion state");
    auto code = input.at("code").get<std::string>();
    if (code.empty() || code.size() > 4096)
      throw AccountError(400, "Invalid authorization code");
    body["code"] = code;
    body["provider"] = pending.at("provider");
    body["codeVerifier"] = pending.at("codeVerifier");
    pending = nullptr;
  } else {
    auto password = input.value("password", "");
    if (password.size() < 8 || password.size() > 72)
      throw AccountError(400, "Invalid password");
    body["password"] = password;
  }
  auto reply = post("/api/ani/delete-account", body, true);
  if (!reply.value("deleted", false)) throw AccountError(502, "Deletion not confirmed");
  pending = nullptr;
  session = nullptr;
  std::string empty;
  try {
    vault(key, &empty);
    return true;
  } catch (...) {
    // Server deletion is irreversible. Still return the UI to the guest.
    return false;
  }
}
bool AccountManager::logout() {
  pending = nullptr;
  std::string empty;
  vault(key, &empty);
  bool revoked = false;
  try {
    exchange({{"revoke", "self"}});
    revoked = true;
  } catch (...) {
    // Forget the credential even when the network cannot confirm revocation.
  }
  session = nullptr;
  return revoked;
}
void AccountManager::mail(std::string email, bool verify) {
  if (!post("/api/ani/mail", J::object()).value("enabled", false))
    throw AccountError(501, "Mail disabled");
  post(users + (verify ? "request-verification" : "request-password-reset"),
       {{"email", email}});
}
J AccountManager::exchange(const J &batch) {
  return post("/api/ani/v2", batch, true);
}
