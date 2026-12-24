// runtime-registry CLI. Commands work on the registry in a state file
// (--state) or, without one, on a synthetic demonstration registry.

#include "text.hpp"
#ifdef RUNTIMEREGISTRY_SYNTHETIC_SCENARIOS
#include "scenarios.hpp"
#endif
#include <runtimeregistry/registry.hpp>
#include <runtimeregistry/selection.hpp>
#include <runtimeregistry/persistence.hpp>
#include <runtimeregistry/tcp.hpp>
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <exception>
#include <filesystem>
#include <string>
#include <vector>

using namespace runtimeregistry;
using namespace rr_apps;

namespace {

constexpr const char* kUsage =
    "usage: runtime-registry [--state <file>] <command>\n"
    "  runtime-register <id> <generation> <kind> <name> <family> <architecture> <version>\n"
    "  service-register <id> <generation> <kind> <name> <version> <api> [required capability...]\n"
    "  endpoint-register <id> <generation> <port>      connects to the loopback port\n"
    "  capability-register <id> <generation> <kind> <true|false>\n"
    "  show | capabilities | history\n"
    "  discover [service kind] [required capability...]\n"
    "  health <instance> <value> | readiness <instance> <value> | reachability <endpoint> <value>\n"
    "  lease-renew <lease>\n"
    "  invalidate <target kind> <id> <generation> <reason>\n"
    "  tombstone <target kind> <id> <generation> <reason>\n"
    "  explain <instance>\n"
    "  simulate [scenario] | benchmark | save <file> | recover <file>\n";

struct Usage {};

unsigned long long n(std::uint64_t value) { return value; }

SemanticVersion version(const std::string& text) {
  const auto v = SemanticVersion::parse(text);
  if (!v) throw RegistryError(ErrorKind::MALFORMED, "malformed version: " + text);
  return *v;
}

void make_demo(Registry& reg, const AuthorityEnvelope& env) {
  const Provenance demo = make_provenance(EvidenceKind::SYNTHETIC, "demo", 0);
  RuntimeDescriptor rt; rt.runtime_id = RuntimeId(1); rt.runtime_instance = RuntimeInstanceId(1);
  rt.generation = RuntimeGeneration(1); rt.kind = RuntimeKind::SYNTHETIC_RUNTIME; rt.name = "native"; rt.family = "cpp";
  rt.version = version("1.0.0"); rt.api_version = ApiVersion(1,0); rt.abi_version = AbiVersion(1,0);
  rt.architecture = "x64"; rt.provenance = demo;
  reg.register_runtime(rt, env);
  ProtocolDescriptor pd; pd.protocol_id = ProtocolId(1); pd.name = "FRAMED"; pd.generation = ProtocolGeneration(1);
  pd.version = ProtocolVersion(1, 0); pd.framing = "FRAMED_CRC32"; pd.provenance = demo;
  reg.register_protocol(pd, env);
  ServiceDescriptor svc; svc.service_id = ServiceId(10); svc.kind = ServiceKind::MODEL_SERVER; svc.name = "inference";
  svc.generation = ServiceGeneration(1); svc.version = version("2.0.0");
  svc.api_version = ApiVersion(2,0); svc.abi_version = AbiVersion(1,0);
  svc.required_capabilities = {CapabilityKind::CUDA_AVAILABLE}; svc.provenance = demo;
  reg.register_service(svc, env);
  CapabilityDescriptor cap; cap.capability_id = CapabilityId(1); cap.kind = CapabilityKind::CUDA_AVAILABLE;
  cap.generation = CapabilityGeneration(1); cap.version = version("1.0.0");
  cap.value = CapabilityValue::make_bool(true); cap.freshness = Freshness::CURRENT; cap.provenance = demo;
  reg.register_capability(cap, env);
  EndpointDescriptor ep; ep.endpoint_id = EndpointId(1); ep.generation = EndpointGeneration(1); ep.protocol = ProtocolId(1);
  ep.locator.text = "127.0.0.1:31817"; ep.transport = TransportKind::SYNTHETIC_REMOTE; ep.port = 31817;
  ep.health = Health::HEALTHY; ep.reachability = Reachability::REACHABLE; ep.freshness = Freshness::CURRENT; ep.provenance = demo;
  reg.register_endpoint(ep, env);
  ServiceInstance inst; inst.service_id = svc.service_id; inst.service_generation = ServiceGeneration(1);
  inst.instance_generation = ServiceInstanceGeneration(1); inst.node = NodeId(1); inst.worker = WorkerId(1);
  inst.boot = env.boot; inst.runtime_id = rt.runtime_id; inst.runtime_instance = rt.runtime_instance;
  inst.endpoints = {ep.endpoint_id}; inst.protocols = {ProtocolId(1)}; inst.capabilities = {cap.capability_id};
  inst.health = Health::HEALTHY; inst.readiness = Readiness::READY; inst.freshness = Freshness::CURRENT;
  inst.reachability = Reachability::REACHABLE; inst.version = version("2.0.0"); inst.provenance = demo;
  LeaseDescriptor lease; lease.service_instance = reg.register_instance(inst, env); lease.boot = env.boot;
  lease.renewal_policy = LeaseRenewalPolicy::BOOT; lease.provenance = demo;
  reg.acquire_lease(lease, env);
}

// Every instance, former ones included, in the order of services and instances.
std::vector<const ServiceInstance*> instances(const Registry& reg) {
  std::vector<const ServiceInstance*> out;
  for (const auto& [service, ids] : reg.instance_index_by_service())
    for (ServiceInstanceId id : ids)
      if (const ServiceInstance* inst = reg.find_instance(id)) out.push_back(inst);
  std::sort(out.begin(), out.end(), [](const ServiceInstance* a, const ServiceInstance* b) {
    return a->service_id != b->service_id ? a->service_id < b->service_id : a->instance_id < b->instance_id;
  });
  return out;
}

void show_capabilities(const Registry& reg, const ServiceInstance& inst) {
  for (CapabilityId id : inst.capabilities)
    if (const CapabilityDescriptor* cap = reg.find_capability(id))
      std::printf("  capability=%s value=%s generation=%llu freshness=%s provenance=%s\n", to_string(cap->kind).data(), cap->value.render().c_str(),
                  n(cap->generation.value()), to_string(cap->freshness).data(), to_string(cap->provenance.kind).data());
}

void show(const Registry& reg, const ServiceInstance& inst) {
  std::printf("ServiceId=%llu ServiceInstanceId=%llu generation=%llu NodeId=%llu WorkerId=%llu WorkerBootId=%llu RuntimeId=%llu\n",
              n(inst.service_id.value()), n(inst.instance_id.value()), n(inst.instance_generation.value()), n(inst.node.value()),
              n(inst.worker.value()), n(inst.boot.value()), n(inst.runtime_id.value()));
  if (const ServiceDescriptor* svc = reg.find_service(inst.service_id))
    std::printf("  service=%s kind=%s version=%s api=%s abi=%s\n", svc->name.c_str(), to_string(svc->kind).data(), svc->version.str().c_str(),
                svc->api_version.str().c_str(), svc->abi_version.str().c_str());
  for (EndpointId id : inst.endpoints)
    if (const EndpointDescriptor* ep = reg.find_endpoint(id))
      std::printf("  endpoint=%s transport=%s reachability=%s provenance=%s\n", ep->locator.text.c_str(), to_string(ep->transport).data(),
                  to_string(ep->reachability).data(), to_string(ep->provenance.kind).data());
  for (ProtocolId id : inst.protocols) std::printf("  %s\n", reg.explain_protocol(inst.instance_id, id).c_str());
  show_capabilities(reg, inst);
  const LeaseDescriptor* lease = reg.find_lease(inst.lease);
  std::printf("  lifecycle=%s health=%s readiness=%s freshness=%s reachability=%s lease=%s authority=%s provenance=%s\n",
              to_string(inst.lifecycle).data(), to_string(inst.health).data(), to_string(inst.readiness).data(), to_string(inst.freshness).data(),
              to_string(inst.reachability).data(),
              lease ? (std::to_string(lease->lease_id.value()) + ":" + std::string(to_string(lease->state))).c_str() : "none",
              reg.authority().is_boot_live(inst.boot) ? "LIVE" : "NOT_LIVE", to_string(inst.provenance.kind).data());
}

int benchmark(const Registry& reg) {
  constexpr int kRounds = 1000;
  const auto timed = [](const auto& work) {
    const auto start = std::chrono::steady_clock::now();
    for (int i = 0; i < kRounds; ++i) if (!work()) return -1.0;
    return std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - start).count() / kRounds;
  };
  RegistryQuery q;
  const std::size_t expected = reg.query(q).ranked.size();
  const double query = timed([&] { return reg.query(q).ranked.size() == expected; });
  const std::vector<std::uint8_t> bytes = reg.serialize();
  const double recovery = timed([&] { Registry r; r.load_from(bytes); return r.check_invariants().empty(); });
  std::printf("instances=%lld serialized=%zu bytes query=%.2f us recovery=%.2f us digest=%s\n", (long long)reg.accounting().service_instances,
              bytes.size(), query, recovery, reg.semantic_digest().c_str());
  return query >= 0 && recovery >= 0 ? 0 : 1;
}

