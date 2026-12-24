#include <runtimeregistry/registry.hpp>
#include <runtimeregistry/crc32.hpp>
#include <runtimeregistry/selection.hpp>
#include <runtimeregistry/sha256.hpp>

#include <algorithm>
#include <chrono>
#include <sstream>
#include <unordered_set>

namespace runtimeregistry {

namespace {

std::string render_id(std::uint64_t v) { std::ostringstream os; os << v; return os.str(); }
template <typename T> std::string render_typed_id(const T& id) { std::ostringstream os; os << id.value(); return os.str(); }

// History keeps its lifecycle: nothing brings these back.
bool ended(Lifecycle l) noexcept {
  return l == Lifecycle::SUPERSEDED || l == Lifecycle::TOMBSTONED || l == Lifecycle::RETIRED || l == Lifecycle::INVALIDATED;
}

std::int64_t now_ms() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
}

// Limits of the persistence format: more could be registered but not recovered.
constexpr std::size_t kMaxText = std::size_t{1} << 24;
constexpr int kMaxValueDepth = 16;

void bounded(std::size_t size, std::size_t limit, const char* what) {
  if (size > limit) throw RegistryError(ErrorKind::RESOURCE_BOUND, std::string(what) + " exceeds what can be recovered");
}
void bounded_version(const SemanticVersion& v) { bounded(v.prerelease.size() + v.build.size(), kMaxText, "version"); }
void bounded_provenance(const Provenance& p) { bounded(p.source.size() + p.digest.size(), kMaxText, "provenance"); }
void bounded_value(const CapabilityValue& v, int depth) {
  bounded(static_cast<std::size_t>(depth), kMaxValueDepth, "nesting of a capability value");
  bounded(v.string.size(), kMaxText, "capability value");
  bounded(v.structured.size(), 4096, "structured capability value");
  for (const auto& [name, value] : v.structured) {
    bounded(name.size(), kMaxText, "capability value");
    bounded_value(value, depth + 1);
  }
}

// The same content. Build metadata is part of it, though it orders no versions.
template <typename T>
bool same(const T& a, const T& b) {
  if constexpr (requires { a.version.build; }) return a == b && a.version.build == b.version.build;
  else return a == b;
}

bool is_target_kind(const std::string& kind) {
  for (const char* known : {"ServiceId", "ServiceInstanceId", "RuntimeId", "RuntimeInstanceId", "EndpointId", "ProtocolId",
                            "CapabilityId", "BackendId", "DeviceId", "NodeId", "WorkerId", "WorkerBootId", "LeaseId"})
    if (kind == known) return true;
  return false;
}
// Incarnations and workers have no generation of their own.
bool has_generation(const std::string& kind) { return kind != "WorkerBootId" && kind != "WorkerId"; }

void check_target(const std::string& kind, const std::string& text, std::uint64_t generation, const std::string& reason) {
  const bool number = !text.empty() && text.size() <= 20 && text[0] != '0' && text.find_first_not_of("0123456789") == std::string::npos;
  if (!is_target_kind(kind) || !number) throw RegistryError(ErrorKind::MALFORMED, "no such kind of target: " + kind + " " + text);
  if (has_generation(kind) && generation == 0) throw RegistryError(ErrorKind::MALFORMED, "target without a generation");
  bounded(reason.size(), kMaxText, "reason");
}

template <typename Map>
typename Map::key_type unused_id(const Map& taken, std::uint64_t& next) {
  typename Map::key_type id{next++};
  while (id.value() == 0 || taken.count(id) != 0) id = typename Map::key_type{next++};
  return id;
}

template <typename T, typename Same>
void keep_history(std::vector<T>& history, const T& record, const RegistryOptions& options, Same same) {
  if (!options.retain_history || options.max_history_per_identity == 0) return;
  std::size_t kept = 0;
  auto oldest = history.end();
  for (auto it = history.begin(); it != history.end(); ++it)
    if (same(*it)) { if (kept++ == 0) oldest = it; }
  if (kept >= options.max_history_per_identity) history.erase(oldest);
  history.push_back(record);
}

Health aggregate_health(const ServiceInstance& inst,
                        const std::unordered_map<EndpointId, EndpointDescriptor>& eps) noexcept {
  Health h = inst.health;
  for (EndpointId eid : inst.endpoints) {
    auto it = eps.find(eid);
    if (it == eps.end()) continue;
    if (it->second.health == Health::UNHEALTHY || it->second.health == Health::UNAVAILABLE) h = Health::UNHEALTHY;
    else if (it->second.health == Health::DEGRADED && h != Health::UNHEALTHY) h = Health::DEGRADED;
  }
  return h;
}

Reachability aggregate_reachability(const ServiceInstance& inst,
    const std::unordered_map<EndpointId, EndpointDescriptor>& eps) noexcept {
  if (inst.endpoints.empty()) return inst.reachability;
  bool degraded = false;
  for (EndpointId eid : inst.endpoints) {
    auto it = eps.find(eid);
    if (it == eps.end()) return Reachability::UNKNOWN;
    if (it->second.reachability == Reachability::UNREACHABLE) return Reachability::UNREACHABLE;
    if (it->second.reachability == Reachability::DEGRADED) degraded = true;
    if (it->second.reachability == Reachability::REVALIDATION_REQUIRED || it->second.reachability == Reachability::UNKNOWN ||
        it->second.freshness != Freshness::CURRENT) return Reachability::REVALIDATION_REQUIRED;
  }
  return degraded ? Reachability::DEGRADED : Reachability::REACHABLE;
}

}  // namespace

Registry::Registry() : Registry(RegistryOptions{}) {}

Registry::Registry(RegistryOptions opts) : options_(opts) {
  authority_.epoch = CoordinatorEpoch{1};
  authority_.registry_generation = RegistryGeneration{1};
  authority_.record_generation = RecordGeneration{1};
  next_boot_ = 100;
  next_id_ = 1;
  rebuild_indexes();
}

void Registry::refuse(ErrorKind kind, const std::string& reason) {
  ++accounting_.stale_mutation_rejections;
  throw RegistryError(kind, reason);
}

void Registry::require_authority(const AuthorityEnvelope& env) {
  const AuthorityVerdict v = validate_envelope(env);
  if (!v.accept) refuse(v.kind, v.reason);
}

ServiceInstance& Registry::owned_instance(ServiceInstanceId id, const AuthorityEnvelope& env, ErrorKind stale) {
  const auto it = instances_.find(id);
  if (it == instances_.end()) throw RegistryError(ErrorKind::UNKNOWN_IDENTITY, "no such instance");
  if (it->second.boot != env.boot) refuse(ErrorKind::STALE_BOOT, "instance belongs to another incarnation");
  if (ended(it->second.lifecycle) || !generation_is_current_generation(env, it->second))
    refuse(stale, "stale update; instance was " + std::string(to_string(it->second.lifecycle)));
  return it->second;
}

