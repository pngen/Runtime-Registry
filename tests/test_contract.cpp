// The registry's contract, one case each. `--only <case>` runs one of them.
#include <runtimeregistry/crc32.hpp>
#include <runtimeregistry/registry.hpp>
#include <runtimeregistry/selection.hpp>
#include <runtimeregistry/sha256.hpp>
#include <runtimeregistry/tcp.hpp>
#include "test_util.hpp"
#include <algorithm>
#include <cstring>
#include <limits>
#include <string>
#include <string_view>
#include <vector>
using namespace runtimeregistry;

namespace {

struct World {
  Registry reg;
  AuthorityEnvelope env;

  explicit World(RegistryOptions options = {}) : reg(options) {
    reg.begin_coordinator_epoch();
    env = worker(1);
    runtime(1, 1);
    capability(1);
  }
  AuthorityEnvelope worker(std::uint64_t id) {
    AuthorityEnvelope e; e.epoch = reg.authority().epoch; e.boot = reg.adopt_worker(WorkerId(id));
    return e;
  }
  static Provenance said() { return make_provenance(EvidenceKind::REPORTED, "test", 0); }
  RuntimeDescriptor runtime_record(std::uint64_t instance, std::uint64_t gen) const {
    RuntimeDescriptor rt; rt.runtime_id = RuntimeId(1); rt.runtime_instance = RuntimeInstanceId(instance); rt.generation = RuntimeGeneration(gen);
    rt.kind = RuntimeKind::NATIVE_CPP; rt.name = "rt" + std::to_string(instance); rt.family = "cpp"; rt.architecture = "x64"; rt.provenance = said();
    return rt;
  }
  void runtime(std::uint64_t instance, std::uint64_t gen) { reg.register_runtime(runtime_record(instance, gen), env); }
  void capability(std::uint64_t gen, Freshness fresh = Freshness::CURRENT, bool value = true) {
    CapabilityDescriptor c; c.capability_id = CapabilityId(1); c.kind = CapabilityKind::CUDA_AVAILABLE; c.generation = CapabilityGeneration(gen);
    c.value = CapabilityValue::make_bool(value); c.freshness = fresh; c.provenance = said();
    reg.register_capability(c, env);
  }
  ServiceDescriptor service_record(std::uint64_t id, std::uint64_t gen = 1) const {
    ServiceDescriptor s; s.service_id = ServiceId(id); s.kind = ServiceKind::MODEL_SERVER; s.name = "svc"; s.generation = ServiceGeneration(gen);
    s.version = SemanticVersion::parse("1.0.0").value(); s.api_version = ApiVersion(1, 0); s.abi_version = AbiVersion(1, 0); s.provenance = said();
    return s;
  }
  void service(std::uint64_t id, const char* version = "1.0.0", const ApiVersion& api = ApiVersion(1, 0)) {
    ServiceDescriptor s = service_record(id); s.version = SemanticVersion::parse(version).value(); s.api_version = api;
    reg.register_service(s, env);
  }
  EndpointDescriptor endpoint_record(std::uint64_t id, std::uint64_t gen = 1, Reachability reach = Reachability::REACHABLE,
                                     Health health = Health::HEALTHY) const {
    EndpointDescriptor e; e.endpoint_id = EndpointId(id); e.generation = EndpointGeneration(gen); e.protocol = ProtocolId(1);
    e.locator.text = "127.0.0.1:3000"; e.transport = TransportKind::TCP; e.port = 3000; e.health = health; e.reachability = reach;
    e.freshness = Freshness::CURRENT; e.provenance = make_provenance(EvidenceKind::MEASURED, "probe", 0);
    return e;
  }
  void endpoint(std::uint64_t id, std::uint64_t gen = 1, Reachability reach = Reachability::REACHABLE, Health health = Health::HEALTHY) {
    reg.register_endpoint(endpoint_record(id, gen, reach, health), env);
  }
  // Instance of service `id` on endpoint `id`.
  ServiceInstance record(std::uint64_t id, std::uint64_t gen = 1) const {
    ServiceInstance i; i.service_id = ServiceId(id); i.service_generation = ServiceGeneration(1); i.instance_generation = ServiceInstanceGeneration(gen);
    i.node = NodeId(1); i.worker = WorkerId(1); i.boot = env.boot; i.runtime_id = RuntimeId(1); i.runtime_instance = RuntimeInstanceId(1);
    i.endpoints = {EndpointId(id)}; i.protocols = {ProtocolId(1)}; i.capabilities = {CapabilityId(1)}; i.health = Health::HEALTHY;
    i.readiness = Readiness::READY; i.freshness = Freshness::CURRENT; i.reachability = Reachability::REACHABLE;
    i.version = SemanticVersion::parse("1.0.0").value(); i.provenance = said();
    return i;
  }
  ServiceInstanceId add(const ServiceInstance& i) { return reg.register_instance(i, env); }
  // A service with an available instance.
  ServiceInstanceId served(std::uint64_t id, const char* version = "1.0.0", const ApiVersion& api = ApiVersion(1, 0)) {
    service(id, version, api); endpoint(id);
    return add(record(id));
  }
  LeaseId lease(ServiceInstanceId holder, std::int64_t expires = 0) {
    LeaseDescriptor l; l.service_instance = holder; l.boot = env.boot; l.state = LeaseState::ACTIVE; l.expires_ms = expires;
    l.renewal_policy = LeaseRenewalPolicy::BOOT; l.provenance = said();
    return reg.acquire_lease(l, env);
  }
  void tombstone(const char* kind, const std::string& id, std::uint64_t floor, std::uint64_t tombstone_id = 0) {
    TombstoneRecord t; t.tombstone_id = TombstoneId(tombstone_id); t.target_kind = kind; t.target_text = id; t.generation_floor = RecordGeneration(floor);
    t.epoch = env.epoch; t.boot = env.boot; t.reason = "retired"; t.provenance = said();
    reg.create_tombstone(t, env);
  }
  void invalidate(const char* kind, const std::string& id, std::uint64_t through) {
    InvalidationRecord r; r.target_kind = kind; r.target_text = id; r.generation = RecordGeneration(through); r.epoch = env.epoch; r.boot = env.boot;
    r.reason = "wrong"; r.provenance = said();
    reg.invalidate(r, env);
  }
  void protocol(const ProtocolVersion& version, const ProtocolVersion& lowest = {}) {
    ProtocolDescriptor p; p.protocol_id = ProtocolId(1); p.name = "p"; p.generation = ProtocolGeneration(1); p.version = version;
    p.compatibility_min = lowest; p.provenance = said();
    reg.register_protocol(p, env);
  }
  Lifecycle state(ServiceInstanceId id) const { return reg.find_instance(id)->lifecycle; }
  static RegistryQuery any() { RegistryQuery q; q.service_kind = ServiceKind::MODEL_SERVER; return q; }
  QueryOutcome outcome() const { return reg.query(any()).outcome; }
};

template <typename Fn>
bool refused(Fn&& act) {
  try { act(); } catch (const RegistryError&) { return true; }
  return false;
}
std::string text(ServiceInstanceId id) { return std::to_string(id.value()); }

// ---- lifecycle and authority ----------------------------------------------
void superseded_instance_stays_superseded() {
  World w; const auto old = w.served(1); w.add(w.record(1, 2));
  CHECK(refused([&] { w.reg.update_health(old, Health::HEALTHY, w.env); }));
  CHECK(refused([&] { w.reg.update_readiness(old, Readiness::READY, w.env); }));
  CHECK(w.state(old) == Lifecycle::SUPERSEDED);
  CHECK(w.reg.query(World::any()).ranked.size() == 1);
}
void deregistered_instance_stays_retired() {
  World w; const auto id = w.served(1);
  w.reg.deregister(id, w.env);
  CHECK(refused([&] { w.reg.update_health(id, Health::HEALTHY, w.env); }));
  CHECK(w.state(id) == Lifecycle::RETIRED);
  CHECK(w.reg.find_endpoint(EndpointId(1))->service_instance == ServiceInstanceId{});
}
void only_the_owner_updates_an_instance() {
  World w; const auto id = w.served(1); const AuthorityEnvelope other = w.worker(2);
  CHECK_THROWS(w.reg.update_health(id, Health::UNHEALTHY, other), RegistryError, ErrorKind::STALE_BOOT);
  CHECK_THROWS(w.reg.update_reachability(EndpointId(1), Reachability::UNREACHABLE, other), RegistryError, ErrorKind::STALE_BOOT);
  CHECK_THROWS(w.reg.deregister(id, other), RegistryError, ErrorKind::STALE_BOOT);
  CHECK(w.state(id) == Lifecycle::AVAILABLE);
}
void instance_names_its_own_incarnation() {
  World w; w.service(1); w.endpoint(1); const AuthorityEnvelope other = w.worker(2);
  CHECK_THROWS(w.reg.register_instance(w.record(1), other), RegistryError, ErrorKind::STALE_BOOT);
}
void instance_belongs_to_the_current_service() {
  World w; w.service(1); w.endpoint(1);
  ServiceInstance i = w.record(1); i.service_generation = ServiceGeneration(5);
  CHECK_THROWS(w.add(i), RegistryError, ErrorKind::STALE_SERVICE_GENERATION);
}
void instance_refers_to_registered_parts() {
  World w; w.service(1); w.endpoint(1);
  ServiceInstance i = w.record(1); i.runtime_instance = RuntimeInstanceId(77);
  CHECK_THROWS(w.add(i), RegistryError, ErrorKind::UNKNOWN_IDENTITY);
  i = w.record(1); i.capabilities.push_back(CapabilityId(77));
  CHECK_THROWS(w.add(i), RegistryError, ErrorKind::UNKNOWN_IDENTITY);
}
void instance_id_is_not_taken_over() {
  World w; const auto first = w.served(1); w.service(2); w.endpoint(2);
  ServiceInstance i = w.record(2); i.instance_id = first;
  CHECK_THROWS(w.add(i), RegistryError, ErrorKind::DUPLICATE_CONFLICT);
  CHECK(w.reg.find_instance(first)->service_id == ServiceId(1));
}
void dead_incarnation_does_not_fence_the_next() {
  World w; w.service(1); w.endpoint(1); w.add(w.record(1, 10));
  w.env = w.worker(1);
  const auto fresh = w.add(w.record(1, 1));
  w.reg.update_reachability(EndpointId(1), Reachability::REACHABLE, w.env);
  CHECK(w.state(fresh) == Lifecycle::AVAILABLE);
}
void new_service_contract_ends_old_instances() {
  World w; const auto id = w.served(1);
  w.reg.register_service(w.service_record(1, 2), w.env);
  CHECK(w.state(id) == Lifecycle::STALE);
  CHECK(w.outcome() == QueryOutcome::STALE_ONLY);
}

void contract_outlives_the_incarnation() {
  World w; w.service(1);
  w.env = w.worker(1);
  CHECK_THROWS(w.service(1, "3.0.0"), RegistryError, ErrorKind::STALE_SERVICE_GENERATION);
  Registry r; r.load_from(w.reg.serialize()); r.begin_coordinator_epoch();
  AuthorityEnvelope env; env.epoch = r.authority().epoch; env.boot = r.adopt_worker(WorkerId(2));
  ServiceDescriptor other = w.service_record(1); other.name = "other";
  CHECK_THROWS(r.register_service(other, env), RegistryError, ErrorKind::STALE_SERVICE_GENERATION);
}

// ---- what an instance is made of ------------------------------------------
void own_health_outlives_an_endpoint_failure() {
  World w; w.service(1); w.endpoint(1, 1, Reachability::REACHABLE, Health::DEGRADED); const auto id = w.add(w.record(1));
  CHECK(w.state(id) == Lifecycle::DEGRADED);
  CHECK(w.reg.find_instance(id)->health == Health::HEALTHY);
  w.endpoint(1, 2);
  CHECK(w.state(id) == Lifecycle::AVAILABLE);
}
void instance_reachability_report_counts() {
  World w; const auto id = w.served(1);
  w.reg.update_instance_reachability(id, Reachability::UNREACHABLE, w.env);
  w.reg.update_health(id, Health::HEALTHY, w.env);
  CHECK(w.state(id) == Lifecycle::UNREACHABLE);
}
void binding_is_no_evidence_of_reachability() {
  World w; w.served(1); w.reg.update_reachability(EndpointId(1), Reachability::UNREACHABLE, w.env);
  const auto next = w.add(w.record(1, 2));
  CHECK(w.reg.find_endpoint(EndpointId(1))->reachability == Reachability::UNREACHABLE);
  CHECK(w.state(next) == Lifecycle::UNREACHABLE);
}
void endpoint_update_reaches_its_instance() {
  World w; const auto id = w.served(1);
  w.endpoint(1, 2, Reachability::UNREACHABLE);
  CHECK(w.reg.find_endpoint(EndpointId(1))->service_instance == id);
  CHECK(w.state(id) == Lifecycle::UNREACHABLE);
}
void capability_update_reaches_its_instance() {
  World w; ServiceDescriptor s = w.service_record(1); s.required_capabilities = {CapabilityKind::CUDA_AVAILABLE};
  w.reg.register_service(s, w.env); w.endpoint(1); const auto id = w.add(w.record(1));
  CHECK(w.state(id) == Lifecycle::AVAILABLE);
  w.capability(2, Freshness::STALE);
  CHECK(w.state(id) == Lifecycle::UNREADY);
}
void newest_runtime_instance_stands_for_the_runtime() {
  World w; w.runtime(1, 2);
  CHECK(w.reg.find_runtime(RuntimeId(1))->generation == RuntimeGeneration(2));
  w.runtime(2, 1);
  CHECK(w.reg.find_runtime(RuntimeId(1))->runtime_instance == RuntimeInstanceId(1));
}
void build_metadata_is_content() {
  World w; w.service(1, "1.0.0+a");
  CHECK_THROWS(w.service(1, "1.0.0+b"), RegistryError, ErrorKind::STALE_SERVICE_GENERATION);
}

// ---- tombstones and invalidation ------------------------------------------
void tombstone_ends_what_it_covers() {
  World w; const auto id = w.served(1);
  w.tombstone("ServiceId", "1", 9);
  CHECK(w.state(id) == Lifecycle::TOMBSTONED);
  CHECK(w.reg.query(World::any()).ranked.empty());
  CHECK_THROWS(w.add(w.record(1, 2)), RegistryError, ErrorKind::TOMBSTONE_RESURRECTION);
}
void every_tombstone_kind_is_enforced() {
  for (const char* kind : {"WorkerId", "NodeId", "RuntimeId", "ProtocolId"}) {
    World w; w.service(1); w.endpoint(1); w.tombstone(kind, "1", 9);
    CHECK_THROWS(w.add(w.record(1)), RegistryError, ErrorKind::TOMBSTONE_RESURRECTION);
  }
  World w; w.tombstone("NodeId", "5", 3);
  NodeDescriptor n; n.node_id = NodeId(5); n.generation = NodeGeneration(1);
  CHECK_THROWS(w.reg.register_node(n, w.env), RegistryError, ErrorKind::TOMBSTONE_RESURRECTION);
}
void tombstone_covers_existing_records() {
  World w; w.served(1); w.tombstone("EndpointId", "1", 9);
  CHECK_THROWS(w.endpoint(1, 2), RegistryError, ErrorKind::TOMBSTONE_RESURRECTION);
  CHECK(w.reg.query(World::any()).ranked.empty());
}
void tombstones_are_well_formed_and_final() {
  World w; w.service(1);
  CHECK(refused([&] { w.tombstone("NoSuchKind", "1", 1); }));
  CHECK(refused([&] { w.tombstone("ServiceId", "", 1); }));
  w.tombstone("ServiceId", "1", 9, 40);
  CHECK(refused([&] { w.tombstone("ServiceId", "2", 1, 40); }));
  CHECK(refused([&] { w.add(w.record(1)); }));
}
void invalidation_takes_effect() {
  World w; const auto id = w.served(1);
  w.invalidate("ServiceInstanceId", text(id), 1);
  CHECK(w.state(id) == Lifecycle::INVALIDATED);
  CHECK(w.reg.query(World::any()).ranked.empty());
}
void stale_invalidation_is_refused() {
  World w; w.service(1); w.endpoint(1); const auto id = w.add(w.record(1, 5));
  CHECK_THROWS(w.invalidate("ServiceInstanceId", text(id), 4), RegistryError, ErrorKind::STALE_INVALIDATION);
  CHECK(refused([&] { w.invalidate("ServiceInstanceId", "999", 4); }));
  CHECK(w.state(id) == Lifecycle::AVAILABLE);
}

// ---- leases ----------------------------------------------------------------
void lease_ends_at_its_time() {
  World w; const auto id = w.served(1); w.lease(id, 1);
  CHECK(w.outcome() == QueryOutcome::STALE_ONLY);
}
void expired_lease_ends_availability() {
  World w; const auto id = w.served(1); const LeaseId lease = w.lease(id);
  CHECK(w.state(id) == Lifecycle::AVAILABLE);
  w.reg.expire_lease(lease, w.env);
  CHECK(w.state(id) == Lifecycle::STALE);
  w.reg.renew_lease(lease, w.env);
  CHECK(w.state(id) == Lifecycle::AVAILABLE);
}
void revoked_lease_is_not_renewed() {
  World w; const LeaseId lease = w.lease(ServiceInstanceId{});
  w.reg.expire_lease(lease, w.env); w.reg.revoke_lease(lease, w.env);
  CHECK_THROWS(w.reg.renew_lease(lease, w.env), RegistryError, ErrorKind::STALE_RENEWAL);
}
void lease_belongs_to_its_incarnation() {
  World w; const LeaseId lease = w.lease(ServiceInstanceId{}); const AuthorityEnvelope other = w.worker(2);
  CHECK_THROWS(w.reg.renew_lease(lease, other), RegistryError, ErrorKind::STALE_BOOT);
  w.reg.mark_worker_died(w.env.boot);
  CHECK(w.reg.find_lease(lease)->state == LeaseState::EXPIRED);
}
void renewal_extends_the_lease() {
  World w; LeaseDescriptor l; l.boot = w.env.boot; l.state = LeaseState::ACTIVE; l.expires_ms = 1; l.renew_interval_ms = 60000; l.provenance = World::said();
  const LeaseId lease = w.reg.acquire_lease(l, w.env);
  w.reg.renew_lease(lease, w.env);
  CHECK(w.reg.find_lease(lease)->expires_ms > 60000);
}

// ---- totals and history ----------------------------------------------------
void totals_follow_the_instances() {
  World w; const auto id = w.served(1);
  w.reg.update_health(id, Health::DEGRADED, w.env);
  CHECK(w.reg.accounting().available_instances == 0 && w.reg.accounting().degraded_instances == 1);
  w.reg.update_health(id, Health::HEALTHY, w.env);
  CHECK(w.reg.accounting().available_instances == 1 && w.reg.accounting().degraded_instances == 0);
  CHECK(w.reg.accounting().worker_restarts == 0);
}
void refusals_are_counted() {
  World w; AuthorityEnvelope old = w.env; old.boot = WorkerBootId(1);
  const auto before = w.reg.accounting().stale_mutation_rejections;
  CHECK(refused([&] { w.reg.register_runtime(w.runtime_record(1, 3), old); }));
  CHECK(w.reg.accounting().stale_mutation_rejections == before + 1);
}
void history_is_bounded() {
  RegistryOptions few; few.max_history_per_identity = 2;
  World a(few), b;
  for (std::uint64_t gen = 1; gen <= 40; ++gen) { a.endpoint(1, gen); b.endpoint(1, gen); }
  CHECK(a.reg.serialize().size() < b.reg.serialize().size());
}

// ---- discovery -------------------------------------------------------------
void incompatible_protocol_is_not_ranked() {
  World w; w.protocol(ProtocolVersion(3, 0)); w.served(1);
  RegistryQuery q = World::any(); q.protocol_requirement = ProtocolId(1); q.has_protocol_version = true; q.protocol_version = ProtocolVersion(2, 0);
  const RegistryResult r = w.reg.query(q);
  CHECK(r.ranked.empty());
  CHECK(r.outcome == QueryOutcome::INCOMPATIBLE_ONLY);
}
void required_protocol_is_offered() {
  World w; w.served(1);
  RegistryQuery q = World::any(); q.protocol_requirement = ProtocolId(9);
  CHECK(w.reg.query(q).ranked.empty());
}
void compatibility_range_decides() {
  World w; w.protocol(ProtocolVersion(2, 5), ProtocolVersion(2, 3)); w.served(1);
  RegistryQuery q = World::any(); q.protocol_requirement = ProtocolId(1); q.has_protocol_version = true;
  q.protocol_version = ProtocolVersion(2, 4);
  CHECK(w.reg.query(q).outcome == QueryOutcome::FOUND_COMPATIBLE);
  q.protocol_version = ProtocolVersion(2, 2);
  CHECK(w.reg.query(q).ranked.empty());
}
void unknown_runtime_satisfies_no_filter() {
  World w; w.service(1); w.endpoint(1); ServiceInstance i = w.record(1); i.runtime_id = RuntimeId{}; i.runtime_instance = RuntimeInstanceId{}; w.add(i);
  RegistryQuery q = World::any(); q.architecture = "sm_120";
  CHECK(w.reg.query(q).ranked.empty());
  q = World::any(); q.runtime_kind = RuntimeKind::CUDA_RUNTIME;
  CHECK(w.reg.query(q).ranked.empty());
}
void required_backend_is_provided() {
  World w; w.served(1);
  RegistryQuery q = World::any(); q.backend_requirement = BackendKind::CUDA;
  CHECK(w.reg.query(q).ranked.empty());
  BackendDescriptor b; b.backend_id = BackendId(1); b.kind = BackendKind::CUDA; b.generation = BackendGeneration(1);
  b.runtime_binding = RuntimeInstanceId(1); b.health = Health::HEALTHY; b.freshness = Freshness::CURRENT; b.provenance = World::said();
  w.reg.register_backend(b, w.env);
  CHECK(w.reg.query(q).ranked.size() == 1);
}
void version_policy_decides() {
  World w; w.served(1, "1.0.0", ApiVersion(1, 0)); w.served(2, "1.0.0", ApiVersion(1, 4)); w.served(3, "1.0.0", ApiVersion(2, 0));
  RegistryQuery q = World::any(); q.has_minimum_api = true; q.minimum_api = ApiVersion(1, 0);
  q.version_policy = VersionPolicy::EXACT; CHECK(w.reg.query(q).ranked.size() == 1);
  q.version_policy = VersionPolicy::COMPATIBLE_MAJOR; CHECK(w.reg.query(q).ranked.size() == 2);
  q.version_policy = VersionPolicy::MINIMUM; CHECK(w.reg.query(q).ranked.size() == 3);
}
void partially_ready_is_not_ready() {
  World w; w.service(1); w.endpoint(1); ServiceInstance i = w.record(1); i.readiness = Readiness::PARTIALLY_READY; w.add(i);
  RegistryQuery q = World::any(); q.required_readiness = Readiness::READY;
  CHECK(w.reg.query(q).outcome == QueryOutcome::UNREADY_ONLY);
}
void absent_capability_satisfies_nothing() {
  World w; w.capability(2, Freshness::CURRENT, false); w.served(1);
  RegistryQuery q = World::any(); q.required_capabilities = {CapabilityKind::CUDA_AVAILABLE};
  CHECK(w.reg.query(q).ranked.empty());
}
void other_kinds_are_not_found() {
  World w; w.served(1);
  RegistryQuery q; q.service_kind = ServiceKind::SCHEDULER;
  CHECK(w.reg.query(q).outcome == QueryOutcome::NOT_FOUND);
}
void mixed_reasons_are_not_only_one() {
  World w; w.service(1); w.endpoint(1); w.service(2); w.endpoint(2, 1, Reachability::UNREACHABLE);
  ServiceInstance i = w.record(1); i.readiness = Readiness::NOT_READY; w.add(i); w.add(w.record(2));
  RegistryQuery q = World::any(); q.required_readiness = Readiness::READY;
  const QueryOutcome o = w.reg.query(q).outcome;
  CHECK(o != QueryOutcome::UNREADY_ONLY && o != QueryOutcome::UNREACHABLE_ONLY);
}
void newer_versions_rank_first() {
  World w; w.served(1, "1.20.0"); const auto newest = w.served(2, "2.0.0");
  CHECK(w.reg.query(World::any()).ranked.at(0).instance_id == newest);
}
void every_query_is_explained() {
  World w; const auto id = w.served(1);
  CHECK(w.reg.query(World::any()).explanation.find(text(id)) != std::string::npos);
  RegistryQuery q = World::any(); q.architecture = "sm_120";
  CHECK(w.reg.query(q).explanation.find("architecture") != std::string::npos);
}
void explanations_state_what_is_there() {
  World w; const auto id = w.served(1);
  const std::string invalidation = w.reg.explain_invalidation(id), tombstone = w.reg.explain_tombstone("ServiceId", "1");
  w.invalidate("ServiceInstanceId", text(id), 1); w.tombstone("ServiceId", "1", 1);
  CHECK(w.reg.explain_invalidation(id) != invalidation);
  CHECK(w.reg.explain_tombstone("ServiceId", "1") != tombstone);
}

// ---- versions --------------------------------------------------------------
void malformed_versions_are_refused() {
  CHECK(!SemanticVersion::parse("1.2."));
  CHECK(!SemanticVersion::parse("1.2.3-a."));
  CHECK(!SemanticVersion::parse("1.2.99999999999999999999999999"));
  const auto small = SemanticVersion::parse("1.0.0-2"), large = SemanticVersion::parse("1.0.0-18446744073709551617");
  CHECK(small && large && *small < *large);
}
void another_patch_is_not_the_exact_protocol() {
  CHECK(negotiate_protocol(ProtocolVersion(2, 0, 1), ProtocolVersion(2, 0, 3), false) == NegotiationOutcome::COMPATIBLE);
}

// ---- persistence -----------------------------------------------------------
void refused_input_changes_nothing() {
  World w, other; w.served(1); other.served(9); std::vector<std::uint8_t> bytes = other.reg.serialize();
  // A record cut out, with checksums that match what is left.
  bytes.resize(bytes.size() - 36 - 5);
  const std::string_view content(reinterpret_cast<const char*>(bytes.data()), bytes.size());
  const std::uint32_t crc = crc32(content); const Sha256 digest = sha256(content);
  for (int i = 0; i < 4; ++i) bytes.push_back(static_cast<std::uint8_t>(crc >> (8 * i)));
  bytes.insert(bytes.end(), digest.begin(), digest.end());
  CHECK(refused([&] { w.reg.load_from(bytes); }));
  CHECK(w.reg.find_service(ServiceId(1)) != nullptr && w.reg.find_service(ServiceId(9)) == nullptr);
  CHECK(w.outcome() == QueryOutcome::FOUND_EXACT);
}
void undefined_states_are_refused() {
  World a, b; const auto ia = a.served(1), ib = b.served(1);
  a.reg.update_health(ia, Health::DEGRADED, a.env); a.reg.update_health(ia, Health::HEALTHY, a.env);
  b.reg.update_health(ib, Health::HEALTHY, b.env); b.reg.update_health(ib, Health::UNHEALTHY, b.env);
  std::vector<std::uint8_t> bytes = a.reg.serialize(); const std::vector<std::uint8_t> other = b.reg.serialize();
  CHECK(bytes.size() == other.size());
  std::size_t changed = 0;
  for (std::size_t i = 0; i + 36 < bytes.size() && i < other.size(); ++i)
    if (bytes[i] != other[i]) { bytes[i] = 200; ++changed; }  // health and lifecycle of the instance
  CHECK(changed > 0);
  const std::size_t content = bytes.size() - 36;
  const std::string_view view(reinterpret_cast<const char*>(bytes.data()), content);
  const std::uint32_t crc = crc32(view); const Sha256 digest = sha256(view);
  for (std::size_t i = 0; i < 4; ++i) bytes[content + i] = static_cast<std::uint8_t>(crc >> (8 * i));
  std::copy(digest.begin(), digest.end(), bytes.begin() + static_cast<std::ptrdiff_t>(content + 4));
  Registry r;
  CHECK(refused([&] { r.load_from(bytes); }));
}
void loading_takes_no_authority_back() {
  Registry young; const std::vector<std::uint8_t> bytes = young.serialize();
  World w; for (int i = 0; i < 5; ++i) w.reg.begin_coordinator_epoch();
  const auto epoch = w.reg.authority().epoch; const WorkerBootId boot = w.reg.adopt_worker(WorkerId(1));
  w.reg.load_from(bytes);
  CHECK(w.reg.authority().epoch >= epoch);
  CHECK(w.reg.adopt_worker(WorkerId(1)) > boot);
}
void recovered_observations_need_revalidation() {
  World w; BackendDescriptor b; b.backend_id = BackendId(1); b.kind = BackendKind::CUDA; b.generation = BackendGeneration(1);
  b.runtime_binding = RuntimeInstanceId(1); b.health = Health::HEALTHY; b.freshness = Freshness::CURRENT; b.provenance = World::said();
  w.reg.register_backend(b, w.env);
  w.reg.begin_coordinator_epoch(); w.env = w.worker(1);
  w.capability(2); w.service(1); w.endpoint(1); w.add(w.record(1));
  RegistryQuery q = World::any(); q.backend_requirement = BackendKind::CUDA;
  CHECK(w.reg.query(World::any()).ranked.size() == 1);
  CHECK(w.reg.query(q).ranked.empty());
}
void what_is_registered_can_be_recovered() {
  World w; EndpointDescriptor e = w.endpoint_record(1); e.locator.text.assign((std::size_t{1} << 24) + 1, 'x');
  CHECK(refused([&] { w.reg.register_endpoint(e, w.env); }));
  CapabilityDescriptor c; c.capability_id = CapabilityId(5); c.kind = CapabilityKind::GENERIC_FEATURE; c.generation = CapabilityGeneration(1);
  c.value = CapabilityValue::make_bool(true);
  for (int i = 0; i < 40; ++i) { CapabilityValue outer = CapabilityValue::make_structured(); outer.structured.emplace_back("v", c.value); c.value = outer; }
  CHECK(refused([&] { w.reg.register_capability(c, w.env); }));
  Registry r; r.load_from(w.reg.serialize());
  CHECK(r.serialize().size() == w.reg.serialize().size());
}

// ---- sockets ---------------------------------------------------------------
void server_reports_the_port_it_got() {
  TcpSocket::startup();
  { TcpServer s; CHECK(s.listen(0)); CHECK(s.port() != 0); }
  TcpSocket::cleanup();
}

struct Case { const char* name; void (*run)(); };
#define CASE(x) {#x, x}
const Case kCases[] = {
    CASE(superseded_instance_stays_superseded),
    CASE(deregistered_instance_stays_retired),
    CASE(only_the_owner_updates_an_instance),
    CASE(instance_names_its_own_incarnation),
    CASE(instance_belongs_to_the_current_service),
    CASE(instance_refers_to_registered_parts),
    CASE(instance_id_is_not_taken_over),
    CASE(dead_incarnation_does_not_fence_the_next),
    CASE(new_service_contract_ends_old_instances),
    CASE(contract_outlives_the_incarnation),
    CASE(own_health_outlives_an_endpoint_failure),
    CASE(instance_reachability_report_counts),
    CASE(binding_is_no_evidence_of_reachability),
    CASE(endpoint_update_reaches_its_instance),
    CASE(capability_update_reaches_its_instance),
    CASE(newest_runtime_instance_stands_for_the_runtime),
    CASE(build_metadata_is_content),
    CASE(tombstone_ends_what_it_covers),
    CASE(every_tombstone_kind_is_enforced),
    CASE(tombstone_covers_existing_records),
    CASE(tombstones_are_well_formed_and_final),
    CASE(invalidation_takes_effect),
    CASE(stale_invalidation_is_refused),
    CASE(lease_ends_at_its_time),
    CASE(expired_lease_ends_availability),
    CASE(revoked_lease_is_not_renewed),
    CASE(lease_belongs_to_its_incarnation),
    CASE(renewal_extends_the_lease),
    CASE(totals_follow_the_instances),
    CASE(refusals_are_counted),
    CASE(history_is_bounded),
    CASE(incompatible_protocol_is_not_ranked),
    CASE(required_protocol_is_offered),
    CASE(compatibility_range_decides),
    CASE(unknown_runtime_satisfies_no_filter),
    CASE(required_backend_is_provided),
    CASE(version_policy_decides),
    CASE(partially_ready_is_not_ready),
    CASE(absent_capability_satisfies_nothing),
    CASE(other_kinds_are_not_found),
    CASE(mixed_reasons_are_not_only_one),
    CASE(newer_versions_rank_first),
    CASE(every_query_is_explained),
    CASE(explanations_state_what_is_there),
    CASE(malformed_versions_are_refused),
    CASE(another_patch_is_not_the_exact_protocol),
    CASE(refused_input_changes_nothing),
    CASE(undefined_states_are_refused),
    CASE(loading_takes_no_authority_back),
    CASE(recovered_observations_need_revalidation),
    CASE(what_is_registered_can_be_recovered),
    CASE(server_reports_the_port_it_got),
};

}  // namespace

int main(int argc, char** argv) {
  const std::string only = argc == 3 && std::strcmp(argv[1], "--only") == 0 ? argv[2] : "";
  for (const Case& c : kCases)
    if (only.empty() || only == c.name) rr_test::tests().push_back({c.name, c.run});
  if (rr_test::tests().empty()) { std::printf("no such case: %s\n", only.c_str()); return 2; }
  return rr_test::run_all("contract");
}
