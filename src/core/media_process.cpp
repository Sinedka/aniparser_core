#include "media_process.hpp"

#include <algorithm>
#include <cerrno>
#include <charconv>
#include <fstream>
#include <iostream>
#include <system_error>

#ifdef _WIN32
#define NOMINMAX
#include <windows.h>
#else
#include <fcntl.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>
extern char** environ;
#endif

namespace {
auto failure(std::string message) {
  return std::unexpected(yani::ApiError{.message = std::move(message)});
}

#ifdef _WIN32
struct Handle {
  HANDLE value;
  ~Handle() {
    if (value && value != INVALID_HANDLE_VALUE) CloseHandle(value);
  }
};
std::wstring quoted(std::string_view text) {
  auto wide =
      std::filesystem::path(std::u8string(text.begin(), text.end())).wstring();
  std::wstring result = L"\"";
  std::size_t slashes = 0;
  for (auto c : wide) {
    if (c == L'\\') {
      ++slashes;
      continue;
    }
    result.append(c == L'"' ? 2 * slashes + 1 : slashes, L'\\');
    slashes = 0;
    result += c;
  }
  result.append(2 * slashes, L'\\');
  return result + L'"';
}
#endif

yani::Result<int> execute(std::vector<std::string> &args,
                          const std::filesystem::path &log) {
#ifdef _WIN32
  SECURITY_ATTRIBUTES inherit{sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE};
  Handle output{CreateFileW(log.c_str(), GENERIC_WRITE, FILE_SHARE_READ,
                            &inherit, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL,
                            nullptr)};
  Handle input{CreateFileW(L"NUL", GENERIC_READ,
                           FILE_SHARE_READ | FILE_SHARE_WRITE, &inherit,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr)};
  if (output.value == INVALID_HANDLE_VALUE ||
      input.value == INVALID_HANDLE_VALUE)
    return failure("Cannot open media tool diagnostics");
  SIZE_T size = 0;
  InitializeProcThreadAttributeList(nullptr, 1, 0, &size);
  std::vector<std::byte> buffer(size);
  STARTUPINFOEXW startup{};
  startup.StartupInfo.cb = sizeof(startup);
  startup.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
  startup.StartupInfo.hStdInput = input.value;
  startup.StartupInfo.hStdOutput = startup.StartupInfo.hStdError = output.value;
  startup.lpAttributeList =
      reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(buffer.data());
  if (!InitializeProcThreadAttributeList(startup.lpAttributeList, 1, 0, &size))
    return failure("Cannot initialize media tool handles");
  struct Attributes {
    LPPROC_THREAD_ATTRIBUTE_LIST list;
    ~Attributes() { DeleteProcThreadAttributeList(list); }
  } attributes{startup.lpAttributeList};
  HANDLE handles[]{input.value, output.value};
  if (!UpdateProcThreadAttribute(attributes.list, 0,
                                 PROC_THREAD_ATTRIBUTE_HANDLE_LIST, handles,
                                 sizeof(handles), nullptr, nullptr))
    return failure("Cannot restrict media tool handles");
  std::wstring command;
  for (auto &arg : args) {
    if (!command.empty()) command += L' ';
    command += quoted(arg);
  }
  PROCESS_INFORMATION process{};
  if (!CreateProcessW(nullptr, command.data(), nullptr, nullptr, TRUE,
                      EXTENDED_STARTUPINFO_PRESENT, nullptr, nullptr,
                      &startup.StartupInfo, &process))
    return failure("Cannot start " + args.front());
  Handle child{process.hProcess}, thread{process.hThread};
  DWORD code;
  if (WaitForSingleObject(child.value, INFINITE) != WAIT_OBJECT_0 ||
      !GetExitCodeProcess(child.value, &code))
    return failure("Cannot wait for " + args.front());
  return static_cast<int>(code);
#else
  posix_spawn_file_actions_t actions;
  int err = posix_spawn_file_actions_init(&actions);
  if (err) return failure(std::generic_category().message(err));
  struct Actions {
    posix_spawn_file_actions_t* actions;
    ~Actions() { posix_spawn_file_actions_destroy(actions); }
  } cleanup{&actions};
  err = posix_spawn_file_actions_addopen(&actions, STDERR_FILENO, log.c_str(),
                                         O_CREAT | O_TRUNC | O_WRONLY, 0600);
  if (err)
    return failure("Cannot redirect diagnostics: " +
                   std::generic_category().message(err));
  std::vector<char*> argv;
  for (auto &arg : args) argv.push_back(arg.data());
  argv.push_back(nullptr);
  pid_t pid;
  err = posix_spawnp(&pid, args.front().c_str(), &actions, nullptr, argv.data(),
                     environ);
  if (err)
    return failure("Cannot start " + args.front() + ": " +
                   std::generic_category().message(err));
  int status;
  pid_t waited;
  do {
    waited = waitpid(pid, &status, 0);
  } while (waited < 0 && errno == EINTR);
  if (waited < 0 || !WIFEXITED(status))
    return failure(args.front() + " did not exit normally");
  return WEXITSTATUS(status);
#endif
}

// The tools share exit codes between transport, decode and filesystem failures.
// Only opt in to an episode retry on a recognizable transport diagnostic.
void classify(std::string line, yani::ApiError &error) {
  std::ranges::transform(line, line.begin(), [](unsigned char c) {
    return c >= 'A' && c <= 'Z' ? c + 32 : c;
  });
  if (line.contains("permission denied") ||
      line.contains("no space left on device") ||
      line.contains("read-only file system") ||
      line.contains("error opening output")) {
    error.status = 0;
    error.network_failure = false;
    return;
  }
  for (std::string_view prefix :
       {"http error ", "http error:", "server returned "}) {
    auto at = line.find(prefix);
    if (at == line.npos) continue;
    auto text = std::string_view(line).substr(at + prefix.size());
    while (text.starts_with(' ')) text.remove_prefix(1);
    int status{};
    auto [end, ec] =
        std::from_chars(text.data(), text.data() + text.size(), status);
    if (ec == std::errc{} && end - text.data() == 3 && status >= 400 &&
        status <= 599) {
      error.status = status;
      error.network_failure = false;
      return;
    }
  }
  for (std::string_view token :
       {"timed out", "connection reset", "connection refused",
        "connection aborted", "network is unreachable", "no route to host",
        "failed to resolve", "unable to resolve",
        "temporary failure in name resolution", "name or service not known",
        "getaddrinfo failed", "remote end closed connection", "incompleteread",
        "stream ends prematurely", "certificate_verify_failed", "tls handshake",
        "tls connection was non-properly terminated"}) {
    if (line.contains(token)) {
      error.network_failure = true;
      error.status = 0;
      return;
    }
  }
}
} // namespace

yani::Result<void> aniparser::runMediaTool(std::vector<std::string> args,
                                           const std::filesystem::path &log,
                                           bool reads_network) {
  const auto code = execute(args, log);
  if (!code) return std::unexpected(code.error());
  if (!*code) return {};
  yani::ApiError error{.message =
                           args.front() + " failed to process the video"};
  std::ifstream input(log, std::ios::binary | std::ios::ate);
  if (input) {
    const auto size = static_cast<std::streamoff>(input.tellg());
    input.seekg(std::max<std::streamoff>(0, size - 65536));
    for (std::string line; std::getline(input, line);) {
      std::cerr << "[download] " << line << '\n';
      if (reads_network) classify(line, error);
    }
  }
  if (error.status)
    error.message += " (HTTP " + std::to_string(error.status) + ")";
  else if (error.network_failure) error.message += " (network error)";
  return std::unexpected(std::move(error));
}
