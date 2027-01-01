#pragma once
#include <atomic>
#include <condition_variable>
#include <mutex>
#include <thread>

#include "account_manager.hpp"
class Core;
class UserStorage;
class SyncEngine {
  using J = nlohmann::json;
  Core &core;
  UserStorage &db;
  AccountManager account;
  std::mutex operation, wakeMutex;
  std::condition_variable wake;
  bool pending = false, stopping = false;
  std::atomic<int> delay{30};
  J state;
  std::uint64_t remoteRevision = 0;
  std::thread worker;
  void run();
  void publish(std::string status);
  void exchange(std::string revoke);
  void switchProfile(bool merge);

  public:
  explicit SyncEngine(Core &);
  ~SyncEngine();
  void requestStop();
  J command(const J &);
  void flush();
};
