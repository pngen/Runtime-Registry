// State files and whole frames.
#include <runtimeregistry/persistence.hpp>
#include <runtimeregistry/registry.hpp>
#include <runtimeregistry/tcp.hpp>
#include "test_util.hpp"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <thread>
using namespace runtimeregistry;
namespace fs = std::filesystem;

namespace {
struct Folder {
  fs::path path = fs::temp_directory_path() / ("rr_files_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
  Folder() { fs::create_directories(path); }
  ~Folder() { std::error_code ec; fs::remove_all(path, ec); }
  [[nodiscard]] std::string file() const { return (path / "state.rr").string(); }
};

void register_node(Registry& reg, std::uint64_t id) {
  AuthorityEnvelope env; env.epoch = reg.authority().epoch; env.boot = reg.adopt_worker(WorkerId(1));
  NodeDescriptor nd; nd.node_id = NodeId(id); nd.generation = NodeGeneration(1); nd.hostname = "node";
  reg.register_node(nd, env);
}

void test_saved_state_is_recovered() {
  Folder folder; Registry reg; reg.begin_coordinator_epoch(); register_node(reg, 7);
  save_registry(reg, folder.file());
  register_node(reg, 8);
  save_registry(reg, folder.file());
  Registry back; recover_registry(back, folder.file());
  CHECK(back.accounting().nodes == 2);
  CHECK(back.authority().epoch == reg.authority().epoch);
  CHECK(std::distance(fs::directory_iterator(folder.path), fs::directory_iterator()) == 1);  // no temporary file stays
}

void test_damaged_file_changes_nothing() {
  Folder folder; Registry reg; reg.begin_coordinator_epoch(); register_node(reg, 7);
  save_registry(reg, folder.file());
  fs::resize_file(folder.file(), fs::file_size(folder.file()) - 1);
  Registry other; other.begin_coordinator_epoch(); register_node(other, 9);
  const std::string before = other.semantic_digest();
  CHECK_THROWS(recover_registry(other, folder.file()), RegistryError, ErrorKind::MALFORMED);
  CHECK_THROWS(recover_registry(other, folder.file() + ".absent"), RegistryError, ErrorKind::MALFORMED);
  CHECK(other.semantic_digest() == before);
}

void test_failed_save_is_reported() {
  Folder folder; Registry reg;
  CHECK_THROWS(save_registry(reg, (folder.path / "absent" / "state.rr").string()), RegistryError, ErrorKind::INTERNAL);
  CHECK(fs::is_empty(folder.path));
}

void test_concurrent_saves_leave_a_whole_file() {
  Folder folder; std::atomic<int> failed{0};
  std::vector<std::thread> threads;
  for (std::uint64_t t = 1; t <= 4; ++t)
    threads.emplace_back([&, t] {
      Registry reg; reg.begin_coordinator_epoch();
      for (std::uint64_t i = 0; i < t * 20; ++i) register_node(reg, i + 1);
      for (int i = 0; i < 5; ++i) try { save_registry(reg, folder.file()); } catch (const RegistryError&) { ++failed; }
    });
  for (auto& t : threads) t.join();
  Registry back; recover_registry(back, folder.file());
  CHECK(failed == 0);
  CHECK(back.accounting().nodes % 20 == 0 && back.accounting().nodes > 0);
}

void test_frames_arrive_whole() {
  TcpServer server; CHECK(server.listen(0));
  TcpSocket client; CHECK(tcp_connect(client, server.port()));
  TcpSocket peer = server.accept();
  Frame sent; sent.kind = MessageKind::SAVE; sent.payload.assign(kMaxPayload, 0x42);
  std::thread writer([&] {
    const auto bytes = encode_frame(sent);
    CHECK(client.send(bytes.data(), 3));
    CHECK(client.send(bytes.data() + 3, 9));
    CHECK(client.send(bytes.data() + 12, bytes.size() - 12));
  });
  const auto got = receive_frame(peer);
  writer.join();
  CHECK(got && got->kind == sent.kind && got->payload == sent.payload);
  sent.payload.push_back(0);
  CHECK(!send_frame(client, sent));  // told, instead of sending nothing
  client.reset();
  CHECK(!receive_frame(peer));
}

void test_refused_connection_is_told() {
  std::uint16_t port = 0;
  { TcpServer server; CHECK(server.listen(0)); port = server.port(); CHECK(port != 0); }
  TcpSocket client;
  CHECK(!tcp_connect(client, port, 200));
  CHECK(!client.valid());
}
}  // namespace

RR_REGISTER(test_saved_state_is_recovered);
RR_REGISTER(test_damaged_file_changes_nothing);
RR_REGISTER(test_failed_save_is_reported);
RR_REGISTER(test_concurrent_saves_leave_a_whole_file);
RR_REGISTER(test_frames_arrive_whole);
RR_REGISTER(test_refused_connection_is_told);
int main() {
  TcpSocket::startup();
  const int status = rr_test::run_all("files_and_frames");
  TcpSocket::cleanup();
  return status;
}
