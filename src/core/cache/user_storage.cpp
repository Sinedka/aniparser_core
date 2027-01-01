#include "user_storage.hpp"

#include <sqlite3.h>

#include <algorithm>
#include <ctime>
#include <memory>
#include <ranges>
#include <stdexcept>
#include <unordered_set>
using J = nlohmann::json;
using State = aniparser::PersistentState;
using namespace std::string_literals;

J UserStorage::query(const char* sql, J args) {
  if (!db) throw std::runtime_error("User database unavailable");
  sqlite3_stmt* raw = nullptr;
  if (sqlite3_prepare_v2(db, sql, -1, &raw, nullptr) != SQLITE_OK)
    throw std::runtime_error(sqlite3_errmsg(db));
  std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)> stmt(
      raw, sqlite3_finalize);
  int i = 0;
  for (auto &a : args) {
    ++i;
    int rc =
        a.is_string()
            ? sqlite3_bind_text(raw, i, a.get_ref<const std::string &>().data(),
                                int(a.get_ref<const std::string &>().size()),
                                SQLITE_TRANSIENT)
            : sqlite3_bind_int64(raw, i, a.get<long long>());
    if (rc != SQLITE_OK) throw std::runtime_error(sqlite3_errmsg(db));
  }
  J rows = J::array();
  for (;;) {
    int rc = sqlite3_step(raw);
    if (rc == SQLITE_DONE) return rows;
    if (rc != SQLITE_ROW) throw std::runtime_error(sqlite3_errmsg(db));
    J row = J::array();
    for (int j = 0; j < sqlite3_column_count(raw); ++j) {
      if (sqlite3_column_type(raw, j) == SQLITE_INTEGER)
        row.push_back(sqlite3_column_int64(raw, j));
      else if (sqlite3_column_type(raw, j) == SQLITE_NULL)
        row.push_back(nullptr);
      else
        row.push_back(std::string(
            reinterpret_cast<const char*>(sqlite3_column_text(raw, j)),
            sqlite3_column_bytes(raw, j)));
    }
    rows.push_back(std::move(row));
  }
}
void UserStorage::transaction(const std::function<void()> &fn) {
  query("BEGIN IMMEDIATE");
  try {
    fn();
    query("COMMIT");
  } catch (...) {
    sqlite3_exec(db, "ROLLBACK", nullptr, nullptr, nullptr);
    throw;
  }
}
UserStorage::UserStorage(const std::filesystem::path &path) {
  try {
    if (path.empty()) return;
    std::filesystem::create_directories(path);
    auto file = (path / "profiles.sqlite3").u8string();
    if (sqlite3_open(reinterpret_cast<const char*>(file.c_str()), &db) !=
        SQLITE_OK)
      throw std::runtime_error("open");
    sqlite3_busy_timeout(db, 3000);
#ifndef _WIN32
    std::filesystem::permissions(path / "profiles.sqlite3",
                                 std::filesystem::perms::owner_read |
                                     std::filesystem::perms::owner_write);
#endif
    query("PRAGMA journal_mode=WAL");
    query("PRAGMA synchronous=FULL");
    transaction([&] {
      auto version = query("PRAGMA user_version")[0][0].get<int>();
      if (version > 3) throw std::runtime_error("unsupported schema");
      query("CREATE TABLE IF NOT EXISTS episode_state(u TEXT,k TEXT,v TEXT,"
            "PRIMARY KEY(u,k))");
      query("CREATE TABLE IF NOT EXISTS episode_cursor(u TEXT PRIMARY KEY,rev "
            "INTEGER)");
      if (!version) {
        query("CREATE TABLE profiles(u TEXT PRIMARY KEY,cursor INTEGER DEFAULT "
              "0,last INTEGER DEFAULT 0,history INTEGER DEFAULT 0,settings "
              "INTEGER DEFAULT 0,claimed INTEGER DEFAULT 0)");
        query("INSERT INTO profiles(u) VALUES('guest')");
        query("CREATE TABLE records(seq INTEGER PRIMARY KEY AUTOINCREMENT,u "
              "TEXT,k TEXT,v TEXT,rev INTEGER DEFAULT 0, UNIQUE(u,k))");
        query("CREATE TABLE outbox(seq INTEGER PRIMARY KEY AUTOINCREMENT,u "
              "TEXT,k TEXT,v TEXT,base INTEGER,id TEXT UNIQUE,flight INTEGER "
              "DEFAULT 0, UNIQUE(u,k,flight))");
        query("PRAGMA user_version=1");
      }
      if (version < 2) {
        query("CREATE TABLE profile_cache(u TEXT PRIMARY KEY,document TEXT NOT "
              "NULL)");
        query("PRAGMA user_version=2");
      }
      if (version < 3) {
        query("CREATE TABLE sync_state(u TEXT PRIMARY KEY,epoch TEXT,stream TEXT,n INTEGER)");
        query("CREATE TABLE sync_download(u TEXT PRIMARY KEY,epoch TEXT,c INTEGER,a INTEGER)");
        query("CREATE TABLE sync_stage(u TEXT,k TEXT,v TEXT,rev INTEGER,PRIMARY KEY(u,k))");
        query("CREATE TABLE sync_archive(u TEXT,epoch TEXT,seq INTEGER,k TEXT,v TEXT,rev INTEGER,PRIMARY KEY(u,epoch,k))");
        query("PRAGMA user_version=3");
      }
    });
  } catch (...) {
    sqlite3_close(db);
    db = nullptr;
  }
}
UserStorage::~UserStorage() { sqlite3_close(db); }
bool UserStorage::migrated(std::string kind) {
  std::lock_guard l(mutex);
  return query("SELECT history,settings FROM profiles WHERE u=?", {user})
             .at(0)
             .at(kind == "history" ? 0 : 1) != 0;
}
State UserStorage::load() {
  std::lock_guard l(mutex);
  State s;
  auto rows = query("SELECT k,v FROM records WHERE u=? AND v!='null' AND k NOT "
                    "LIKE 'a:%' AND k NOT LIKE 'e:%' ORDER BY seq DESC",
                    {user});
  for (auto &r : rows) {
    auto k = r[0].get<std::string>();
    auto id = std::stoll(k.substr(2));
    auto v = J::parse(r[1].get<std::string>());
    switch (k[0]) {
    case 'h':
      s.history.push_back(id);
      break;
    case 'f':
      s.favorites.push_back(id);
      break;
    case 's':
      s.anime_states.at(v.get<int>()).push_back(id);
      break;
    case 'p':
      s.save_data.push_back(
          {id, v.at("player"), v.at("dubber"), v.at("episode"), v.at("time")});
      break;
    }
  }
  return s;
}
std::optional<J> UserStorage::settings() {
  std::lock_guard l(mutex);
  J player = J::object();
  for (auto &r : query("SELECT k,v FROM records WHERE (u=? AND k LIKE 'a:%') "
                       "OR (u='device' AND k='d:bufferSeconds')",
                       {user}))
    player[r[0].get<std::string>().substr(2)] =
        J::parse(r[1].get<std::string>());
  if (player.empty()) return {};
  return J{{"player", player}};
}
void UserStorage::put(std::string k, const J &v) {
  auto u = k[0] == 'd' ? "device"s : user;
  auto value = v.dump();
  query("INSERT OR REPLACE INTO records(u,k,v,rev) "
        "VALUES(?1,?2,?3,coalesce((SELECT rev FROM records WHERE u=?1 AND "
        "k=?2),0))",
        {u, k, value});
  if (u != "device")
    query("INSERT OR REPLACE INTO outbox(u,k,v,base,id) SELECT "
          "u,k,v,rev,lower(hex(randomblob(16))) FROM records WHERE u=? AND k=?",
          {u, k});
}
namespace {
J progress_value(const aniparser::AnimeSaveData &p) {
  return {{"anime_id", p.anime_id},
          {"player", p.player},
          {"dubber", p.dubber},
          {"episode", p.episode},
          {"time", p.time}};
}
} // namespace