bool Registry::fenced(char kind, std::uint64_t id, const AuthorityEnvelope& env, std::uint64_t offered, std::uint64_t current) const {
  if (offered > current) return false;
  if (kind == 's' || kind == 'p') return true;  // a contract is not tied to the incarnation that registered it.
  const auto it = asserted_by_.find({kind, id});
  if (it == asserted_by_.end()) return false;  // recovered: every incarnation that asserted it is gone
  return authority_.is_boot_live(it->second.boot) || it->second.worker != authority_.boot_owner(env.boot);
}

void Registry::asserted(char kind, std::uint64_t id, const AuthorityEnvelope& env) {
  asserted_by_[{kind, id}] = Assertion{env.boot, authority_.boot_owner(env.boot)};
}

void Registry::remember(const ServiceInstance& inst) {
  keep_history(instance_history_, inst, options_, [&](const ServiceInstance& h) { return h.instance_id == inst.instance_id; });
}
void Registry::remember(const RuntimeDescriptor& rt) {
  keep_history(runtime_history_, rt, options_, [&](const RuntimeDescriptor& h) { return h.runtime_instance == rt.runtime_instance; });
}
void Registry::remember(const EndpointDescriptor& ep) {
  keep_history(endpoint_history_, ep, options_, [&](const EndpointDescriptor& h) { return h.endpoint_id == ep.endpoint_id; });
}
void Registry::remember(const CapabilityDescriptor& cap) {
  keep_history(capability_history_, cap, options_, [&](const CapabilityDescriptor& h) { return h.capability_id == cap.capability_id; });
}

void Registry::reclassify_all() {
  for (auto& [id, inst] : instances_) { (void)id; reclassify_lifecycle(inst); }
}

void Registry::commit_registry_generation() {
  accounting_dirty_ = true;
  authority_.registry_generation = RegistryGeneration{authority_.registry_generation.value() + 1};
  authority_.record_generation = RecordGeneration{authority_.record_generation.value() + 1};
  authority_.authority_gen = AuthorityGeneration{authority_.authority_gen.value() + 1};
}

void Registry::register_service(const ServiceDescriptor& svc, const AuthorityEnvelope& env) {
  std::lock_guard<std::recursive_mutex> lk(mtx_);
  require_authority(env);
  if (svc.service_id.value() == 0) throw RegistryError(ErrorKind::MALFORMED, "service without a ServiceId");
  bounded(svc.name.size() + svc.semantic_digest.size(), kMaxText, "service text");
  bounded(std::max({svc.required_capabilities.size(), svc.optional_capabilities.size(), svc.protocol_requirements.size()}), 256, "service requirements");
  bounded_version(svc.version);
  bounded_provenance(svc.provenance);
  if (covered_by_tombstone("ServiceId", render_typed_id(svc.service_id), svc.generation.value()))
    refuse(ErrorKind::TOMBSTONE_RESURRECTION, "registration rejected because ServiceId is covered by a tombstone");
  auto it = services_.find(svc.service_id);
  if (it != services_.end()) {
    if (svc.generation == it->second.generation && same(svc, it->second)) return;  // idempotent
    if (fenced('s', svc.service_id.value(), env, svc.generation.value(), it->second.generation.value())) {
      ++accounting_.duplicate_conflict_rejections;
      throw RegistryError(ErrorKind::STALE_SERVICE_GENERATION,
          "registration rejected because ServiceGeneration " + std::to_string(svc.generation.value()) + " is stale; current " + std::to_string(it->second.generation.value()));
    }
    it->second = svc;
    // Instances of the former contract do not serve the new one.
    for (auto& [id, inst] : instances_) { (void)id; if (inst.service_id == svc.service_id) reclassify_lifecycle(inst); }
  } else {
    services_[svc.service_id] = svc;
  }
  asserted('s', svc.service_id.value(), env);
  if (authority_.service_gen < svc.generation) authority_.service_gen = svc.generation;
  commit_registry_generation();
  rebuild_indexes();
}

RuntimeInstanceId Registry::register_runtime(const RuntimeDescriptor& rt, const AuthorityEnvelope& env) {
  std::lock_guard<std::recursive_mutex> lk(mtx_);
  require_authority(env);
  RuntimeDescriptor copy = rt;
  if (rt.runtime_id.value() == 0) throw RegistryError(ErrorKind::MALFORMED, "runtime without a RuntimeId");
  bounded(rt.name.size() + rt.family.size() + rt.build_identity.size() + rt.compiler_identity.size() + rt.architecture.size() + rt.device_constraint.size(), kMaxText, "runtime text");
  bounded(std::max({rt.supported_protocols.size(), rt.capabilities.size(), rt.backends.size()}), 4096, "runtime references");
  bounded_version(rt.version);
  bounded_provenance(rt.provenance);
  if (covered_by_tombstone("RuntimeInstanceId", render_typed_id(rt.runtime_instance), rt.generation.value()) ||
      covered_by_tombstone("RuntimeId", render_typed_id(rt.runtime_id), rt.generation.value()))
    refuse(ErrorKind::TOMBSTONE_RESURRECTION, "runtime instance is covered by a tombstone");
  if (invalidated("RuntimeInstanceId", render_typed_id(rt.runtime_instance), rt.generation.value()) ||
      invalidated("RuntimeId", render_typed_id(rt.runtime_id), rt.generation.value()))
    refuse(ErrorKind::STALE_RUNTIME_GENERATION, "runtime generation was invalidated");
  auto it = runtime_instances_.find(rt.runtime_instance);
  if (it != runtime_instances_.end()) {
    if (rt.generation == it->second.generation && same(rt, it->second)) return rt.runtime_instance;
    if (fenced('r', rt.runtime_instance.value(), env, rt.generation.value(), it->second.generation.value())) {
      ++accounting_.duplicate_conflict_rejections;
      throw RegistryError(ErrorKind::STALE_RUNTIME_GENERATION, "stale RuntimeGeneration " + std::to_string(rt.generation.value()));
    }
    it->second = copy;
  } else {
    if (rt.runtime_instance.value() == 0) copy.runtime_instance = unused_id(runtime_instances_, next_id_);
    runtime_instances_[copy.runtime_instance] = copy;
  }
  // The newest instance of a runtime stands for the runtime.
  if (const auto known = runtimes_.find(copy.runtime_id); known == runtimes_.end() || known->second.runtime_instance == copy.runtime_instance ||
      known->second.generation <= copy.generation) runtimes_[copy.runtime_id] = copy;
  remember(copy);
  asserted('r', copy.runtime_instance.value(), env);
  if (authority_.runtime_gen < copy.generation) authority_.runtime_gen = copy.generation;
  commit_registry_generation();
  return copy.runtime_instance;
}

