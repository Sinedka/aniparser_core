#pragma once
#include <nlohmann/json.hpp>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <stdexcept>
struct AccountError : std::runtime_error {
  int status;
  AccountError(int s, const char* message)
    : std::runtime_error(message)
    , status(s) {}
};
class AccountManager {
  using J = nlohmann::json;
  std::atomic_bool cancelled{false};
  std::string key;
  J session;
  J pending;
  std::chrono::steady_clock::time_point deadline{};
  void storeLogin(const J &auth);
  J post(std::string path, const J &data, bool authenticated = false);

  public:
  explicit AccountManager(const std::filesystem::path &);
  void requestStop() { cancelled.store(true); }
  std::string profile() const;
  std::string email() const;
  void login(const J &input, bool signup);
  J providers();
  J animeLists(const J &input);
  J friends(const J &input);
  J beginOAuth(const std::string &provider, bool deleting = false);
  void finishOAuth(const J &);
  J updateProfile(const J &);
  bool deleteAccount(const J &input);
  bool logout();
  void mail(std::string email, bool verify);
  J exchange(const J &batch);
};
