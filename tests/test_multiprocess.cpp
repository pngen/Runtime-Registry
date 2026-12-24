// Real coordinator and worker processes over loopback TCP. Every wait is for an
// event: a line that a process prints, an answer, or the end of a process.
#include <runtimeregistry/protocol.hpp>
#include <runtimeregistry/tcp.hpp>
#include <cstdio>
#include <filesystem>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#undef ERROR

using namespace runtimeregistry;

namespace {
int g_fail = 0;
void check(bool ok, const char* what) { std::printf("  [%s] %s\n", ok ? "PASS" : "FAIL", what); std::fflush(stdout); if (!ok) ++g_fail; }

// A child process and what it prints. It ends with this object, and with this
// process through the job at the latest.
class Child {
 public:
  Child(HANDLE job, const std::string& exe, const std::string& args) {
    SECURITY_ATTRIBUTES inherit{sizeof(inherit), nullptr, TRUE};
    HANDLE write = nullptr;
    if (!CreatePipe(&out_, &write, &inherit, 0)) return;
    SetHandleInformation(out_, HANDLE_FLAG_INHERIT, 0);
    const std::string command = "\"" + exe + "\" " + args;
    std::vector<char> line(command.begin(), command.end()); line.push_back('\0');
    STARTUPINFOA si{}; si.cb = sizeof(si); si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = write; si.hStdError = GetStdHandle(STD_ERROR_HANDLE);
    PROCESS_INFORMATION pi{};
    if (CreateProcessA(exe.c_str(), line.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
      process_ = pi.hProcess;
      AssignProcessToJobObject(job, process_);
      CloseHandle(pi.hThread);
    }
    CloseHandle(write);
  }
  ~Child() { if (process_) { kill(); CloseHandle(process_); } if (out_) CloseHandle(out_); }
  Child(const Child&) = delete;
  Child& operator=(const Child&) = delete;

  // The next line that contains `text`; empty when the process ends without one.
  std::string line_with(const std::string& text) {
    std::string line; char c = 0; DWORD got = 0;
    while (out_ && ReadFile(out_, &c, 1, &got, nullptr) && got == 1) {
      if (c != '\n') { line.push_back(c); continue; }
      if (line.find(text) != std::string::npos) return line;
      line.clear();
    }
    return {};
  }
  void kill() { TerminateProcess(process_, 99); WaitForSingleObject(process_, INFINITE); }
  DWORD exit_code() { DWORD code = 0; WaitForSingleObject(process_, INFINITE); GetExitCodeProcess(process_, &code); return code; }

 private:
  HANDLE process_ = nullptr, out_ = nullptr;
};

std::string ask(TcpSocket& s, const std::string& text) {
  Frame f; f.kind = MessageKind::QUERY; f.payload.assign(text.begin(), text.end());
  if (!send_frame(s, f)) return "LOST";
  const std::optional<Frame> reply = receive_frame(s);
  if (!reply) return "LOST";
  return (reply->kind == MessageKind::ERROR ? "ERROR " : "") + std::string(reply->payload.begin(), reply->payload.end());
}
std::string ask_once(std::uint16_t port, const std::string& text) {
  TcpSocket s;
  return tcp_connect(s, port) ? ask(s, text) : "LOST";
}
int instances(const std::string& answer) {
  int found = 0;
  for (char c : answer) found += c == ',';
  return answer.rfind("RESULT_FOUND", 0) == 0 ? found : answer.rfind("RESULT_", 0) == 0 ? 0 : -1;
}
std::uint16_t port_of(const std::string& line) {
  const std::size_t at = line.find("127.0.0.1:");
  return at == std::string::npos ? std::uint16_t{0} : static_cast<std::uint16_t>(std::stoi(line.substr(at + 10)));
}
bool starts(const std::string& text, const char* prefix) { return text.rfind(prefix, 0) == 0; }

void run(const std::string& coord, const std::string& worker, HANDLE job, const std::string& state) {
  std::uint16_t port = 0;
  Child b_holder(job, worker, "0 1 nosuchmode");
  check(b_holder.exit_code() == 2, "worker refuses an unknown mode");
  {
    Child coordinator(job, coord, "0 \"" + state + "\"");
    port = port_of(coordinator.line_with("listening on"));
    check(port != 0, "coordinator listens on the port it reports");

    TcpSocket raw;
    check(tcp_connect(raw, port), "coordinator accepts loopback TCP");
    check(starts(ask(raw, "HELLO"), "ERROR"), "HELLO without a worker is refused");
    check(starts(ask(raw, "HELLO,-1"), "ERROR"), "HELLO with a malformed worker is refused");
    check(starts(ask(raw, "HELLO,9"), "BOOT="), "session opened");
    check(starts(ask(raw, "REG_RT,1"), "ERROR") && starts(ask(raw, "REG_EP,1,1,70000"), "ERROR"), "incomplete and malformed registrations are refused");
    check(starts(ask(raw, "QUERY,NO_SUCH_KIND"), "ERROR"), "a query for an unknown kind is refused");
    const Frame ping{MessageKind::QUERY, {'P', 'I', 'N', 'G'}};
    const std::vector<std::uint8_t> bytes = encode_frame(ping);
    bool sent = true;
    for (std::uint8_t byte : bytes) { sent = sent && raw.send(&byte, 1); Sleep(1); }
    const std::optional<Frame> pong = receive_frame(raw);
    check(sent && pong && std::string(pong->payload.begin(), pong->payload.end()) == "PONG", "a frame that arrives in pieces is answered");

    Child a(job, worker, std::to_string(port) + " 1 hold 1");
    Child b(job, worker, std::to_string(port) + " 2 hold 1");
    const std::string held_a = a.line_with("registered and holding");
    check(!held_a.empty(), "worker A registered");
    check(!b.line_with("registered and holding").empty(), "worker B registered");
    check(instances(ask_once(port, "QUERY,MODEL_SERVER")) == 2, "query discovers both workers after registration");

    // Another worker has no say over the instance of A.
    const std::size_t at = held_a.find("ID=");
    const std::string instance = at == std::string::npos ? "0" : std::to_string(std::stoull(held_a.substr(at + 3)));
    check(starts(ask(raw, "UH," + instance + ",UNHEALTHY,1"), "ERROR"), "a foreign health report is refused");
    check(instances(ask_once(port, "QUERY,MODEL_SERVER")) == 2, "the foreign report changed nothing");

    a.kill();
    int left = 2;
    while (left == 2) left = instances(ask_once(port, "QUERY,MODEL_SERVER"));
    check(left == 1, "query falls back to worker B after A dies");
    Child again(job, worker, std::to_string(port) + " 1 hold 2");
    check(!again.line_with("registered and holding").empty(), "worker A restarted with a fresh incarnation");
    check(instances(ask_once(port, "QUERY,MODEL_SERVER")) == 2, "fresh worker A is discoverable alongside B");

    check(ask(raw, "SAVE") == "OK", "state saved");
    coordinator.kill();
    check(b.exit_code() == 5 && again.exit_code() == 5, "workers end when the coordinator is gone");
  }
  Child recovered(job, coord, "0 \"" + state + "\"");
  port = port_of(recovered.line_with("listening on"));
  check(port != 0, "coordinator restarted from its state");
  const std::string answer = ask_once(port, "QUERY,MODEL_SERVER");
  check(answer == "RESULT_STALE_ONLY", "recovered instances are known and not live");
  Child fresh(job, worker, std::to_string(port) + " 1 hold 1");
  check(!fresh.line_with("registered and holding").empty(), "a fresh worker registers after the restart");
  check(instances(ask_once(port, "QUERY,MODEL_SERVER")) == 1, "and is discoverable");
}
}  // namespace

int main(int argc, char** argv) {
  if (argc < 3) { std::printf("test_multiprocess: <coordinator> <worker>\n"); return 2; }
  std::printf("[multiprocess]\n");
  TcpSocket::startup();
  const HANDLE job = CreateJobObjectA(nullptr, nullptr);
  JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
  limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
  SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limits, sizeof(limits));
  const std::filesystem::path state = std::filesystem::temp_directory_path() / ("rr_multiprocess_" + std::to_string(GetCurrentProcessId()) + ".rr");
  run(argv[1], argv[2], job, state.string());
  std::error_code ec;
  std::filesystem::remove(state, ec);
  CloseHandle(job);
  TcpSocket::cleanup();
  std::printf("multiprocess: %s\n", g_fail == 0 ? "ALL PASS" : "FAILURES PRESENT");
  return g_fail == 0 ? 0 : 1;
}