void Registry::register_protocol(const ProtocolDescriptor& pd, const AuthorityEnvelope& env) {
  std::lock_guard<std::recursive_mutex> lk(mtx_);
  require_authority(env);
  if (pd.protocol_id.value() == 0) throw RegistryError(ErrorKind::MALFORMED, "protocol without a ProtocolId");
  bounded(pd.name.size() + pd.framing.size(), kMaxText, "protocol text");
  bounded(pd.required_capabilities.size(), 256, "protocol requirements");
  bounded_provenance(pd.provenance);
  if (covered_by_tombstone("ProtocolId", render_typed_id(pd.protocol_id), pd.generation.value()))
    refuse(ErrorKind::TOMBSTONE_RESURRECTION, "protocol is covered by a tombstone");
  auto it = protocols_.find(pd.protocol_id);
  if (it != protocols_.end()) {
    if (pd.generation == it->second.generation && same(pd, it->second)) return;
    if (fenced('p', pd.protocol_id.value(), env, pd.generation.value(), it->second.generation.value())) {
      ++accounting_.duplicate_conflict_rejections;
      throw RegistryError(ErrorKind::DUPLICATE_CONFLICT, "stale or duplicate ProtocolId registration");
    }
    it->second = pd;
  } else {
    protocols_[pd.protocol_id] = pd;
  }
  asserted('p', pd.protocol_id.value(), env);
  if (authority_.protocol_gen < pd.generation) authority_.protocol_gen = pd.generation;
  commit_registry_generation();
}

EndpointId Registry::register_endpoint(const EndpointDescriptor& ep, const AuthorityEnvelope& env) {
  std::lock_guard<std::recursive_mutex> lk(mtx_);
  require_authority(env);
  EndpointDescriptor copy = ep;
  bounded(ep.locator.text.size(), kMaxText, "locator");
  bounded_provenance(ep.provenance);
  if (covered_by_tombstone("EndpointId", render_typed_id(ep.endpoint_id), ep.generation.value()))
    refuse(ErrorKind::TOMBSTONE_RESURRECTION, "endpoint is covered by a tombstone");
  if (invalidated("EndpointId", render_typed_id(ep.endpoint_id), ep.generation.value()))
    refuse(ErrorKind::STALE_ENDPOINT_GENERATION, "endpoint generation was invalidated");
  // Where the configuration asks for a probe, a claim alone is no reachability.
  if (options_.require_physical_probe_for_tcp && ep.transport == TransportKind::TCP && ep.provenance.kind != EvidenceKind::MEASURED &&
      (ep.reachability == Reachability::REACHABLE || ep.reachability == Reachability::DEGRADED))
    copy.reachability = Reachability::REVALIDATION_REQUIRED;
  auto it = endpoints_.find(ep.endpoint_id);
  if (it != endpoints_.end()) {
    if (copy.service_instance.value() == 0) copy.service_instance = it->second.service_instance;
    if (copy == it->second) return ep.endpoint_id;
    if (fenced('e', ep.endpoint_id.value(), env, ep.generation.value(), it->second.generation.value())) {
      ++accounting_.duplicate_conflict_rejections;
      throw RegistryError(ErrorKind::STALE_ENDPOINT_GENERATION, "stale EndpointGeneration " + std::to_string(ep.generation.value()));
    }
    // Binding an endpoint is up to the instance that lists it.
    if (copy.service_instance.value() != 0 && copy.service_instance != it->second.service_instance)
      throw RegistryError(ErrorKind::DUPLICATE_CONFLICT, "endpoint is bound to another instance");
    copy.service_instance = it->second.service_instance;
    it->second = copy;
    ++accounting_.supersessions;
    if (const auto user = instances_.find(copy.service_instance); user != instances_.end()) reclassify_lifecycle(user->second);
  } else {
    if (copy.service_instance.value() != 0) throw RegistryError(ErrorKind::UNKNOWN_IDENTITY, "a new endpoint is bound to no instance yet");
    if (copy.endpoint_id.value() == 0) copy.endpoint_id = unused_id(endpoints_, next_id_);
    endpoints_[copy.endpoint_id] = copy;
  }
  remember(copy);
  asserted('e', copy.endpoint_id.value(), env);
  if (authority_.endpoint_gen < copy.generation) authority_.endpoint_gen = copy.generation;
  commit_registry_generation();
  return copy.endpoint_id;
}

CapabilityId Registry::register_capability(const CapabilityDescriptor& cap, const AuthorityEnvelope& env) {
  std::lock_guard<std::recursive_mutex> lk(mtx_);
  require_authority(env);
  CapabilityDescriptor copy = cap;
  bounded_value(cap.value, 0);
  bounded(std::max(cap.attributes.size(), cap.constraints.size()), 256, "capability attributes");
  for (const auto* texts : {&cap.attributes, &cap.constraints}) for (const auto& text : *texts) bounded(text.size(), kMaxText, "capability attribute");
  bounded_version(cap.version);
  bounded_provenance(cap.provenance);
  if (covered_by_tombstone("CapabilityId", render_typed_id(cap.capability_id), cap.generation.value()))
    refuse(ErrorKind::TOMBSTONE_RESURRECTION, "capability is covered by a tombstone");
  if (invalidated("CapabilityId", render_typed_id(cap.capability_id), cap.generation.value()))
    refuse(ErrorKind::STALE_CAPABILITY_GENERATION, "capability generation was invalidated");
  auto it = capabilities_.find(cap.capability_id);
  if (it != capabilities_.end()) {
    if (cap.generation == it->second.generation && same(cap, it->second)) return cap.capability_id;
    if (fenced('c', cap.capability_id.value(), env, cap.generation.value(), it->second.generation.value())) {
      ++accounting_.duplicate_conflict_rejections;
      throw RegistryError(ErrorKind::STALE_CAPABILITY_GENERATION, "stale CapabilityGeneration " + std::to_string(cap.generation.value()));
    }
    it->second = copy;
    ++accounting_.supersessions;
    reclassify_all();
  } else {
    if (copy.capability_id.value() == 0) copy.capability_id = unused_id(capabilities_, next_id_);
    capabilities_[copy.capability_id] = copy;
  }
  remember(copy);
  asserted('c', copy.capability_id.value(), env);
  if (authority_.capability_gen < copy.generation) authority_.capability_gen = copy.generation;
  commit_registry_generation();
  return copy.capability_id;
}

BackendId Registry::register_backend(const BackendDescriptor& bd, const AuthorityEnvelope& env) {
  std::lock_guard<std::recursive_mutex> lk(mtx_);
  require_authority(env);
  BackendDescriptor copy = bd;
  bounded(bd.capabilities.size(), 4096, "backend capabilities");
  bounded_version(bd.version);
  bounded_provenance(bd.provenance);
  if (covered_by_tombstone("BackendId", render_typed_id(bd.backend_id), bd.generation.value()))
    refuse(ErrorKind::TOMBSTONE_RESURRECTION, "backend is covered by a tombstone");
  auto it = backends_.find(bd.backend_id);
  if (it != backends_.end()) {
    if (bd.generation == it->second.generation && same(bd, it->second)) return bd.backend_id;
    if (fenced('b', bd.backend_id.value(), env, bd.generation.value(), it->second.generation.value())) { ++accounting_.duplicate_conflict_rejections; throw RegistryError(ErrorKind::STALE_EPOCH, "stale BackendGeneration"); }
    it->second = copy;
  } else {
    if (copy.backend_id.value() == 0) copy.backend_id = unused_id(backends_, next_id_);
    backends_[copy.backend_id] = copy;
  }
  asserted('b', copy.backend_id.value(), env);
  if (authority_.backend_gen < copy.generation) authority_.backend_gen = copy.generation;
  commit_registry_generation();
  return copy.backend_id;
}

