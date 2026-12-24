#pragma once
// Deterministic distributed scenarios. Everything in them is SYNTHETIC; each one
// states what the registry has to answer and fails when it does not.

#include <runtimeregistry/registry.hpp>
#include <runtimeregistry/selection.hpp>

#include <cstdint>
#include <functional>
#include <initializer_list>
#include <string>
#include <utility>
#include <vector>

namespace rr_scenarios {
using namespace runtimeregistry;

struct World {
  Registry reg;
  AuthorityEnvelope env;
  Provenance synthetic = make_provenance(EvidenceKind::SYNTHETIC, "scenario", 0);

  World() {
    reg.begin_coordinator_epoch();
    env.epoch = reg.authority().epoch;
    env.boot = reg.adopt_worker(WorkerId(1));
    runtime(1);
    capability(1);
  }
  void runtime(std::uint64_t gen) {
    RuntimeDescriptor rt; rt.runtime_id = RuntimeId(1); rt.runtime_instance = RuntimeInstanceId(1); rt.generation = RuntimeGeneration(gen);
    rt.kind = RuntimeKind::SYNTHETIC_RUNTIME; rt.name = "runtime"; rt.family = "synthetic"; rt.architecture = "x64"; rt.provenance = synthetic;
    reg.register_runtime(rt, env);
  }
  void capability(std::uint64_t gen, Freshness fresh = Freshness::CURRENT) {
    CapabilityDescriptor c; c.capability_id = CapabilityId(1); c.kind = CapabilityKind::GENERIC_FEATURE; c.generation = CapabilityGeneration(gen);
    c.value = CapabilityValue::make_bool(true); c.freshness = fresh; c.provenance = synthetic;
    reg.register_capability(c, env);
  }
  void device(std::uint64_t gen) {
    DeviceDescriptor d; d.device_id = DeviceId(1); d.generation = DeviceGeneration(gen); d.name = "device"; d.freshness = Freshness::CURRENT;
    d.health = Health::HEALTHY; d.provenance = synthetic;
    reg.register_device(d, env);
  }
  void protocol(const ProtocolVersion& version) {
    ProtocolDescriptor p; p.protocol_id = ProtocolId(1); p.name = "protocol"; p.generation = ProtocolGeneration(1); p.version = version; p.provenance = synthetic;
    reg.register_protocol(p, env);
  }
  void service(std::uint64_t id, const ApiVersion& api = ApiVersion(1, 0), std::uint64_t gen = 1) {
    ServiceDescriptor s; s.service_id = ServiceId(id); s.kind = ServiceKind::MODEL_SERVER; s.name = "service"; s.generation = ServiceGeneration(gen);
    s.version = SemanticVersion::parse("1.0.0").value(); s.api_version = api; s.abi_version = AbiVersion(1, 0); s.provenance = synthetic;
    reg.register_service(s, env);
  }
  void endpoint(std::uint64_t id, std::uint64_t gen = 1, Reachability reach = Reachability::REACHABLE) {
    EndpointDescriptor e; e.endpoint_id = EndpointId(id); e.generation = EndpointGeneration(gen); e.protocol = ProtocolId(1);
    e.locator.text = "synthetic:" + std::to_string(id); e.transport = TransportKind::SYNTHETIC_REMOTE; e.health = Health::HEALTHY;
    e.reachability = reach; e.freshness = Freshness::CURRENT; e.provenance = synthetic;
    reg.register_endpoint(e, env);
  }
  // Instance `id` of service `id`, with an endpoint of its own.
  ServiceInstanceId instance(std::uint64_t id, std::uint64_t node = 1, std::uint64_t gen = 1, Readiness ready = Readiness::READY,
                             std::uint64_t service_gen = 1) {
    if (reg.find_endpoint(EndpointId(id)) == nullptr) endpoint(id);
    ServiceInstance i; i.service_id = ServiceId(id); i.service_generation = ServiceGeneration(service_gen);
    i.instance_generation = ServiceInstanceGeneration(gen); i.node = NodeId(node); i.worker = WorkerId(1); i.boot = env.boot;
    i.runtime_id = RuntimeId(1); i.runtime_instance = RuntimeInstanceId(1); i.endpoints = {EndpointId(id)}; i.protocols = {ProtocolId(1)};
    i.capabilities = {CapabilityId(1)}; i.health = Health::HEALTHY; i.readiness = ready; i.freshness = Freshness::CURRENT;
    i.reachability = Reachability::REACHABLE; i.version = SemanticVersion::parse("1.0.0").value(); i.provenance = synthetic;
    return reg.register_instance(i, env);
  }
  [[nodiscard]] RegistryQuery ready_query() const {
    RegistryQuery q; q.service_kind = ServiceKind::MODEL_SERVER; q.required_readiness = Readiness::READY;
    return q;
  }
  [[nodiscard]] QueryOutcome outcome() const { return reg.query(ready_query()).outcome; }
};

inline bool refused(ErrorKind kind, const std::function<void()>& act) {
  try { act(); } catch (const RegistryError& e) { return e.kind() == kind; }
  return false;
}
inline bool refused(const std::function<void()>& act) {
  try { act(); } catch (const RegistryError&) { return true; }
  return false;
}
inline bool all(std::initializer_list<bool> facts) {
  for (bool fact : facts) if (!fact) return false;
  return true;
}

struct Scenario {
  const char* name;
  bool (*run)();
};

inline const std::vector<Scenario>& scenarios() {
  static const std::vector<Scenario> list = {
      {"equivalent-services", [] {
         World w; w.service(1); w.service(2); w.instance(1, 1); w.instance(2, 2);
         const RegistryResult r = w.reg.query(w.ready_query());
         return r.outcome == QueryOutcome::FOUND_MULTIPLE && r.ranked.size() == 2;
       }},
      {"exact-vs-older-version", [] {
         World w; w.service(1, ApiVersion(2, 0)); w.service(2, ApiVersion(1, 9)); const auto exact = w.instance(1); w.instance(2);
         RegistryQuery q = w.ready_query(); q.has_minimum_api = true; q.minimum_api = ApiVersion(2, 0);
         const RegistryResult r = w.reg.query(q);
         return r.selected == std::vector<ServiceInstanceId>{exact} && r.rejected.size() == 1 &&
                r.rejected[0].category == RejectionCategory::BELOW_MIN_VERSION;
       }},
      {"protocol-downgrade", [] {
         World w; w.protocol(ProtocolVersion(2, 0)); w.service(1); w.instance(1);
         RegistryQuery q = w.ready_query(); q.protocol_requirement = ProtocolId(1); q.has_protocol_version = true; q.protocol_version = ProtocolVersion(2, 1);
         return w.reg.query(q).outcome == QueryOutcome::FOUND_COMPATIBLE;
       }},
      {"protocol-major-mismatch", [] {
         World w; w.protocol(ProtocolVersion(3, 0)); w.service(1); w.instance(1);
         RegistryQuery q = w.ready_query(); q.protocol_requirement = ProtocolId(1); q.has_protocol_version = true; q.protocol_version = ProtocolVersion(2, 0);
         const RegistryResult r = w.reg.query(q);
         return r.outcome == QueryOutcome::INCOMPATIBLE_ONLY && r.ranked.empty();
       }},
      {"missing-capability", [] {
         World w; w.service(1); w.instance(1);
         RegistryQuery q = w.ready_query(); q.required_capabilities = {CapabilityKind::COLLECTIVES};
         const RegistryResult r = w.reg.query(q);
         return r.rejected.size() == 1 && r.rejected[0].category == RejectionCategory::MISSING_CAPABILITY;
       }},
      {"healthy-but-unready", [] {
         World w; w.service(1); w.instance(1, 1, 1, Readiness::NOT_READY);
         return w.outcome() == QueryOutcome::UNREADY_ONLY;
       }},
      {"ready-but-unreachable", [] {
         World w; w.service(1); w.endpoint(1, 1, Reachability::UNREACHABLE); w.instance(1);
         return w.outcome() == QueryOutcome::UNREACHABLE_ONLY;
       }},
      {"stale-and-fresh-lease", [] {
         World w; w.service(1);
         LeaseDescriptor l; l.service_instance = w.instance(1); l.boot = w.env.boot; l.renewal_policy = LeaseRenewalPolicy::BOOT;
         const LeaseId lease = w.reg.acquire_lease(l, w.env);
         const bool fresh = w.outcome() == QueryOutcome::FOUND_EXACT;
         w.reg.expire_lease(lease, w.env);
         const bool stale = w.outcome() == QueryOutcome::STALE_ONLY;
         w.reg.renew_lease(lease, w.env);
         return all({fresh, stale, w.outcome() == QueryOutcome::FOUND_EXACT});
       }},
      {"worker-restart", [] {
         World w; w.service(1); const auto old = w.instance(1, 1, 7);
         const AuthorityEnvelope before = w.env;
         w.env.boot = w.reg.adopt_worker(WorkerId(1));
         const bool stale = w.outcome() == QueryOutcome::STALE_ONLY;
         const bool fenced = refused(ErrorKind::STALE_BOOT, [&] { w.reg.update_health(old, Health::HEALTHY, before); });
         w.endpoint(1, 2);
         w.instance(1, 1, 1);  // the generation of the dead incarnation does not count
         return all({stale, fenced, w.outcome() == QueryOutcome::FOUND_EXACT});
       }},
      {"service-generation", [] {
         World w; w.service(1); w.instance(1); w.service(1, ApiVersion(2, 0), 2);
         const bool stale = w.outcome() == QueryOutcome::STALE_ONLY;
         w.instance(1, 1, 2, Readiness::READY, 2);
         return all({stale, w.outcome() == QueryOutcome::FOUND_EXACT, refused(ErrorKind::STALE_SERVICE_GENERATION, [&] { w.service(1); })});
       }},
      {"runtime-generation", [] {
         World w; w.runtime(2);
         return refused(ErrorKind::STALE_RUNTIME_GENERATION, [&] { w.runtime(1); }) &&
                w.reg.find_runtime(RuntimeId(1))->generation == RuntimeGeneration(2);
       }},
      {"endpoint-generation", [] {
         World w; w.service(1); w.instance(1); w.endpoint(1, 2, Reachability::UNREACHABLE);
         return w.outcome() == QueryOutcome::UNREACHABLE_ONLY && refused(ErrorKind::STALE_ENDPOINT_GENERATION, [&] { w.endpoint(1, 1); });
       }},
      {"device-generation", [] {
         World w; w.device(1); w.device(2);
         return refused([&] { w.device(1); });
       }},
      {"capability-generation", [] {
         World w; w.service(1); w.instance(1); w.capability(2);
         RegistryQuery q = w.ready_query(); q.required_capabilities = {CapabilityKind::GENERIC_FEATURE};
         return w.reg.query(q).outcome == QueryOutcome::FOUND_EXACT && refused(ErrorKind::STALE_CAPABILITY_GENERATION, [&] { w.capability(1); });
       }},
      {"stale-health-and-readiness", [] {
         World w; w.service(1); w.instance(1); const auto current = w.instance(1, 1, 2);
         AuthorityEnvelope old = w.env; old.service_instance_generation = ServiceInstanceGeneration(1);
         return all({refused(ErrorKind::STALE_HEALTH, [&] { w.reg.update_health(current, Health::UNHEALTHY, old); }),
                     refused(ErrorKind::STALE_READINESS, [&] { w.reg.update_readiness(current, Readiness::NOT_READY, old); }),
                     w.outcome() == QueryOutcome::FOUND_EXACT});
       }},
      {"tombstone-resurrection", [] {
         World w; w.service(1); w.instance(1);
         TombstoneRecord t; t.target_kind = "ServiceId"; t.target_text = "1"; t.generation_floor = RecordGeneration(3); t.reason = "retired"; t.provenance = w.synthetic;
         w.reg.create_tombstone(t, w.env);
         return w.outcome() == QueryOutcome::STALE_ONLY && refused(ErrorKind::TOMBSTONE_RESURRECTION, [&] { w.instance(1, 1, 2); });
       }},
      {"exact-far-vs-compatible-local", [] {
         World w; w.service(1, ApiVersion(2, 1)); w.service(2, ApiVersion(2, 0)); w.instance(1, 1); const auto exact = w.instance(2, 2);
         RegistryQuery q = w.ready_query(); q.has_minimum_api = true; q.minimum_api = ApiVersion(2, 0); q.preferred_node = NodeId(1);
         const RegistryResult r = w.reg.query(q);
         return r.ranked.size() == 2 && r.ranked[0].instance_id == exact;
       }},
      {"tie-break", [] {
         World w; w.service(1); w.service(2); const auto first = w.instance(1); const auto second = w.instance(2);
         const std::vector<ServiceInstanceId> expected{first, second};
         return first < second && w.reg.query(w.ready_query()).selected == expected && w.reg.query(w.ready_query()).selected == expected;
       }},
      {"unknown-stays-unknown", [] {
         World a; a.service(1); a.instance(1); a.capability(2, Freshness::UNKNOWN);
         RegistryQuery q = a.ready_query(); q.required_capabilities = {CapabilityKind::GENERIC_FEATURE};
         World b; b.service(1); b.instance(1, 1, 1, Readiness::UNKNOWN);
         World c; c.service(1); c.endpoint(1, 1, Reachability::UNKNOWN); c.instance(1);
         return all({a.reg.query(q).outcome == QueryOutcome::INSUFFICIENT_EVIDENCE, b.outcome() == QueryOutcome::UNREADY_ONLY,
                     c.outcome() == QueryOutcome::UNREACHABLE_ONLY});
       }},
      {"policy-preference", [] {
         World w; w.service(1, ApiVersion(1, 0)); w.service(2, ApiVersion(1, 1)); w.service(3, ApiVersion(2, 0));
         w.instance(1); w.instance(2); w.instance(3);
         const auto found = [&](VersionPolicy policy) {
           RegistryQuery q = w.ready_query(); q.has_minimum_api = true; q.minimum_api = ApiVersion(1, 0); q.version_policy = policy;
           return w.reg.query(q).ranked.size();
         };
         return all({found(VersionPolicy::PREFER_RECENT) == 3, found(VersionPolicy::MINIMUM) == 3,
                     found(VersionPolicy::COMPATIBLE_MAJOR) == 2, found(VersionPolicy::EXACT) == 1});
       }},
  };
  return list;
}

}  // namespace rr_scenarios