int simulate(const std::string& name) {
#ifdef RUNTIMEREGISTRY_SYNTHETIC_SCENARIOS
  int ran = 0, failed = 0;
  for (const auto& scenario : rr_scenarios::scenarios()) {
    if (name != "all" && name != scenario.name) continue;
    ++ran;
    bool ok = false;
    try { ok = scenario.run(); } catch (const std::exception& e) { std::printf("%s: %s\n", scenario.name, e.what()); }
    std::printf("[%s] %s provenance=SYNTHETIC\n", ok ? "PASS" : "FAIL", scenario.name);
    if (!ok) ++failed;
  }
  if (ran == 0) throw RegistryError(ErrorKind::MALFORMED, "no such scenario: " + name);
  std::printf("%d scenarios, %d failed\n", ran, failed);
  return failed == 0 ? 0 : 1;
#else
  throw RegistryError(ErrorKind::MALFORMED, "built without synthetic scenarios: " + name);
#endif
}

int run(std::vector<std::string> args) {
  std::string state;
  if (args.size() >= 2 && args[0] == "--state") { state = args[1]; args.erase(args.begin(), args.begin() + 2); }
  const std::string cmd = args.empty() ? "show" : args[0];
  // Between `least` and `most` arguments after the command.
  const auto takes = [&](std::size_t least, std::size_t most) {
    const std::size_t given = args.empty() ? 0 : args.size() - 1;
    if (given < least || given > most) throw Usage{};
  };
  constexpr std::size_t kAny = 64;
  if (cmd == "simulate") { takes(0, 1); return simulate(args.size() > 1 ? args[1] : "all"); }

  Registry reg;
  const bool registers = cmd.size() > 9 && cmd.compare(cmd.size() - 9, 9, "-register") == 0;
  if (cmd == "recover") { takes(1, 1); recover_registry(reg, args[1]); }
  else if (!state.empty() && (!registers || std::filesystem::exists(state))) recover_registry(reg, state);
  reg.begin_coordinator_epoch();
  AuthorityEnvelope env; env.epoch = reg.authority().epoch; env.boot = reg.adopt_worker(WorkerId(1));
  if (state.empty() && cmd != "recover") make_demo(reg, env);
  const Provenance reported = make_provenance(EvidenceKind::REPORTED, "command line", 0);
  bool changed = true;

  if (cmd == "runtime-register") {
    takes(7, 7);
    RuntimeDescriptor rt; rt.runtime_id = RuntimeId(identity(args[1])); rt.runtime_instance = RuntimeInstanceId(rt.runtime_id.value());
    rt.generation = RuntimeGeneration(identity(args[2])); rt.kind = word<RuntimeKind>(args[3]); rt.name = args[4]; rt.family = args[5];
    rt.architecture = args[6]; rt.version = version(args[7]); rt.provenance = reported;
    reg.register_runtime(rt, env);
    std::printf("%s\n", reg.explain_runtime(rt.runtime_id).c_str());
  } else if (cmd == "service-register") {
    takes(6, kAny);
    ServiceDescriptor svc; svc.service_id = ServiceId(identity(args[1])); svc.generation = ServiceGeneration(identity(args[2]));
    svc.kind = word<ServiceKind>(args[3]); svc.name = args[4]; svc.version = version(args[5]);
    const auto api = ApiVersion::parse(args[6]);
    if (!api) throw RegistryError(ErrorKind::MALFORMED, "malformed API version: " + args[6]);
    svc.api_version = *api; svc.abi_version = AbiVersion(1, 0); svc.provenance = reported;
    for (std::size_t i = 7; i < args.size(); ++i) svc.required_capabilities.push_back(word<CapabilityKind>(args[i]));
    reg.register_service(svc, env);
    std::printf("%s\n", reg.explain_service(svc.service_id).c_str());
  } else if (cmd == "endpoint-register") {
    takes(3, 3);
    EndpointDescriptor ep; ep.endpoint_id = EndpointId(identity(args[1])); ep.generation = EndpointGeneration(identity(args[2]));
    ep.port = static_cast<std::uint16_t>(number(args[3], 65535)); ep.protocol = ProtocolId(1); ep.transport = TransportKind::TCP;
    if (ep.port == 0) throw RegistryError(ErrorKind::MALFORMED, "endpoint without a port");
    ep.locator.text = "127.0.0.1:" + std::to_string(ep.port);
    TcpSocket::startup();
    bool reached = false;
    { TcpSocket probe; reached = tcp_connect(probe, ep.port); }
    TcpSocket::cleanup();
    ep.health = reached ? Health::HEALTHY : Health::UNAVAILABLE;
    ep.reachability = reached ? Reachability::REACHABLE : Reachability::UNREACHABLE;
    ep.freshness = Freshness::CURRENT; ep.provenance = make_provenance(EvidenceKind::MEASURED, "loopback connection", 0);
    reg.register_endpoint(ep, env);
    std::printf("%s\n", reg.explain_endpoint(ep.endpoint_id).c_str());
  } else if (cmd == "capability-register") {
    takes(4, 4);
    if (args[4] != "true" && args[4] != "false") throw Usage{};
    CapabilityDescriptor cap; cap.capability_id = CapabilityId(identity(args[1])); cap.generation = CapabilityGeneration(identity(args[2]));
    cap.kind = word<CapabilityKind>(args[3]); cap.value = CapabilityValue::make_bool(args[4] == "true"); cap.freshness = Freshness::CURRENT;
    cap.provenance = reported;
    reg.register_capability(cap, env);
    std::printf("%s\n", reg.explain_capability(cap.capability_id).c_str());
  } else if (cmd == "health" || cmd == "readiness") {
    takes(2, 2);
    const ServiceInstanceId id(identity(args[1]));
    if (cmd == "health") reg.update_health(id, word<Health>(args[2]), env);
    else reg.update_readiness(id, word<Readiness>(args[2]), env);
    show(reg, *reg.find_instance(id));
  } else if (cmd == "reachability") {
    takes(2, 2);
    const EndpointId id(identity(args[1]));
    reg.update_reachability(id, word<Reachability>(args[2]), env);
    std::printf("%s\n", reg.explain_endpoint(id).c_str());
  } else if (cmd == "lease-renew") {
    takes(1, 1);
    const LeaseId id(identity(args[1]));
    reg.renew_lease(id, env);
    std::printf("%s\n", reg.explain_lease(id).c_str());
  } else if (cmd == "invalidate") {
    takes(4, 4);
    InvalidationRecord rec; rec.target_kind = args[1]; rec.target_text = args[2]; rec.generation = RecordGeneration(number(args[3]));
    rec.reason = args[4]; rec.provenance = reported;
    reg.invalidate(rec, env);
    std::printf("invalidated %s %s through generation %s\n", args[1].c_str(), args[2].c_str(), args[3].c_str());
  } else if (cmd == "tombstone") {
    takes(4, 4);
    TombstoneRecord tomb; tomb.target_kind = args[1]; tomb.target_text = args[2]; tomb.generation_floor = RecordGeneration(number(args[3]));
    tomb.reason = args[4]; tomb.provenance = reported;
    reg.create_tombstone(tomb, env);
    std::printf("%s\n", reg.explain_tombstone(args[1], args[2]).c_str());
  } else {
    changed = false;
    if (cmd == "show" || cmd == "recover") {
      if (cmd == "show") takes(0, 0);
      const Accounting& a = reg.accounting();
      std::printf("services=%lld instances=%lld runtimes=%lld endpoints=%lld capabilities=%lld leases=%lld tombstones=%lld epoch=%llu digest=%s\n",
                  (long long)a.services, (long long)a.service_instances, (long long)a.runtimes, (long long)a.endpoints, (long long)a.capabilities,
                  (long long)a.leases, (long long)a.tombstones, n(reg.authority().epoch.value()), reg.semantic_digest().c_str());
      for (const ServiceInstance* inst : instances(reg)) show(reg, *inst);
      if (!reg.check_invariants().empty()) throw RegistryError(ErrorKind::INTERNAL, "registry invariants do not hold");
    } else if (cmd == "capabilities") {
      takes(0, 0);
      for (const ServiceInstance* inst : instances(reg)) { std::printf("ServiceInstanceId=%llu\n", n(inst->instance_id.value())); show_capabilities(reg, *inst); }
    } else if (cmd == "history") {
      takes(0, 0);
      for (const ServiceInstance* inst : instances(reg))
        std::printf("ServiceId=%llu ServiceInstanceId=%llu generation=%llu WorkerBootId=%llu lifecycle=%s\n", n(inst->service_id.value()),
                    n(inst->instance_id.value()), n(inst->instance_generation.value()), n(inst->boot.value()), to_string(inst->lifecycle).data());
    } else if (cmd == "discover") {
      takes(0, kAny);
      RegistryQuery q; q.required_readiness = Readiness::READY;
      q.service_kind = args.size() > 1 ? word<ServiceKind>(args[1]) : ServiceKind::UNKNOWN;
      for (std::size_t i = 2; i < args.size(); ++i) q.required_capabilities.push_back(word<CapabilityKind>(args[i]));
      const RegistryResult r = reg.query_and_account(q);
      std::printf("outcome=%s candidates=%zu\n", to_string(r.outcome).data(), r.ranked.size());
      for (const CandidateScore& cs : r.ranked) {
        std::printf("  %s instance=%llu total=%.1f", cs.rank == 0 ? "selected" : "candidate", n(cs.instance_id.value()), cs.total);
        for (const auto& [factor, value] : cs.factors) if (value != 0.0) std::printf(" %s=%.1f", to_string(factor).data(), value);
        std::printf("\n");
      }
      for (const CandidateRejection& rej : r.rejected)
        std::printf("  rejected instance=%llu reason=%s (%s)\n", n(rej.instance_id.value()), rej.reason.c_str(), rej.detail.c_str());
    } else if (cmd == "explain") {
      takes(1, 1);
      const ServiceInstanceId id(identity(args[1]));
      const ServiceInstance* inst = reg.find_instance(id);
      if (inst == nullptr) throw RegistryError(ErrorKind::UNKNOWN_IDENTITY, "no such instance");
      std::printf("%s\n%s\n%s\n%s\n%s\n", reg.explain_candidate(id).c_str(), reg.explain_readiness(id).c_str(), reg.explain_reachability(id).c_str(),
                  reg.explain_invalidation(id).c_str(), reg.explain_tombstone("ServiceId", std::to_string(inst->service_id.value())).c_str());
    } else if (cmd == "benchmark") {
      takes(0, 0);
      return benchmark(reg);
    } else if (cmd == "save") {
      takes(1, 1);
      save_registry(reg, args[1]);
      std::printf("saved %s digest=%s\n", args[1].c_str(), reg.semantic_digest().c_str());
    } else {
      throw Usage{};
    }
  }
  if (changed && !state.empty()) save_registry(reg, state);
  return 0;
}

}  // namespace

int main(int argc, char** argv) {
  int status = 2;
  try { status = run(std::vector<std::string>(argv + 1, argv + argc)); }
  catch (const Usage&) { std::fputs(kUsage, stderr); }
  catch (const std::exception& e) { std::fprintf(stderr, "error: %s\n", e.what()); status = 1; }
  return std::fflush(stdout) == 0 ? status : 1;
}