DeviceId Registry::register_device(const DeviceDescriptor& dd, const AuthorityEnvelope& env) {
  std::lock_guard<std::recursive_mutex> lk(mtx_);
  require_authority(env);
  DeviceDescriptor copy = dd;
  bounded(dd.name.size() + dd.vendor.size() + dd.architecture.size() + dd.compute_capability.size() + dd.backend_binding.size(), kMaxText, "device text");
  bounded_provenance(dd.provenance);
  if (covered_by_tombstone("DeviceId", render_typed_id(dd.device_id), dd.generation.value()))
    refuse(ErrorKind::TOMBSTONE_RESURRECTION, "device is covered by a tombstone");
  auto it = devices_.find(dd.device_id);
  if (it != devices_.end()) {
    if (dd.generation == it->second.generation && same(dd, it->second)) return dd.device_id;
    if (fenced('d', dd.device_id.value(), env, dd.generation.value(), it->second.generation.value())) { ++accounting_.duplicate_conflict_rejections; throw RegistryError(ErrorKind::STALE_EPOCH, "stale DeviceGeneration"); }
    it->second = copy;
  } else {
    if (copy.device_id.value() == 0) copy.device_id = unused_id(devices_, next_id_);
    devices_[copy.device_id] = copy;
  }
  asserted('d', copy.device_id.value(), env);
  if (authority_.device_gen < copy.generation) authority_.device_gen = copy.generation;
  commit_registry_generation();
  return copy.device_id;
}

void Registry::register_node(const NodeDescriptor& nd, const AuthorityEnvelope& env) {
  std::lock_guard<std::recursive_mutex> lk(mtx_);
  require_authority(env);
  if (nd.node_id.value() == 0) throw RegistryError(ErrorKind::MALFORMED, "node without a NodeId");
  bounded(nd.hostname.size(), kMaxText, "hostname");
  bounded(std::max({nd.runtimes.size(), nd.service_instances.size(), nd.devices.size(), nd.backends.size()}), 4096, "node references");
  bounded_provenance(nd.provenance);
  if (covered_by_tombstone("NodeId", render_typed_id(nd.node_id), nd.generation.value()))
    refuse(ErrorKind::TOMBSTONE_RESURRECTION, "node is covered by a tombstone");
  auto it = nodes_.find(nd.node_id);
  if (it != nodes_.end()) {
    if (nd.generation == it->second.generation && same(nd, it->second)) return;
    if (fenced('n', nd.node_id.value(), env, nd.generation.value(), it->second.generation.value())) { ++accounting_.duplicate_conflict_rejections; throw RegistryError(ErrorKind::STALE_EPOCH, "stale NodeGeneration"); }
    it->second = nd;
  } else { nodes_[nd.node_id] = nd; }
  asserted('n', nd.node_id.value(), env);
  if (authority_.node_gen < nd.generation) authority_.node_gen = nd.generation;
  commit_registry_generation();
}

ServiceInstanceId Registry::register_instance(const ServiceInstance& inst, const AuthorityEnvelope& env) {
  std::lock_guard<std::recursive_mutex> lk(mtx_);
  require_authority(env);
  const auto contract = services_.find(inst.service_id);
  if (contract == services_.end())
    throw RegistryError(ErrorKind::UNKNOWN_IDENTITY, "instance references unregistered ServiceId");
  // An incarnation registers itself, and nobody else.
  if (inst.boot != env.boot || inst.worker != authority_.boot_owner(env.boot))
    refuse(ErrorKind::STALE_BOOT, "instance names another worker or incarnation than its envelope");
  if (inst.service_generation != contract->second.generation)
    refuse(ErrorKind::STALE_SERVICE_GENERATION, "instance of ServiceGeneration " + std::to_string(inst.service_generation.value()) +
           "; current " + std::to_string(contract->second.generation.value()));
  if (inst.instance_generation.value() == 0) throw RegistryError(ErrorKind::MALFORMED, "instance without a generation");
  if (inst.runtime_instance.value() != 0 && runtime_instances_.count(inst.runtime_instance) == 0)
    throw RegistryError(ErrorKind::UNKNOWN_IDENTITY, "instance references unregistered runtime");
  for (CapabilityId cid : inst.capabilities)
    if (capabilities_.count(cid) == 0) throw RegistryError(ErrorKind::UNKNOWN_IDENTITY, "instance references unregistered capability");
  if (inst.lease.value() != 0) {
    const auto lease = leases_.find(inst.lease);
    if (lease == leases_.end() || lease->second.boot != env.boot)
      throw RegistryError(ErrorKind::UNKNOWN_IDENTITY, "instance references a lease it does not hold");
  }
  bounded(std::max({inst.endpoints.size(), inst.protocols.size(), inst.capabilities.size()}), 4096, "instance references");
  bounded(inst.semantic_digest.size(), kMaxText, "instance digest");
  bounded_version(inst.version);
  bounded_provenance(inst.provenance);
  ServiceInstance copy = inst;
  ServiceInstance* current = nullptr;
  for (auto& [id, existing] : instances_) {
    if (existing.service_id == copy.service_id && existing.lifecycle != Lifecycle::SUPERSEDED &&
        existing.lifecycle != Lifecycle::TOMBSTONED && existing.lifecycle != Lifecycle::RETIRED &&
        existing.lifecycle != Lifecycle::INVALIDATED) {
      if (current == nullptr || existing.instance_generation > current->instance_generation) current = &existing;
    }
  }
  for (const auto& kv : tombstones_)
    if (targets(kv.second.target_kind, kv.second.target_text, kv.second.generation_floor.value(), copy))
      refuse(ErrorKind::TOMBSTONE_RESURRECTION, "instance is covered by a tombstone");
  for (const auto& iv : invalidations_)
    if (targets(iv.target_kind, iv.target_text, iv.generation.value(), copy))
      refuse(ErrorKind::STALE_INSTANCE_GENERATION, "instance generation was invalidated");
  if (current != nullptr) {
    if (copy.instance_generation == current->instance_generation && same(copy, *current)) return copy.instance_id;
    // A generation fences for as long as its incarnation lives, and other
    // workers beyond that.
    const bool gone = !authority_.is_boot_live(current->boot) && current->worker == copy.worker;
    if (!gone && copy.instance_generation <= current->instance_generation) {
      ++accounting_.duplicate_conflict_rejections;
      throw RegistryError(ErrorKind::STALE_INSTANCE_GENERATION, "registration rejected because ServiceInstanceGeneration " + std::to_string(copy.instance_generation.value()) + " is stale; current " + std::to_string(current->instance_generation.value()));
    }
  }
  if (copy.instance_id.value() == 0) copy.instance_id = unused_id(instances_, next_id_);
  else if (instances_.count(copy.instance_id) != 0 && (current == nullptr || current->instance_id != copy.instance_id)) {
    ++accounting_.duplicate_conflict_rejections;
    throw RegistryError(ErrorKind::DUPLICATE_CONFLICT, "ServiceInstanceId is already in use");
  }
  // Every endpoint is validated before any state change: a rejected
  // registration neither supersedes the current instance nor rebinds endpoints.
  for (EndpointId eid : copy.endpoints) {
    auto eit = endpoints_.find(eid);
    if (eit == endpoints_.end()) throw RegistryError(ErrorKind::UNKNOWN_IDENTITY, "instance references unregistered endpoint");
    const ServiceInstanceId bound = eit->second.service_instance;
    if (bound.value() == 0 || bound == copy.instance_id) continue;
    if (current != nullptr && bound == current->instance_id) continue;   // the instance being superseded
    // An inactive (superseded/stale/tombstoned/retired) instance may have its
    // endpoint reclaimed by a fresh incarnation of the same service.
    auto owner = instances_.find(bound);
    bool inactive = (owner == instances_.end() || owner->second.lifecycle == Lifecycle::SUPERSEDED ||
                     owner->second.lifecycle == Lifecycle::STALE || owner->second.lifecycle == Lifecycle::TOMBSTONED ||
                     owner->second.lifecycle == Lifecycle::RETIRED || owner->second.lifecycle == Lifecycle::INVALIDATED);
    if (!inactive) { ++accounting_.duplicate_conflict_rejections; throw RegistryError(ErrorKind::DUPLICATE_CONFLICT, "endpoint already bound to another instance"); }
  }
  if (current != nullptr) {
    end_instance(*current, Lifecycle::SUPERSEDED);
    ++accounting_.supersessions;
  }
  // Binding an endpoint says nothing about whether it can be reached.
  for (EndpointId eid : copy.endpoints) endpoints_.at(eid).service_instance = copy.instance_id;
  instances_[copy.instance_id] = copy;
  if (authority_.instance_gen < copy.instance_generation) authority_.instance_gen = copy.instance_generation;
  ++accounting_.registrations;
  reclassify_lifecycle(instances_[copy.instance_id]);
  remember(instances_[copy.instance_id]);
  commit_registry_generation();
  rebuild_indexes();
  return copy.instance_id;
}

