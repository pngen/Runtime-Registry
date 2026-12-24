// runtime-registry-worker <port> <worker id> <hold|idle> [instance generation]
//
// hold registers a service instance with a real loopback endpoint and keeps it
// for as long as the coordinator is there; idle only opens a session.

#include "text.hpp"
#include <runtimeregistry/protocol.hpp>
#include <runtimeregistry/tcp.hpp>
#include <cstdio>
#include <exception>
#include <optional>
#include <stdexcept>
#include <string>

using namespace runtimeregistry;
using namespace rr_apps;

namespace {
// The answer of the coordinator; a refusal or a lost connection is thrown.
std::string ask(TcpSocket& s, MessageKind kind, const std::string& text) {
  Frame f; f.kind = kind; f.payload.assign(text.begin(), text.end());
  if (!send_frame(s, f)) throw std::runtime_error("connection lost");
  const std::optional<Frame> reply = receive_frame(s);
  if (!reply) throw std::runtime_error("connection lost");
  const std::string answer(reply->payload.begin(), reply->payload.end());
  if (reply->kind != MessageKind::ACK) throw std::runtime_error(text.substr(0, text.find(',')) + " refused: " + answer);
  return answer;
}

std::string value_of(const std::string& answer, const std::string& name) {
  if (answer.rfind(name + "=", 0) != 0) throw std::runtime_error("unexpected answer: " + answer);
  return answer.substr(name.size() + 1);
}

int run(std::uint16_t port, const std::string& id, bool hold, const std::string& gen) {
  TcpServer endpoint;
  TcpSocket conn;
  if (!tcp_connect(conn, port)) { std::printf("WORKER%s: connect failed\n", id.c_str()); return 3; }
  std::printf("WORKER%s: boot=%s\n", id.c_str(), value_of(ask(conn, MessageKind::HELLO, "HELLO," + id), "BOOT").c_str());
  std::fflush(stdout);
  if (hold) {
    if (!endpoint.listen(0)) throw std::runtime_error("cannot open an endpoint");
    const std::string service = std::to_string(100 + number(id));
    ask(conn, MessageKind::REGISTER_RUNTIME, "REG_RT," + id + "," + id + ",1,native,cpp,x64");
    ask(conn, MessageKind::REGISTER_SERVICE, "REG_SV," + service + ",1,MODEL_SERVER,svc,TCP_TRANSPORT");
    ask(conn, MessageKind::REGISTER_ENDPOINT, "REG_EP," + id + "," + gen + "," + std::to_string(endpoint.port()));
    ask(conn, MessageKind::REGISTER_CAPABILITY, "REG_CA," + id + ",TCP_TRANSPORT");
    const std::string ack = ask(conn, MessageKind::REGISTER_SERVICE, "REG_IN," + service + "," + gen + ",1," + id + "," + id + "," + id + "," + id);
    const std::string instance = value_of(ack, "ID");
    ask(conn, MessageKind::UPDATE_HEALTH, "UH," + instance + ",HEALTHY," + gen);
    ask(conn, MessageKind::UPDATE_READINESS, "UR," + instance + ",READY," + gen);
    std::printf("WORKER%s: registered and holding (ack=%s)\n", id.c_str(), ack.c_str());
    std::fflush(stdout);
  }
  // The coordinator sends nothing unasked: this returns when it is gone.
  (void)receive_frame(conn);
  std::printf("WORKER%s: connection lost\n", id.c_str());
  return 5;
}
}  // namespace

int main(int argc, char** argv) {
  std::uint16_t port = 0;
  std::string id, mode, gen = "1";
  try {
    if (argc < 4 || argc > 5) throw RegistryError(ErrorKind::MALFORMED, "wrong number of arguments");
    port = static_cast<std::uint16_t>(number(argv[1], 65535));
    id = std::to_string(identity(argv[2]));
    mode = argv[3];
    if (argc > 4) gen = std::to_string(identity(argv[4]));
    if (mode != "hold" && mode != "idle") throw RegistryError(ErrorKind::MALFORMED, "unknown mode: " + mode);
  } catch (const std::exception& e) {
    std::printf("worker: %s\nusage: runtime-registry-worker <port> <worker id> <hold|idle> [instance generation]\n", e.what());
    return 2;
  }
  TcpSocket::startup();
  int status = 4;
  try { status = run(port, id, mode == "hold", gen); }
  catch (const std::exception& e) { std::printf("WORKER%s: %s\n", id.c_str(), e.what()); }
  std::fflush(stdout);
  TcpSocket::cleanup();
  return status;
}
