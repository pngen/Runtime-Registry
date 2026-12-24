// runtime-registry-coordinator [port] [state file]
//
// Serves one registry to workers over framed loopback TCP. With a state file it
// recovers from the file at the start and writes it when a worker asks to SAVE.

#include "text.hpp"
#include <runtimeregistry/persistence.hpp>
#include <runtimeregistry/registry.hpp>
#include <runtimeregistry/protocol.hpp>
#include <runtimeregistry/tcp.hpp>
#include <runtimeregistry/selection.hpp>
#include <atomic>
#include <cstdio>
#include <exception>
#include <filesystem>
#include <list>
#include <optional>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

using namespace runtimeregistry;
using namespace rr_apps;

namespace {

// One connection speaks for one worker incarnation, which ends with it.
struct Session {
  WorkerId worker;
  AuthorityEnvelope env;
  bool open{false};
};

// Does what one line asks for and returns the answer. A refusal is thrown.
std::string act(const std::vector<std::string>& p, Registry& reg, Session& s, const std::string& state) {
  const auto text = [&](std::size_t i) -> const std::string& {
    if (i >= p.size()) throw RegistryError(ErrorKind::MALFORMED, p[0] + ": field " + std::to_string(i) + " is missing");
    return p[i];
  };
  const auto num = [&](std::size_t i) { return number(text(i)); };
  const auto id = [&](std::size_t i) { return identity(text(i)); };
  const Provenance reported = make_provenance(EvidenceKind::REPORTED, "worker " + std::to_string(s.worker.value()), 0);
  const std::string& op = p[0];

  if (op == "HELLO") {
    const WorkerId worker(id(1));
    if (s.open) reg.mark_worker_died(s.env.boot);
    s.worker = worker;
    s.env.boot = reg.adopt_worker(worker);
    s.open = true;
    return "BOOT=" + std::to_string(s.env.boot.value());
  }
  if (op == "PING") return "PONG";
  if (op == "QUERY") {
    RegistryQuery q; q.service_kind = word<ServiceKind>(text(1));
    const RegistryResult r = reg.query_and_account(q);
    std::string out = "RESULT_" + std::string(to_string(r.outcome));
    for (ServiceInstanceId found : r.selected) out += "," + std::to_string(found.value());
    return out;
  }
  if (!s.open) throw RegistryError(ErrorKind::STALE_BOOT, "NO_WORKER");

  AuthorityEnvelope env = s.env;
  if (op == "REG_RT") {
    RuntimeDescriptor rt; rt.runtime_id = RuntimeId(id(1)); rt.runtime_instance = RuntimeInstanceId(id(2));
    rt.generation = RuntimeGeneration(num(3)); rt.name = text(4); rt.family = text(5); rt.architecture = text(6);
    rt.kind = rt.family == "cuda" ? RuntimeKind::CUDA_RUNTIME : RuntimeKind::NATIVE_CPP;
    rt.version = SemanticVersion::parse("1.0.0").value();
    rt.api_version = ApiVersion(1,0); rt.abi_version = AbiVersion(1,0); rt.provenance = reported;
    reg.register_runtime(rt, env);
    return "OK";
  }
  if (op == "REG_SV") {
    ServiceDescriptor svc; svc.service_id = ServiceId(id(1)); svc.generation = ServiceGeneration(num(2));
    svc.kind = word<ServiceKind>(text(3)); svc.name = text(4); svc.version = SemanticVersion::parse("1.0.0").value();
    svc.api_version = ApiVersion(1,0); svc.abi_version = AbiVersion(1,0); svc.provenance = reported;
    if (p.size() > 5) svc.required_capabilities = {p[5] == "CUDA" ? CapabilityKind::CUDA_AVAILABLE : word<CapabilityKind>(p[5])};
    reg.register_service(svc, env);
    return "OK";
  }
  if (op == "REG_EP") {
    EndpointDescriptor ep; ep.endpoint_id = EndpointId(id(1)); ep.generation = EndpointGeneration(num(2));
    ep.port = static_cast<std::uint16_t>(number(text(3), 65535));
    if (ep.port == 0) throw RegistryError(ErrorKind::MALFORMED, "endpoint without a port");
    ep.protocol = ProtocolId(1); ep.locator.text = "127.0.0.1:" + std::to_string(ep.port); ep.transport = TransportKind::TCP;
    // Measured here: a connection to the endpoint is made, or it is not reachable.
    TcpSocket probe;
    const bool reached = tcp_connect(probe, ep.port);
    ep.health = reached ? Health::HEALTHY : Health::UNAVAILABLE;
    ep.reachability = reached ? Reachability::REACHABLE : Reachability::UNREACHABLE;
    ep.freshness = Freshness::CURRENT;
    ep.provenance = make_provenance(EvidenceKind::MEASURED, "loopback connection", 0);
    reg.register_endpoint(ep, env);
    return "OK";
  }
  if (op == "REG_CA") {
    CapabilityDescriptor c; c.capability_id = CapabilityId(id(1)); c.kind = word<CapabilityKind>(text(2));
    c.generation = CapabilityGeneration(1); c.version = SemanticVersion::parse("1.0.0").value();
    c.value = CapabilityValue::make_bool(true); c.freshness = Freshness::CURRENT; c.provenance = reported;
    reg.register_capability(c, env);
    return "OK";
  }
  if (op == "REG_IN") {
    ServiceInstance inst; inst.service_id = ServiceId(id(1)); inst.service_generation = ServiceGeneration(p.size() > 8 ? num(8) : 1);
    inst.instance_generation = ServiceInstanceGeneration(num(2)); inst.node = NodeId(num(3));
    inst.worker = s.worker; inst.boot = env.boot; inst.runtime_id = RuntimeId(id(4)); inst.runtime_instance = RuntimeInstanceId(id(5));
    inst.endpoints = {EndpointId(id(6))}; inst.capabilities = {CapabilityId(id(7))};
    // Health and readiness stay unknown until the worker reports them.
    inst.freshness = Freshness::CURRENT; inst.version = SemanticVersion::parse("1.0.0").value(); inst.provenance = reported;
    return "ID=" + std::to_string(reg.register_instance(inst, env).value());
  }
  if (op == "UH" || op == "UR" || op == "DEREG") {
    const ServiceInstanceId inst(id(1));
    env.service_instance_generation = ServiceInstanceGeneration(id(op == "DEREG" ? 2 : 3));
    if (op == "UH") reg.update_health(inst, word<Health>(text(2)), env);
    else if (op == "UR") reg.update_readiness(inst, word<Readiness>(text(2)), env);
    else reg.deregister(inst, env);
    return "OK";
  }
  if (op == "LEASE") {
    LeaseDescriptor lease; lease.service_instance = ServiceInstanceId(id(1)); lease.boot = env.boot;
    lease.renewal_policy = LeaseRenewalPolicy::CONNECTION; lease.provenance = reported;
    const LeaseId granted = reg.acquire_lease(lease, env);
    return "LEASE=" + std::to_string(granted.value());
  }
  if (op == "RENEW") {
    reg.renew_lease(LeaseId(id(1)), env);
    return "OK";
  }
  if (op == "INVALIDATE") {
    InvalidationRecord rec; rec.target_kind = text(1); rec.target_text = text(2); rec.generation = RecordGeneration(num(3));
    rec.reason = text(4); rec.provenance = reported;
    reg.invalidate(rec, env);
    return "OK";
  }
  if (op == "TOMBSTONE") {
    TombstoneRecord tomb; tomb.target_kind = text(1); tomb.target_text = text(2); tomb.generation_floor = RecordGeneration(num(3));
    tomb.reason = text(4); tomb.provenance = reported;
    return "TOMBSTONE=" + std::to_string(reg.create_tombstone(tomb, env).value());
  }
  if (op == "SAVE") {
    if (state.empty()) throw RegistryError(ErrorKind::MALFORMED, "the coordinator has no state file");
    save_registry(reg, state);
    return "OK";
  }
  throw RegistryError(ErrorKind::MALFORMED, "UNKNOWN_OP");
}

void serve(TcpSocket conn, Registry& reg, CoordinatorEpoch epoch, const std::string& state) {
  Session s; s.env.epoch = epoch;
  try {
    while (const std::optional<Frame> request = receive_frame(conn)) {
      Frame reply;
      std::string answer;
      try {
        const std::vector<std::string> p = split(std::string(request->payload.begin(), request->payload.end()), ',');
        answer = act(p, reg, s, state);
        reply.kind = p[0] == "QUERY" ? MessageKind::QUERY_RESULT : MessageKind::ACK;
      } catch (const std::exception& e) {
        reply.kind = MessageKind::ERROR;
        answer = std::string(e.what()).substr(0, 1024);
      }
      reply.payload.assign(answer.begin(), answer.end());
      if (!send_frame(conn, reply)) break;
    }
  } catch (const std::exception& e) {
    std::fprintf(stderr, "COORDINATOR: connection ended: %s\n", e.what());
  }
  if (s.open) reg.mark_worker_died(s.env.boot);
}

struct Connection {
  std::thread thread;
  std::atomic<bool> done{false};
};

}  // namespace