void Registry::update_health(ServiceInstanceId id, Health h, const AuthorityEnvelope& env) {
  std::lock_guard<std::recursive_mutex> lk(mtx_);
  require_authority(env);
  ServiceInstance& inst = owned_instance(id, env, ErrorKind::STALE_HEALTH);
  inst.health = h; reclassify_lifecycle(inst); commit_registry_generation();
}

void Registry::update_readiness(ServiceInstanceId id, Readiness r, const AuthorityEnvelope& env) {
  std::lock_guard<std::recursive_mutex> lk(mtx_);
  require_authority(env);
  ServiceInstance& inst = owned_instance(id, env, ErrorKind::STALE_READINESS);
  inst.readiness = r; reclassify_lifecycle(inst); commit_registry_generation();
}

void Registry::update_freshness(ServiceInstanceId id, Freshness f, const AuthorityEnvelope& env) {
  std::lock_guard<std::recursive_mutex> lk(mtx_);
  require_authority(env);
  ServiceInstance& inst = owned_instance(id, env, ErrorKind::STALE_INSTANCE_GENERATION);
  inst.freshness = f; reclassify_lifecycle(inst); commit_registry_generation();
}

void Registry::update_reachability(EndpointId id, Reachability r, const AuthorityEnvelope& env) {
  std::lock_guard<std::recursive_mutex> lk(mtx_);
  require_authority(env);
  auto it = endpoints_.find(id);
  if (it == endpoints_.end()) throw RegistryError(ErrorKind::UNKNOWN_IDENTITY, "no such endpoint");
  if (env.endpoint_generation.value() != 0 && env.endpoint_generation != it->second.generation)
    refuse(ErrorKind::STALE_ENDPOINT_GENERATION, "stale endpoint generation");
  const auto user = instances_.find(it->second.service_instance);
  if (user != instances_.end() && user->second.boot != env.boot) refuse(ErrorKind::STALE_BOOT, "endpoint belongs to another incarnation");
  it->second.reachability = r;
  if (user != instances_.end()) reclassify_lifecycle(user->second);
  commit_registry_generation();
}

void Registry::update_instance_reachability(ServiceInstanceId id, Reachability r, const AuthorityEnvelope& env) {
  std::lock_guard<std::recursive_mutex> lk(mtx_);
  require_authority(env);
  ServiceInstance& inst = owned_instance(id, env, ErrorKind::STALE_REACHABILITY);
  // An instance is reached through its endpoints.
  for (EndpointId eid : inst.endpoints)
    if (auto eit = endpoints_.find(eid); eit != endpoints_.end() && eit->second.service_instance == id) eit->second.reachability = r;
  inst.reachability = r; reclassify_lifecycle(inst); commit_registry_generation();
}

bool Registry::generation_is_current_generation(const AuthorityEnvelope& env, const ServiceInstance& inst) const {
  if (env.service_instance_generation.value() != 0 && env.service_instance_generation != inst.instance_generation) return false;
  return true;
}

Health Registry::effective_health(const ServiceInstance& inst) const { return aggregate_health(inst, endpoints_); }

bool Registry::lease_valid(const ServiceInstance& inst) const {
  const std::int64_t now = now_ms();
  if (inst.expires_ms != 0 && now > inst.expires_ms) return false;
  if (inst.lease.value() == 0) return true;
  const auto it = leases_.find(inst.lease);
  return it != leases_.end() && it->second.state == LeaseState::ACTIVE && it->second.boot == inst.boot &&
         (it->second.expires_ms == 0 || now <= it->second.expires_ms);
}

