#include <unistd.h>

#include <iostream>
#include <string>

#include "ipc_client.hpp"
#include "tui_app.hpp"

namespace {
int account(const std::string &endpoint, std::string method) {
  using namespace aniparser::tui;
  IpcClient ipc;
  if (!ipc.connect_to(endpoint) ||
      ipc.request("hello").value("protocol", 0) != 5)
    throw std::runtime_error("Нет подключения к Core v4");
  Json fields = Json::object();
  if (method == "login" || method == "register") {
    if (!isatty(STDIN_FILENO))
      throw std::runtime_error("Нужен интерактивный терминал");
    std::string email, answer;
    std::cerr << "Электронная почта: ";
    std::getline(std::cin, email);
    std::cerr << "Объединить локальную библиотеку при первом входе? [y/N] ";
    std::getline(std::cin, answer);
    char* password = getpass("Пароль: ");
    if (!password) throw std::runtime_error("Не удалось прочитать пароль");
    fields = {{"email", email},
              {"password", password},
              {"merge", answer == "y" || answer == "Y"}};
    explicit_bzero(password, std::strlen(password));
  } else if (method == "status") method = "getAccount";
  else if (method == "sync") method = "syncNow";
  else if (method != "logout")
    throw std::runtime_error("account status|register|login|sync|logout");
  auto reply = ipc.request(method, std::move(fields));
  if (!reply.value("ok", false))
    throw std::runtime_error("Не удалось выполнить операцию с аккаунтом");
  const auto &state = reply.at("account");
  if (!state.at("signed_in").get<bool>()) {
    std::cout << "Локальный профиль\n";
    return 0;
  }
  auto status = state.at("status").get<std::string>();
  std::cout << state.at("email").get<std::string>() << " · "
            << (status == "synced"    ? "Синхронизировано"
                : status == "expired" ? "Войдите снова"
                : status == "offline" ? "Нет связи"
                                      : "Ожидание синхронизации")
            << '\n';
  for (const auto &d : state.value("devices", Json::array()))
    std::cout << d.at("name").get<std::string>()
              << (d.at("current").get<bool>() ? " (это устройство)" : "")
              << '\n';
  return 0;
}
} // namespace
int main(int argc, char** argv) {
  const std::string endpoint = argc > 1 ? argv[1] : "/tmp/aniparser.sock";
  if (argc == 4 && std::string_view(argv[2]) == "account") {
    try {
      return account(endpoint, argv[3]);
    } catch (const std::exception &e) {
      std::cerr << e.what() << '\n';
      return 1;
    }
  }
  return aniparser::tui::run(endpoint);
}
