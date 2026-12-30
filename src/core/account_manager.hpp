#pragma once
#include <nlohmann/json.hpp>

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
  std::string key;
  J session;
  J post(std::string path, const J &data, bool authenticated = false);

  public:
  explicit AccountManager(const std::filesystem::path &);
  std::string profile() const;
  std::string email() const;
  void login(const J &input, bool signup);
  void logout();
  void mail(std::string email, bool verify);
  J exchange(const J &batch);
};