void Registry::reclassify_lifecycle(ServiceInstance& inst) {
  if (ended(inst.lifecycle)) return;
  const Health h = effective_health(inst);  // the instance's own health stays as it was reported
  const Reachability reach = aggregate_reachability(inst, endpoints_);
  inst.reachability = reach;
  if (!authority_.is_boot_live(inst.boot)) { inst.lifecycle = Lifecycle::STALE; return; }
  if (inst.freshness != Freshness::CURRENT) { inst.lifecycle = Lifecycle::STALE; return; }
  if (reach == Reachability::UNREACHABLE) { inst.lifecycle = Lifecycle::UNREACHABLE; return; }
  if (reach == Reachability::REVALIDATION_REQUIRED || reach == Reachability::UNKNOWN) { inst.lifecycle = Lifecycle::UNREADY; return; }
  if (!lease_valid(inst)) { inst.lifecycle = Lifecycle::STALE; return; }
  auto svc = services_.find(inst.service_id);
  if (svc != services_.end() && svc->second.generation != inst.service_generation) { inst.lifecycle = Lifecycle::STALE; return; }
  if (svc != services_.end()) {
    for (CapabilityKind req : svc->second.required_capabilities) {
      bool found = false;
      for (CapabilityId cid : inst.capabilities) {
        auto cit = capabilities_.find(cid);
        if (cit == capabilities_.end()) continue;
        if (capability_satisfaction(cit->second, req) == -1) { found = true; break; }
      }
      if (!found) { inst.lifecycle = Lifecycle::UNREADY; return; }
    }
  }
  if (inst.readiness == Readiness::DRAINING) { inst.lifecycle = Lifecycle::DRAINING; return; }
  if (inst.readiness == Readiness::NOT_READY || inst.readiness == Readiness::REVALIDATION_REQUIRED || inst.readiness == Readiness::UNKNOWN) { inst.lifecycle = Lifecycle::UNREADY; return; }
  if (h == Health::UNHEALTHY || h == Health::UNAVAILABLE || h == Health::UNKNOWN) { inst.lifecycle = Lifecycle::UNREADY; return; }
  if (h == Health::DEGRADED || inst.readiness == Readiness::PARTIALLY_READY || reach == Reachability::DEGRADED) { inst.lifecycle = Lifecycle::DEGRADED; return; }
  inst.lifecycle = Lifecycle::AVAILABLE;
}

LeaseId Registry::acquire_lease(const LeaseDescriptor& lease, const AuthorityEnvelope& env) {
  std::lock_guard<std::recursive_mutex> lk(mtx_);
  require_authority(env);
  LeaseDescriptor copy = lease;
  if (copy.boot.value() == 0) copy.boot = env.boot;
  if (copy.boot != env.boot) refuse(ErrorKind::STALE_BOOT, "lease for another incarnation");
  if (copy.lease_id.value() != 0 && leases_.count(copy.lease_id) != 0) {
    ++accounting_.duplicate_conflict_rejections;
    throw RegistryError(ErrorKind::DUPLICATE_CONFLICT, "LeaseId is already in use");
  }
  bounded_provenance(copy.provenance);
  ServiceInstance* holder = nullptr;
  if (copy.service_instance.value() != 0) holder = &owned_instance(copy.service_instance, env, ErrorKind::STALE_INSTANCE_GENERATION);
  if (copy.lease_id.value() == 0) copy.lease_id = unused_id(leases_, next_id_);
  copy.state = LeaseState::ACTIVE;
  copy.generation = LeaseGeneration{authority_.lease_gen.value() + 1};
  authority_.lease_gen = copy.generation;
  leases_[copy.lease_id] = copy;
  if (holder != nullptr) {
    // From here on the instance is available for as long as the lease is.
    holder->lease = copy.lease_id;
    reclassify_lifecycle(*holder);
  }
  commit_registry_generation();
  return copy.lease_id;
}

void Registry::renew_lease(LeaseId id, const AuthorityEnvelope& env) {
  std::lock_guard<std::recursive_mutex> lk(mtx_);
  require_authority(env);
  auto it = leases_.find(id);
  if (it == leases_.end()) throw RegistryError(ErrorKind::UNKNOWN_IDENTITY, "no such lease");
  LeaseDescriptor& lease = it->second;
  if (lease.state == LeaseState::REVOKED) refuse(ErrorKind::STALE_RENEWAL, "lease revoked");
  if (lease.boot != env.boot) refuse(ErrorKind::STALE_BOOT, "stale boot cannot renew current lease");
  if (env.lease_generation.value() != 0 && env.lease_generation != lease.generation) refuse(ErrorKind::STALE_LEASE_GENERATION, "stale lease generation renewal");
  lease.state = LeaseState::ACTIVE;
  if (lease.expires_ms != 0) {
    const std::int64_t span = lease.renew_interval_ms > 0 ? lease.renew_interval_ms : std::max<std::int64_t>(lease.expires_ms - lease.issued_ms, 0);
    lease.issued_ms = now_ms();
    lease.expires_ms = lease.issued_ms + span;
  }
  if (auto inst = instances_.find(lease.service_instance); inst != instances_.end()) reclassify_lifecycle(inst->second);
  commit_registry_generation();
}

void Registry::expire_lease(LeaseId id, const AuthorityEnvelope& env) {
  std::lock_guard<std::recursive_mutex> lk(mtx_);
  require_authority(env);
  auto it = leases_.find(id);
  if (it == leases_.end()) return;
  if (it->second.boot != env.boot) refuse(ErrorKind::STALE_BOOT, "lease of another incarnation");
  if (it->second.state == LeaseState::ACTIVE) it->second.state = LeaseState::EXPIRED;
  if (auto inst = instances_.find(it->second.service_instance); inst != instances_.end()) reclassify_lifecycle(inst->second);
  commit_registry_generation();
}

void Registry::revoke_lease(LeaseId id, const AuthorityEnvelope& env) {
  std::lock_guard<std::recursive_mutex> lk(mtx_);
  require_authority(env);
  auto it = leases_.find(id);
  if (it == leases_.end()) return;
  it->second.state = LeaseState::REVOKED;  // from any state: it is not renewed again.
  if (auto inst = instances_.find(it->second.service_instance); inst != instances_.end()) reclassify_lifecycle(inst->second);
  commit_registry_generation();
}

void Registry::mark_lease_revalidation_required(LeaseId id) {
  std::lock_guard<std::recursive_mutex> lk(mtx_);
  auto it = leases_.find(id);
  if (it == leases_.end() || it->second.state != LeaseState::ACTIVE) return;
  it->second.state = LeaseState::REVALIDATION_REQUIRED;
  if (auto inst = instances_.find(it->second.service_instance); inst != instances_.end()) reclassify_lifecycle(inst->second);
  accounting_dirty_ = true;
}

bool Registry::targets(const std::string& kind, const std::string& text, std::uint64_t through, const ServiceInstance& inst) const {
  const auto is = [&](auto id) { return id.value() != 0 && text == std::to_string(id.value()); };
  // The generation of a part counts, where the part is known.
  const auto covers = [&](const auto& map, auto id) {
    if (!is(id)) return false;
    const auto it = map.find(id);
    return it == map.end() || it->second.generation.value() <= through;
  };
  if (kind == "ServiceInstanceId") return is(inst.instance_id) && inst.instance_generation.value() <= through;
  if (kind == "ServiceId") return is(inst.service_id) && inst.instance_generation.value() <= through;
  if (kind == "WorkerBootId") return is(inst.boot);
  if (kind == "WorkerId") return is(inst.worker);
  if (kind == "NodeId") return covers(nodes_, inst.node);
  if (kind == "RuntimeInstanceId") return covers(runtime_instances_, inst.runtime_instance);
  if (kind == "RuntimeId") return covers(runtimes_, inst.runtime_id);
  if (kind == "ProtocolId") return std::any_of(inst.protocols.begin(), inst.protocols.end(), [&](ProtocolId p) { return covers(protocols_, p); });
  return false;
}