int main(int argc, char** argv) {
  std::uint16_t port = 41817;
  const std::string state = argc > 2 ? argv[2] : "";
  Registry reg;
  try {
    if (argc > 3) throw RegistryError(ErrorKind::MALFORMED, "too many arguments");
    if (argc > 1) port = static_cast<std::uint16_t>(number(argv[1], 65535));
    if (!state.empty() && std::filesystem::exists(state)) recover_registry(reg, state);
  } catch (const std::exception& e) {
    std::fprintf(stderr, "COORDINATOR: %s\nusage: runtime-registry-coordinator [port] [state file]\n", e.what());
    return 2;
  }
  TcpSocket::startup();
  TcpServer server;
  if (!server.listen(port)) { std::printf("COORDINATOR: cannot listen on port %u\n", port); TcpSocket::cleanup(); return 2; }
  reg.begin_coordinator_epoch();
  const CoordinatorEpoch epoch = reg.authority().epoch;
  std::printf("COORDINATOR: listening on 127.0.0.1:%u epoch=%llu\n", server.port(), (unsigned long long)epoch.value());
  std::fflush(stdout);
  std::list<Connection> connections;
  while (true) {
    TcpSocket conn = server.accept();
    if (!conn.valid()) break;
    for (auto it = connections.begin(); it != connections.end();) {
      if (it->done) { it->thread.join(); it = connections.erase(it); }
      else ++it;
    }
    Connection& c = connections.emplace_back();
    try {
      c.thread = std::thread([conn = std::move(conn), &c, &reg, &state, epoch]() mutable {
        serve(std::move(conn), reg, epoch, state);
        c.done = true;
      });
    } catch (const std::system_error& e) {
      std::fprintf(stderr, "COORDINATOR: connection refused: %s\n", e.what());
      connections.pop_back();
    }
  }
  for (Connection& c : connections) c.thread.join();
  TcpSocket::cleanup();
  return 0;
}