// Legacy import is additive. A snapshot can be windowed, so its omissions
// are never evidence of deletion. Explicit edits go through saveChange.
void UserStorage::write(const State &s) {
  auto upsert = [&](const std::string &key, const J &v) {
    if (query("SELECT 1 FROM records WHERE u=? AND k=? AND v=?",
              {user, key, v.dump()})
            .empty())
      put(key, v);
  };
  auto list = [&](const auto &ids, std::string prefix, J value) {
    for (auto it = ids.rbegin(); it != ids.rend(); ++it)
      upsert(prefix + ":" + std::to_string(*it), value);
  };
  list(s.history, "h", true);
  list(s.favorites, "f", true);
  std::unordered_set<std::int64_t> seen;
  for (size_t i = 0; i < s.anime_states.size(); ++i)
    for (auto id : std::views::reverse(s.anime_states[i]))
      if (seen.insert(id).second) upsert("s:" + std::to_string(id), i);
  for (const auto &p : s.save_data)
    upsert("p:" + std::to_string(p.anime_id), progress_value(p));
}
void UserStorage::save(const State &s) {
  std::lock_guard l(mutex);
  transaction([&] {
    write(s);
    query("UPDATE profiles SET history=1 WHERE u=?", {user});
  });
}
void UserStorage::saveSettings(const J &settings) {
  std::lock_guard l(mutex);
  transaction([&] {
    for (auto &[name, v] : settings.at("player").items()) {
      auto device = name == "bufferSeconds";
      auto k = (device ? "d:" : "a:") + name;
      if (query("SELECT 1 FROM records WHERE u=? AND k=? AND v=?",
                {device ? "device" : user, k, v.dump()})
              .empty())
        put(k, v);
    }
    query("UPDATE profiles SET settings=1 WHERE u=?", {user});
  });
}
void UserStorage::select(std::string profile, bool merge) {
  std::lock_guard l(mutex);
  transaction([&] {
    query("INSERT OR IGNORE INTO profiles(u,history,settings) VALUES(?,1,1)",
          {profile});
    if (merge && profile != "guest" &&
        query("SELECT claimed FROM profiles WHERE u='guest'")[0][0] == 0) {
      query("INSERT OR IGNORE INTO records(u,k,v) SELECT ?,k,v FROM records "
            "WHERE u='guest' AND v!='null' ORDER BY seq",
            {profile});
      query("INSERT OR IGNORE INTO episode_state SELECT ?,s.k,s.v FROM "
            "episode_state s JOIN records g ON g.u=s.u AND g.k=s.k "
            "JOIN records a ON a.u=? AND a.k=g.k AND a.v=g.v "
            "WHERE s.u='guest'",
            {profile, profile});
      query("INSERT OR IGNORE INTO outbox(u,k,v,base,id) SELECT "
            "u,k,v,0,lower(hex(randomblob(16))) FROM records WHERE u=? AND "
            "rev=0 ORDER BY seq",
            {profile});
      query("UPDATE profiles SET claimed=1 WHERE u='guest'");
      query("DELETE FROM outbox WHERE u='guest'");
    }
  });
  user.swap(profile);
}
void UserStorage::eraseInactive(const std::string &profile) {
  std::lock_guard l(mutex);
  if (profile == "guest" || profile == user)
    throw std::runtime_error("Cannot erase active or guest profile");
  transaction([&] {
    query("DELETE FROM outbox WHERE u=?", {profile});
    query("DELETE FROM records WHERE u=?", {profile});
    query("DELETE FROM episode_state WHERE u=?", {profile});
    query("DELETE FROM episode_cursor WHERE u=?", {profile});
    query("DELETE FROM profile_cache WHERE u=?", {profile});
    query("DELETE FROM sync_state WHERE u=?", {profile});
    query("DELETE FROM sync_stage WHERE u=?", {profile});
    query("DELETE FROM sync_download WHERE u=?", {profile});
    query("DELETE FROM sync_archive WHERE u=?", {profile});
    query("DELETE FROM profiles WHERE u=?", {profile});
  });
}
bool UserStorage::hasPending(bool alerts) {
  std::lock_guard l(mutex);
  return !query("SELECT 1 FROM outbox WHERE u=? AND (? OR k NOT LIKE 'e:%') "
                "LIMIT 1",
                {user, int(alerts)})
              .empty();
}
void UserStorage::saveChange(aniparser::LibraryField field,
                             std::int64_t id,
                             const State &s) {
  using enum aniparser::LibraryField;
  J value = nullptr;
  std::string key;
  switch (field) {
  case History:
    key = "h:";
    if (std::ranges::find(s.history, id) != s.history.end()) value = true;
    break;
  case Favorite:
    key = "f:";
    if (std::ranges::find(s.favorites, id) != s.favorites.end()) value = true;
    break;
  case Status:
    key = "s:";
    for (size_t i = 0; i < s.anime_states.size(); ++i) {
      const auto &ids = s.anime_states[i];
      if (std::ranges::find(ids, id) != ids.end()) value = i;
    }
    break;
  case Progress:
    key = "p:";
    for (const auto &p : s.save_data)
      if (p.anime_id == id) value = progress_value(p);
    break;
  }
  key += std::to_string(id);
  std::lock_guard l(mutex);
  transaction([&] {
    if (field == Progress &&
        !query("SELECT 1 FROM records WHERE u=? AND k=? AND v=?",
               {user, key, value.dump()}).empty())
      return;
    put(key, value);
  });
}
J UserStorage::profile() {
  std::lock_guard l(mutex);
  auto rows = query("SELECT document FROM profile_cache WHERE u=?", {user});
  if (rows.empty()) return J::object();
  return J::parse(rows[0][0].get<std::string>());
}
void UserStorage::cacheProfile(const J &profile) {
  std::lock_guard l(mutex);
  query("INSERT OR REPLACE INTO profile_cache(u,document) VALUES(?,?)",
        {user, profile.dump()});
}
J UserStorage::batch(bool alerts) {
  std::lock_guard l(mutex);
  J body = {
      {"ops", J::array()},
      {"cursor", query("SELECT cursor FROM profiles WHERE u=?", {user})[0][0]}};
  body["alert_cursor"] =
      query("SELECT coalesce(max(rev),0) FROM episode_cursor WHERE u=?",
            {user})[0][0];
  const auto pending =
      query("SELECT epoch,c,a FROM sync_download WHERE u=?", {user});
  if (!pending.empty()) {
    body["snapshot"] = true;
    body["epoch"] = pending[0][0];
    body["cursor"] = pending[0][1];
    body["alert_cursor"] = pending[0][2];
    return body;
  }
  const auto checkpoint =
      query("SELECT epoch,stream,n FROM sync_state WHERE u=?", {user});
  if (checkpoint.empty()) return body;
  body["epoch"] = checkpoint[0][0];
  body["stream"] = checkpoint[0][1];
  body["sequence"] = checkpoint[0][2];
  transaction([&] {
    if (query("SELECT 1 FROM outbox WHERE u=? AND flight=1 AND (? OR k NOT "
              "LIKE 'e:%') LIMIT 1",
              {user, int(alerts)})
            .empty())
      query("UPDATE outbox SET flight=1 WHERE seq IN (SELECT seq FROM outbox o "
            "WHERE u=? AND (? OR k NOT LIKE 'e:%') AND flight=0 AND NOT "
            "EXISTS(SELECT 1 FROM outbox f WHERE "
            "f.u=o.u AND f.k=o.k AND f.flight=1) ORDER BY seq LIMIT 64)",
            {user, int(alerts)});
    for (auto &r :
         query("SELECT id,k,v,base FROM outbox WHERE u=? AND "
               "flight=1 AND (? OR k NOT LIKE 'e:%') ORDER BY seq LIMIT 64",
               {user, int(alerts)}))
      body["ops"].push_back({{"id", r[0]},
                             {"key", r[1]},
                             {"value", J::parse(r[2].get<std::string>())},
                             {"base", r[3]}});
  });
  return body;
}
// Download both feeds into staging. Readers keep the old library until the
// last page. Local edits during the download stay in outbox and win locally.
bool UserStorage::stageSnapshot(const J &sent, const J &reply) {
  const auto epoch = reply.at("epoch").get<std::string>();
  if (epoch.size() != 32) throw std::runtime_error("Invalid sync generation");
  const bool reset = reply.at("reset");
  if (reset) query("DELETE FROM sync_stage WHERE u=?", {user});
  else if (sent.at("epoch") != epoch)
    throw std::runtime_error("Generation changed");
  auto page = [&](const char* name, const char* cursor) {
    auto rev = reset ? 0LL : sent.at(cursor).get<long long>();
    for (auto &row : reply.at(name)) {
      auto next = row.at("rev").get<long long>();
      if (next <= rev) throw std::runtime_error("Invalid snapshot order");
      rev = next;
      query("INSERT OR REPLACE INTO sync_stage VALUES(?,?,?,?)",
            {user, row.at("key"), row.at("data"), rev});
    }
    return rev;
  };
  auto c = page("changes", "cursor");
  auto a = page("alert_changes", "alert_cursor");
  if (reply.at("changes").size() >= 128 ||
      reply.at("alert_changes").size() >= 128) {
    query("INSERT OR REPLACE INTO sync_download VALUES(?,?,?,?)",
          {user, epoch, c, a});
    return false;
  }
  // Archive before replacing, including records absent from the restored DB.
  query("INSERT OR REPLACE INTO sync_archive SELECT u,?,seq,k,v,rev FROM "
        "records WHERE u=?",
        {epoch, user});
  query("DELETE FROM episode_state WHERE u=?1 AND NOT EXISTS(SELECT 1 FROM "
        "records r JOIN sync_stage s ON s.u=r.u AND s.k=r.k AND s.v=r.v WHERE "
        "r.u=?1 AND r.k=episode_state.k) AND NOT EXISTS(SELECT 1 FROM outbox o "
        "WHERE o.u=?1 AND o.k=episode_state.k)",
        {user});
  query("DELETE FROM records WHERE u=?1 AND NOT EXISTS(SELECT 1 FROM outbox o "
        "WHERE o.u=?1 AND o.k=records.k)",
        {user});
  query("INSERT OR IGNORE INTO records(u,k,v,rev) SELECT u,k,v,rev FROM "
        "sync_stage WHERE u=? ORDER BY rev",
        {user});
  // Preserve local pending values, but discard obsolete generation revisions.
  query("UPDATE records SET rev=0 WHERE u=?1 AND EXISTS(SELECT 1 FROM outbox o "
        "WHERE o.u=?1 AND o.k=records.k)",
        {user});
  // On the first v1 -> v2 handshake preserve a valid old base. Otherwise an
  // offline edit would overwrite a newer remote change without conflict checks.
  query("UPDATE outbox SET base=coalesce((SELECT rev FROM sync_stage s WHERE "
        "s.u=outbox.u AND s.k=outbox.k),0) WHERE u=? AND (base>coalesce("
        "(SELECT rev FROM sync_stage s WHERE s.u=outbox.u AND s.k=outbox.k),0) OR "
        "EXISTS(SELECT 1 FROM sync_state WHERE u=?))",
        {user, user});
  query("UPDATE profiles SET cursor=?,last=unixepoch() WHERE u=?", {c, user});
  query("INSERT OR REPLACE INTO episode_cursor VALUES(?,?)", {user, a});
  query("INSERT OR REPLACE INTO sync_state "
        "VALUES(?,?,lower(hex(randomblob(16))),1)",
        {user, epoch});
  query("DELETE FROM sync_stage WHERE u=?", {user});
  query("DELETE FROM sync_download WHERE u=?", {user});
  return true;
}
bool UserStorage::accept(const J &sent, const J &reply) {
  std::lock_guard l(mutex);
  bool changed = false;
  transaction([&] {
    if (reply.value("reset", false) || sent.value("snapshot", false)) {
      changed = stageSnapshot(sent, reply);
      return;
    }
    if (reply.at("epoch") != sent.at("epoch"))
      throw std::runtime_error("Wrong generation");
    auto &ack = reply.at("ack");
    auto &ops = sent.at("ops");
    if (ack.size() != ops.size())
      throw std::runtime_error("Incomplete response");
    auto apply = [&](const J &r, bool own) {
      auto k = r.at("key");
      auto rev = r.at("rev");
      auto v = r.at("data");
      if (!query("SELECT 1 FROM outbox WHERE u=? AND k=?", {user, k}).empty()) {
        if (own)
          query("UPDATE outbox SET base=? WHERE u=? AND k=? AND flight=0",
                {rev, user, k});
        return;
      }
      if (!query("SELECT 1 FROM records WHERE u=? AND k=? AND rev>=?",
                 {user, k, rev})
               .empty())
        return;
      if (own && !query("SELECT 1 FROM records WHERE u=? AND k=? AND v=?",
                        {user, k, v})
                      .empty()) {
        query("UPDATE records SET rev=? WHERE u=? AND k=?", {rev, user, k});
        return;
      }
      query("INSERT OR REPLACE INTO records(u,k,v,rev) VALUES(?,?,?,?)",
            {user, k, v, rev});
      if (k.get_ref<const std::string &>().starts_with("e:"))
        query("DELETE FROM episode_state WHERE u=? AND k=?", {user, k});
      changed = true;
    };
    for (size_t i = 0; i < ops.size(); ++i) {
      if (ack[i].at("key") != ops[i].at("key"))
        throw std::runtime_error("Wrong acknowledgement");
      query("DELETE FROM outbox WHERE u=? AND id=?", {user, ops[i].at("id")});
      apply(ack[i], ack[i].at("data") == ops[i].at("value").dump());
    }
    if (!ops.empty()) {
      query("UPDATE sync_state SET n=n+1 WHERE u=? AND stream=? AND n=?",
            {user, sent.at("stream"), sent.at("sequence")});
      if (query("SELECT changes()")[0][0] != 1)
        throw std::runtime_error("Stale batch");
    }
    auto cursor = sent.at("cursor");
    for (auto &r : reply.at("changes")) {
      apply(r, false);
      cursor = r.at("rev");
    }
    if (reply.contains("alert_changes")) {
      auto alert_cursor = sent.at("alert_cursor");
      for (auto &row : reply.at("alert_changes")) {
        apply(row, false);
        alert_cursor = row.at("rev");
      }
      query("INSERT OR REPLACE INTO episode_cursor VALUES(?,?)",
            {user, alert_cursor});
    }
    query("UPDATE profiles SET cursor=?,last=unixepoch() WHERE u=?",
          {cursor, user});
  });
  return changed;
}
long long UserStorage::lastSync() {
  std::lock_guard l(mutex);
  return query("SELECT last FROM profiles WHERE u=?", {user})
      .at(0)
      .at(0)
      .get<long long>();
}