bool Registry::invalidated(const std::string& kind, const std::string& text, std::uint64_t generation) const {
  return std::any_of(invalidations_.begin(), invalidations_.end(), [&](const InvalidationRecord& iv) {
    return iv.target_kind == kind && iv.target_text == text && generation <= iv.generation.value();
  });
}

// The current generation of a target; nothing when there is no such target.
std::optional<std::uint64_t> Registry::target_generation(const std::string& kind, const std::string& text) const {
  const auto look = [&](const auto& map) -> std::optional<std::uint64_t> {
    for (const auto& kv : map) if (text == std::to_string(kv.first.value())) return kv.second.generation.value();
    return std::nullopt;
  };
  if (kind == "RuntimeId") return look(runtimes_);
  if (kind == "RuntimeInstanceId") return look(runtime_instances_);
  if (kind == "EndpointId") return look(endpoints_);
  if (kind == "ProtocolId") return look(protocols_);
  if (kind == "CapabilityId") return look(capabilities_);
  if (kind == "BackendId") return look(backends_);
  if (kind == "DeviceId") return look(devices_);
  if (kind == "LeaseId") return look(leases_);
  if (kind == "NodeId") if (const auto known = look(nodes_)) return known;
  std::optional<std::uint64_t> found;
  if (kind == "ServiceId" && look(services_)) found = 0;
  for (const auto& kv : instances_) {
    const ServiceInstance& inst = kv.second;
    if (!targets(kind, text, ~std::uint64_t{0}, inst)) continue;
    const bool counts = (kind == "ServiceId" || kind == "ServiceInstanceId") && !ended(inst.lifecycle);
    found = std::max(found.value_or(0), counts ? inst.instance_generation.value() : 0);
  }
  return found;
}

void Registry::end_instance(ServiceInstance& inst, Lifecycle outcome) {
  inst.lifecycle = outcome;
  remember(inst);
}

// Takes a target out of service, together with the instances that are made of it.
void Registry::withdraw(const std::string& kind, const std::string& text, std::uint64_t through, Lifecycle outcome) {
  for (auto& kv : instances_)
    if (!ended(kv.second.lifecycle) && targets(kind, text, through, kv.second)) end_instance(kv.second, outcome);
  const auto apply = [&](auto& map, const auto& change) {
    for (auto& kv : map) if (text == std::to_string(kv.first.value()) && kv.second.generation.value() <= through) change(kv.second);
  };
  if (kind == "EndpointId") apply(endpoints_, [](EndpointDescriptor& e) { e.reachability = Reachability::UNREACHABLE; e.freshness = Freshness::STALE; });
  if (kind == "CapabilityId") apply(capabilities_, [](CapabilityDescriptor& cap) { cap.freshness = Freshness::STALE; });
  if (kind == "BackendId") apply(backends_, [](BackendDescriptor& b) { b.freshness = Freshness::STALE; b.health = Health::UNAVAILABLE; });
  if (kind == "DeviceId") apply(devices_, [](DeviceDescriptor& d) { d.freshness = Freshness::STALE; d.health = Health::UNAVAILABLE; });
  if (kind == "LeaseId") apply(leases_, [](LeaseDescriptor& l) { l.state = LeaseState::REVOKED; });
  reclassify_all();
}

void Registry::invalidate(const InvalidationRecord& rec, const AuthorityEnvelope& env) {
  std::lock_guard<std::recursive_mutex> lk(mtx_);
  require_authority(env);
  check_target(rec.target_kind, rec.target_text, rec.generation.value(), rec.reason);
  bounded_provenance(rec.provenance);
  const auto current = target_generation(rec.target_kind, rec.target_text);
  if (!current.has_value()) throw RegistryError(ErrorKind::UNKNOWN_IDENTITY, "no such target: " + rec.target_kind + " " + rec.target_text);
  if (has_generation(rec.target_kind) && *current > rec.generation.value())
    refuse(ErrorKind::STALE_INVALIDATION, "invalidation through generation " + std::to_string(rec.generation.value()) +
           " is stale; current " + std::to_string(*current));
  InvalidationRecord copy = rec;
  copy.epoch = env.epoch;
  copy.boot = env.boot;
  withdraw(copy.target_kind, copy.target_text, copy.generation.value(), Lifecycle::INVALIDATED);
  invalidations_.push_back(std::move(copy));
  ++accounting_.invalidations;
  commit_registry_generation();
}

void Registry::supersede(ServiceInstanceId old_id, const ServiceInstance& new_inst, const AuthorityEnvelope& env) {
  std::lock_guard<std::recursive_mutex> lk(mtx_);
  require_authority(env);
  auto it = instances_.find(old_id);
  if (it == instances_.end()) throw RegistryError(ErrorKind::UNKNOWN_IDENTITY, "no such instance");
  // The replacement is a newer generation of the same service; a stale one is
  // rejected before any state change.
  if (new_inst.service_id != it->second.service_id)
    throw RegistryError(ErrorKind::DUPLICATE_CONFLICT, "replacement instance belongs to another service");
  if (new_inst.instance_generation <= it->second.instance_generation) {
    ++accounting_.stale_mutation_rejections;
    throw RegistryError(ErrorKind::STALE_INSTANCE_GENERATION,
        "supersession rejected because ServiceInstanceGeneration " + std::to_string(new_inst.instance_generation.value()) +
        " is not newer than " + std::to_string(it->second.instance_generation.value()));
  }
  // Register first (it supersedes the service's current instance); the old
  // instance is demoted only once the replacement is accepted.
  register_instance(new_inst, env);
  auto old = instances_.find(old_id);
  if (old != instances_.end() && old->second.instance_generation != new_inst.instance_generation && !ended(old->second.lifecycle)) {
    end_instance(old->second, Lifecycle::SUPERSEDED);
    ++accounting_.supersessions;
  }
}

TombstoneId Registry::create_tombstone(const TombstoneRecord& tomb, const AuthorityEnvelope& env) {
  std::lock_guard<std::recursive_mutex> lk(mtx_);
  require_authority(env);
  TombstoneRecord copy = tomb;
  check_target(copy.target_kind, copy.target_text, copy.generation_floor.value(), copy.reason);
  bounded_provenance(copy.provenance);
  copy.epoch = env.epoch;
  copy.boot = env.boot;
  if (const auto known = tombstones_.find(copy.tombstone_id); known != tombstones_.end()) {
    // A recorded tombstone is not taken back by writing another one over it.
    if (known->second.target_kind == copy.target_kind && known->second.target_text == copy.target_text &&
        known->second.generation_floor == copy.generation_floor) return copy.tombstone_id;
    ++accounting_.duplicate_conflict_rejections;
    throw RegistryError(ErrorKind::DUPLICATE_CONFLICT, "TombstoneId is already in use");
  }
  if (copy.tombstone_id.value() == 0) copy.tombstone_id = unused_id(tombstones_, next_id_);
  tombstones_[copy.tombstone_id] = copy;
  withdraw(copy.target_kind, copy.target_text, copy.generation_floor.value(), Lifecycle::TOMBSTONED);
  ++accounting_.tombstones;
  commit_registry_generation();
  return copy.tombstone_id;
}