J UserStorage::episodeAlerts(std::int64_t id) {
  std::lock_guard lock(mutex);
  J result = J::object();
  for (auto &r :
       query("SELECT r.k,r.seq,r.v,s.v FROM records r LEFT JOIN "
             "episode_state s ON s.u=r.u AND s.k=r.k WHERE "
             "r.u=? AND r.k LIKE 'e:%' AND r.v!='null' AND (?=0 OR r.k=?)",
             {user, id, "e:" + std::to_string(id)})) {
    auto key = r.at(0).get<std::string>().substr(2);
    auto rule = J::parse(r.at(2).get<std::string>());
    rule["id"] = std::stoll(key);
    rule["seq"] = r.at(1);
    rule["state"] =
        r.at(3).is_null() ? J::object() : J::parse(r.at(3).get<std::string>());
    result[key] = std::move(rule);
  }
  return result;
}

void UserStorage::saveEpisodeAlert(std::int64_t id,
                                   J rule,
                                   const J &state,
                                   bool importing) {
  std::lock_guard lock(mutex);
  auto key = "e:" + std::to_string(id);
  transaction([&] {
    if (importing &&
        !query("SELECT 1 FROM records WHERE u=? AND k=?", {user, key}).empty())
      return;
    if (!rule.is_null())
      rule["generation"] = query("SELECT lower(hex(randomblob(16)))")[0][0];
    put(key, rule);
    if (rule.is_null())
      query("DELETE FROM episode_state WHERE u=? AND k=?", {user, key});
    else
      query("INSERT OR REPLACE INTO episode_state VALUES(?,?,?)",
            {user, key, state.dump()});
  });
}

bool UserStorage::updateEpisodeState(std::int64_t id,
                                     std::int64_t seq,
                                     const J &state) {
  std::lock_guard lock(mutex);
  auto key = "e:" + std::to_string(id);
  query("INSERT OR REPLACE INTO episode_state SELECT u,k,? FROM records "
        "WHERE u=? AND k=? AND seq=? AND v!='null'",
        {state.dump(), user, key, seq});
  return sqlite3_changes(db) == 1;
}