void Registry::deregister(ServiceInstanceId id, const AuthorityEnvelope& env) {
  std::lock_guard<std::recursive_mutex> lk(mtx_);
  require_authority(env);
  if (instances_.count(id) == 0) return;
  ServiceInstance& inst = owned_instance(id, env, ErrorKind::STALE_INSTANCE_GENERATION);
  for (EndpointId eid : inst.endpoints)
    if (auto eit = endpoints_.find(eid); eit != endpoints_.end() && eit->second.service_instance == id) eit->second.service_instance = ServiceInstanceId{};
  end_instance(inst, Lifecycle::RETIRED);
  ++accounting_.deregistrations;
  commit_registry_generation();
}

bool Registry::covered_by_tombstone(const std::string& target_kind, const std::string& target_text, std::uint64_t gen_floor) const {
  for (const auto& kv : tombstones_) {
    const TombstoneRecord& tomb = kv.second;
    if (tomb.target_kind == target_kind && tomb.target_text == target_text &&
        (!has_generation(target_kind) || gen_floor <= tomb.generation_floor.value())) return true;
  }
  return false;
}

void Registry::rebuild_indexes() {
  index_by_kind_.clear(); index_by_service_.clear(); index_by_boot_.clear(); index_by_node_.clear();
  for (const auto& kv : instances_) {
    const ServiceInstance& inst = kv.second;
    index_by_service_[inst.service_id].insert(inst.instance_id);
    index_by_boot_[inst.boot].insert(inst.instance_id);
    index_by_node_[inst.node].insert(inst.instance_id);
    auto svc = services_.find(inst.service_id);
    if (svc != services_.end()) index_by_kind_[svc->second.kind].insert(inst.service_id);
  }
}

const Accounting& Registry::accounting() const {
  std::lock_guard<std::recursive_mutex> lk(mtx_);
  if (!accounting_dirty_) return accounting_;
  accounting_dirty_ = false;
  Accounting& a = accounting_;
  const auto size = [](const auto& map) { return static_cast<std::int64_t>(map.size()); };
  a.services = size(services_); a.service_instances = size(instances_); a.runtimes = size(runtimes_);
  a.runtime_instances = size(runtime_instances_); a.nodes = size(nodes_); a.endpoints = size(endpoints_);
  a.protocols = size(protocols_); a.backends = size(backends_); a.devices = size(devices_);
  a.capabilities = size(capabilities_); a.leases = size(leases_);
  a.available_instances = a.degraded_instances = a.stale_instances = a.unreachable_instances = 0;
  for (const auto& kv : instances_) {
    a.available_instances += kv.second.lifecycle == Lifecycle::AVAILABLE;
    a.degraded_instances += kv.second.lifecycle == Lifecycle::DEGRADED;
    a.stale_instances += kv.second.lifecycle == Lifecycle::STALE;
    a.unreachable_instances += kv.second.lifecycle == Lifecycle::UNREACHABLE;
  }
  a.active_leases = a.expired_leases = 0;
  for (const auto& kv : leases_) {
    a.active_leases += kv.second.state == LeaseState::ACTIVE;
    a.expired_leases += kv.second.state == LeaseState::EXPIRED || kv.second.state == LeaseState::REVOKED;
  }
  return a;
}

std::unordered_map<ServiceId, std::vector<ServiceInstanceId>> Registry::instance_index_by_service() const {
  std::lock_guard<std::recursive_mutex> lk(mtx_);
  std::unordered_map<ServiceId, std::vector<ServiceInstanceId>> m;
  for (const auto& kv : instances_) m[kv.second.service_id].push_back(kv.first);
  for (auto& pair : m) std::sort(pair.second.begin(), pair.second.end());
  return m;
}

std::vector<std::string> Registry::check_invariants() const {
  std::lock_guard<std::recursive_mutex> lk(mtx_);
  std::vector<std::string> violations;
  auto idx = instance_index_by_service();
  for (const auto& pair : idx) {
    ServiceId sid = pair.first;
    auto it = index_by_service_.find(sid);
    if (it == index_by_service_.end() || it->second.size() != pair.second.size())
      violations.push_back("service index disagrees with canonical records for " + render_id(sid.value()));
  }
  for (const auto& kv : instances_) {
    const ServiceInstance& inst = kv.second;
    if (services_.find(inst.service_id) == services_.end()) violations.push_back("instance references unregistered service");
    for (EndpointId eid : inst.endpoints) if (endpoints_.find(eid) == endpoints_.end()) violations.push_back("instance references unregistered endpoint");
    if (inst.lifecycle == Lifecycle::AVAILABLE && (!authority_.is_boot_live(inst.boot) || inst.freshness != Freshness::CURRENT)) violations.push_back("AVAILABLE instance has stale authority/freshness");
  }
  return violations;
}

bool Registry::accounting_negative() const {
  std::lock_guard<std::recursive_mutex> lk(mtx_);
  const Accounting& a = accounting();
  return a.services < 0 || a.service_instances < 0 || a.runtimes < 0 || a.runtime_instances < 0 || a.nodes < 0 || a.endpoints < 0 || a.protocols < 0 || a.backends < 0 || a.devices < 0 || a.capabilities < 0 || a.leases < 0 || a.active_leases < 0 || a.expired_leases < 0;
}

const ServiceInstance* Registry::find_instance(ServiceInstanceId id) const { std::lock_guard<std::recursive_mutex> lk(mtx_); auto it = instances_.find(id); return it == instances_.end() ? nullptr : &it->second; }
const ServiceDescriptor* Registry::find_service(ServiceId id) const { std::lock_guard<std::recursive_mutex> lk(mtx_); auto it = services_.find(id); return it == services_.end() ? nullptr : &it->second; }
const RuntimeDescriptor* Registry::find_runtime(RuntimeId id) const { std::lock_guard<std::recursive_mutex> lk(mtx_); auto it = runtimes_.find(id); return it == runtimes_.end() ? nullptr : &it->second; }
const RuntimeDescriptor* Registry::find_runtime_instance(RuntimeInstanceId id) const { std::lock_guard<std::recursive_mutex> lk(mtx_); auto it = runtime_instances_.find(id); return it == runtime_instances_.end() ? nullptr : &it->second; }
const EndpointDescriptor* Registry::find_endpoint(EndpointId id) const { std::lock_guard<std::recursive_mutex> lk(mtx_); auto it = endpoints_.find(id); return it == endpoints_.end() ? nullptr : &it->second; }
const CapabilityDescriptor* Registry::find_capability(CapabilityId id) const { std::lock_guard<std::recursive_mutex> lk(mtx_); auto it = capabilities_.find(id); return it == capabilities_.end() ? nullptr : &it->second; }
const LeaseDescriptor* Registry::find_lease(LeaseId id) const { std::lock_guard<std::recursive_mutex> lk(mtx_); auto it = leases_.find(id); return it == leases_.end() ? nullptr : &it->second; }

}  // namespace runtimeregistry