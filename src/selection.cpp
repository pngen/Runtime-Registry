#include <vector>
#include <utility>
#include <set>
#include <runtimeregistry/registry.hpp>
#include <runtimeregistry/selection.hpp>
#include <algorithm>
#include <sstream>

namespace runtimeregistry {

std::string_view to_string(SelectionFactor f) noexcept {
  switch (f) {
    case SelectionFactor::EXACT_SERVICE_ID: return "exact_service_id";
    case SelectionFactor::EXACT_PROTOCOL: return "exact_protocol";
    case SelectionFactor::EXACT_API_VERSION: return "exact_api_version";
    case SelectionFactor::EXACT_ABI: return "exact_abi";
    case SelectionFactor::CAPABILITY_COMPLETENESS: return "capability_completeness";
    case SelectionFactor::READINESS: return "readiness";
    case SelectionFactor::HEALTH: return "health";
    case SelectionFactor::LOCALITY: return "locality";
    case SelectionFactor::RUNTIME_PREFERENCE: return "runtime_preference";
    case SelectionFactor::VERSION_RECENCY: return "version_recency";
    case SelectionFactor::ENDPOINT_REACHABILITY: return "endpoint_reachability";
    case SelectionFactor::FRESHNESS: return "freshness";
    case SelectionFactor::POLICY_PREFERENCE: return "policy_preference";
  }
  return "unknown";
}

std::string_view to_string(RejectionCategory r) noexcept {
  switch (r) {
    case RejectionCategory::WRONG_KIND: return "wrong_service_kind";
    case RejectionCategory::WRONG_RUNTIME: return "wrong_runtime";
    case RejectionCategory::STALE: return "stale";
    case RejectionCategory::INVALIDATED: return "invalidated";
    case RejectionCategory::TOMBSTONED: return "tombstoned";
    case RejectionCategory::STALE_AUTHORITY: return "stale_authority";
    case RejectionCategory::LEASE_INVALID: return "lease_invalid";
    case RejectionCategory::UNREADY: return "unready";
    case RejectionCategory::UNHEALTHY: return "unhealthy";
    case RejectionCategory::UNREACHABLE: return "unreachable";
    case RejectionCategory::MISSING_CAPABILITY: return "missing_capability";
    case RejectionCategory::INCOMPATIBLE_PROTOCOL: return "incompatible_protocol";
    case RejectionCategory::INCOMPATIBLE_API: return "incompatible_api";
    case RejectionCategory::INCOMPATIBLE_ABI: return "incompatible_abi";
    case RejectionCategory::ARCHITECTURE_MISMATCH: return "architecture_mismatch";
    case RejectionCategory::BELOW_MIN_VERSION: return "below_min_version";
    case RejectionCategory::INSUFFICIENT_EVIDENCE: return "insufficient_evidence";
  }
  return "insufficient_evidence";
}

NegotiationOutcome negotiate_protocol(const ProtocolVersion& required, const ProtocolVersion& offered, bool exact_required) noexcept {
  if (required == offered) return NegotiationOutcome::EXACT;
  if (exact_required) return NegotiationOutcome::INCOMPATIBLE;
  if (required.major() != offered.major()) return NegotiationOutcome::INCOMPATIBLE;
  if (required.minor() == offered.minor()) return NegotiationOutcome::COMPATIBLE;  // another patch of the same contract
  if (offered.minor() > required.minor()) return NegotiationOutcome::UPGRADE_REQUIRED;
  return NegotiationOutcome::DOWNGRADE_ALLOWED;
}

VersionVerdict version_verdict(const SemanticVersion& candidate, VersionPolicy policy, const ApiVersion& min_api, const ApiVersion& candidate_api, bool has_min_api) noexcept {
  (void)candidate;
  VersionVerdict v;
  v.outcome = has_min_api && candidate_api == min_api ? NegotiationOutcome::EXACT : NegotiationOutcome::COMPATIBLE;
  if (!has_min_api) return v;
  const auto incompatible = [&](const char* why) { v.outcome = NegotiationOutcome::INCOMPATIBLE; v.detail = why; };
  if (policy == VersionPolicy::EXACT && candidate_api != min_api) incompatible("API version is not the exact one");
  else if (candidate_api < min_api) incompatible("API version below minimum");
  // The range that a minimum opens ends with its major version.
  else if ((policy == VersionPolicy::COMPATIBLE_MAJOR || policy == VersionPolicy::BOUNDED_RANGE) && !candidate_api.major_compatible(min_api))
    incompatible("API major version differs");
  return v;
}

int capability_satisfaction(const CapabilityDescriptor& cap, CapabilityKind required) noexcept {
  if (cap.kind != required) return 1;
  if (cap.freshness != Freshness::CURRENT) return 0;
  if (cap.value.kind == CapabilityValueKind::BOOLEAN && !cap.value.boolean) return 1;  // stated to be absent
  return -1;
}

std::string reject_detail(RejectionCategory cat) {
  switch (cat) {
    case RejectionCategory::WRONG_KIND: return "wrong service kind";
    case RejectionCategory::WRONG_RUNTIME: return "wrong runtime";
    case RejectionCategory::STALE: return "stale instance";
    case RejectionCategory::INVALIDATED: return "invalidated";
    case RejectionCategory::TOMBSTONED: return "tombstoned";
    case RejectionCategory::STALE_AUTHORITY: return "stale authority";
    case RejectionCategory::LEASE_INVALID: return "invalid lease";
    case RejectionCategory::UNREADY: return "not ready";
    case RejectionCategory::UNHEALTHY: return "not healthy";
    case RejectionCategory::UNREACHABLE: return "not reachable";
    case RejectionCategory::MISSING_CAPABILITY: return "missing required capability";
    case RejectionCategory::INCOMPATIBLE_PROTOCOL: return "incompatible protocol";
    case RejectionCategory::INCOMPATIBLE_API: return "incompatible API";
    case RejectionCategory::INCOMPATIBLE_ABI: return "incompatible ABI";
    case RejectionCategory::ARCHITECTURE_MISMATCH: return "architecture mismatch";
    case RejectionCategory::BELOW_MIN_VERSION: return "below minimum version";
    case RejectionCategory::INSUFFICIENT_EVIDENCE: return "insufficient evidence";
  }
  return "insufficient evidence";
}
namespace {

bool readiness_meets(Readiness actual, Readiness required) noexcept {
  if (required == Readiness::UNKNOWN) return true;
  if (required == Readiness::READY) return actual == Readiness::READY;
  if (required == Readiness::DRAINING) return actual == Readiness::DRAINING;
  if (required == Readiness::PARTIALLY_READY) return actual == Readiness::PARTIALLY_READY || actual == Readiness::READY;
  return actual == required;
}

bool health_meets(Health actual, Health required) noexcept {
  if (required == Health::UNKNOWN) return true;
  if (required == Health::HEALTHY) return actual == Health::HEALTHY;
  if (required == Health::DEGRADED) return actual == Health::DEGRADED || actual == Health::HEALTHY;
  return actual == required;
}

bool reachability_meets(Reachability actual, Reachability required) noexcept {
  if (required == Reachability::UNKNOWN) return true;
  if (required == Reachability::REACHABLE) return actual == Reachability::REACHABLE || actual == Reachability::DEGRADED;
  if (required == Reachability::DEGRADED) return actual == Reachability::DEGRADED || actual == Reachability::REACHABLE;
  return actual == required;
}

bool freshness_meets(Freshness actual, Freshness required) noexcept {
  if (required == Freshness::UNKNOWN) return true;
  if (required == Freshness::CURRENT) return actual == Freshness::CURRENT;
  return actual == required;
}

}  // namespace
bool Registry::provides_backend(const ServiceInstance& inst, BackendKind kind) const {
  const auto rt = runtime_instances_.find(inst.runtime_instance);
  for (const auto& kv : backends_) {
    const BackendDescriptor& b = kv.second;
    if (b.kind != kind || b.freshness != Freshness::CURRENT || b.health == Health::UNHEALTHY || b.health == Health::UNAVAILABLE) continue;
    if (inst.runtime_instance.value() != 0 && b.runtime_binding == inst.runtime_instance) return true;
    if (rt != runtime_instances_.end() && std::find(rt->second.backends.begin(), rt->second.backends.end(), b.backend_id) != rt->second.backends.end()) return true;
  }
  return false;
}

RegistryResult Registry::query(const RegistryQuery& q) const {
  std::lock_guard<std::recursive_mutex> lk(mtx_);
  RegistryResult result;
  result.total_considered = 0;
  // What speaks against the current instances; former ones only matter alone.
  std::set<QueryOutcome> reasons;
  bool saw_former = false;
  std::vector<std::pair<SemanticVersion, std::size_t>> versions;  // of the ranked candidates
  bool inexact = false;
  for (const auto& kv : instances_) {
    const ServiceInstance& inst = kv.second;
    auto sres = services_.find(inst.service_id);
    if (sres == services_.end()) continue;
    const ServiceDescriptor& svc = sres->second;
    if (static_cast<bool>(q.exact_service_id) && inst.service_id != q.exact_service_id) continue;
    const bool wrong_kind = q.service_kind != ServiceKind::UNKNOWN && svc.kind != q.service_kind;
    if (wrong_kind && !static_cast<bool>(q.exact_service_id)) continue;  // not what was asked about
    ++result.total_considered;

    CandidateRejection rej;
    rej.instance_id = inst.instance_id;
    auto reject = [&](RejectionCategory cat, const std::string& detail) {
      rej.category = cat; rej.reason = reject_detail(cat); rej.detail = detail; result.rejected.push_back(rej);
      switch (cat) {
        case RejectionCategory::STALE: case RejectionCategory::STALE_AUTHORITY: case RejectionCategory::LEASE_INVALID:
        case RejectionCategory::INVALIDATED: case RejectionCategory::TOMBSTONED: reasons.insert(QueryOutcome::STALE_ONLY); break;
        case RejectionCategory::UNREADY: reasons.insert(QueryOutcome::UNREADY_ONLY); break;
        case RejectionCategory::UNHEALTHY: reasons.insert(QueryOutcome::UNHEALTHY_ONLY); break;
        case RejectionCategory::UNREACHABLE: reasons.insert(QueryOutcome::UNREACHABLE_ONLY); break;
        case RejectionCategory::INSUFFICIENT_EVIDENCE: reasons.insert(QueryOutcome::INSUFFICIENT_EVIDENCE); break;
        default: reasons.insert(QueryOutcome::INCOMPATIBLE_ONLY); break;
      }
    };

    if (q.current_only && (inst.lifecycle == Lifecycle::SUPERSEDED || inst.lifecycle == Lifecycle::TOMBSTONED || inst.lifecycle == Lifecycle::RETIRED || inst.lifecycle == Lifecycle::INVALIDATED)) {
      saw_former = true;
      rej.category = inst.lifecycle == Lifecycle::TOMBSTONED ? RejectionCategory::TOMBSTONED : inst.lifecycle == Lifecycle::INVALIDATED ? RejectionCategory::INVALIDATED : RejectionCategory::STALE;
      rej.reason = reject_detail(rej.category); rej.detail = "historical instance excluded from current lookup"; result.rejected.push_back(rej);
      continue;
    }
    if (wrong_kind) { reject(RejectionCategory::WRONG_KIND, "service is of another kind"); continue; }
    if (inst.lifecycle == Lifecycle::STALE) { reject(RejectionCategory::STALE, "instance is stale"); continue; }
    if (inst.lifecycle == Lifecycle::INVALIDATED) { reject(RejectionCategory::INVALIDATED, "instance invalidated"); continue; }
    if (inst.lifecycle == Lifecycle::TOMBSTONED) { reject(RejectionCategory::TOMBSTONED, "instance tombstoned"); continue; }
    if (!authority_.is_boot_live(inst.boot)) { reject(RejectionCategory::STALE_AUTHORITY, "instance owned by a non-live incarnation"); continue; }
    if (!freshness_meets(inst.freshness, q.required_freshness)) { reject(RejectionCategory::STALE, "freshness not accepted"); continue; }
    if (!lease_valid(inst)) { reject(RejectionCategory::LEASE_INVALID, "lease not active"); continue; }
    if (inst.service_generation != svc.generation) { reject(RejectionCategory::STALE, "instance of a former service contract"); continue; }
    const Health health = effective_health(inst);
    if (!readiness_meets(inst.readiness, q.required_readiness)) { reject(RejectionCategory::UNREADY, "readiness not accepted"); continue; }
    if (!health_meets(health, q.required_health)) { reject(RejectionCategory::UNHEALTHY, "health not accepted"); continue; }
    if (!reachability_meets(inst.reachability, q.required_reachability)) { reject(RejectionCategory::UNREACHABLE, "reachability not accepted"); continue; }

    NegotiationOutcome negotiated = NegotiationOutcome::UNKNOWN;
    if (static_cast<bool>(q.protocol_requirement)) {
      if (std::find(inst.protocols.begin(), inst.protocols.end(), q.protocol_requirement) == inst.protocols.end()) { reject(RejectionCategory::INCOMPATIBLE_PROTOCOL, "required protocol not offered"); continue; }
      if (q.has_protocol_version) {
        const auto pit = protocols_.find(q.protocol_requirement);
        if (pit == protocols_.end()) { reject(RejectionCategory::INSUFFICIENT_EVIDENCE, "protocol evidence insufficient"); continue; }
        const ProtocolVersion& lowest = pit->second.compatibility_min;
        negotiated = negotiate_protocol(q.protocol_version, pit->second.version, false);
        // What a newer offer still accepts is up to its compatibility range.
        if (negotiated == NegotiationOutcome::UPGRADE_REQUIRED && lowest != ProtocolVersion{}) negotiated = NegotiationOutcome::COMPATIBLE;
        if (lowest != ProtocolVersion{} && q.protocol_version < lowest) negotiated = NegotiationOutcome::INCOMPATIBLE;
        if (negotiated == NegotiationOutcome::UPGRADE_REQUIRED) { reject(RejectionCategory::INCOMPATIBLE_PROTOCOL, "requires a newer protocol version of the caller"); continue; }
        if (negotiated == NegotiationOutcome::INCOMPATIBLE) { reject(RejectionCategory::INCOMPATIBLE_PROTOCOL, "no compatible protocol"); continue; }
      }
    }

    bool cap_invalid = false;
    std::vector<CapabilityKind> needed = q.required_capabilities;  // by the caller, and by the service itself
    needed.insert(needed.end(), svc.required_capabilities.begin(), svc.required_capabilities.end());
    for (CapabilityKind req : needed) {
      int sat = 1;
      for (CapabilityId cid : inst.capabilities) { auto cit = capabilities_.find(cid); if (cit == capabilities_.end()) continue; if (capability_satisfaction(cit->second, req) == -1) { sat = -1; break; } if (capability_satisfaction(cit->second, req) == 0) sat = 0; }
      if (sat == -1) continue;
      if (sat == 0) { reject(RejectionCategory::INSUFFICIENT_EVIDENCE, "required capability " + std::string(to_string(req)) + " is UNKNOWN"); cap_invalid = true; break; }
      reject(RejectionCategory::MISSING_CAPABILITY, "required capability " + std::string(to_string(req)) + " missing"); cap_invalid = true; break;
    }
    if (cap_invalid) continue;
    const RuntimeDescriptor* rt = nullptr;
    auto rit = runtime_instances_.find(inst.runtime_instance);
    if (rit != runtime_instances_.end()) rt = &rit->second;

    const bool about_runtime = q.runtime_kind != RuntimeKind::UNKNOWN || !q.runtime_family.empty() || !q.architecture.empty();
    if (about_runtime && rt == nullptr) { reject(RejectionCategory::INSUFFICIENT_EVIDENCE, "runtime is unknown"); continue; }
    if (rt != nullptr) {
      if (q.runtime_kind != RuntimeKind::UNKNOWN && rt->kind != q.runtime_kind) { reject(RejectionCategory::WRONG_RUNTIME, "wrong runtime kind"); continue; }
      if (!q.runtime_family.empty() && rt->family != q.runtime_family) { reject(RejectionCategory::WRONG_RUNTIME, "wrong runtime family"); continue; }
      if (!q.architecture.empty() && rt->architecture.empty()) { reject(RejectionCategory::INSUFFICIENT_EVIDENCE, "architecture is unknown"); continue; }
      if (!q.architecture.empty() && rt->architecture != q.architecture) { reject(RejectionCategory::ARCHITECTURE_MISMATCH, "architecture mismatch"); continue; }
    }
    if (q.backend_requirement != BackendKind::UNKNOWN && !provides_backend(inst, q.backend_requirement)) { reject(RejectionCategory::WRONG_RUNTIME, "required backend " + std::string(to_string(q.backend_requirement)) + " not provided"); continue; }
    if (const VersionVerdict verdict = version_verdict(svc.version, q.version_policy, q.minimum_api, svc.api_version, q.has_minimum_api); verdict.outcome == NegotiationOutcome::INCOMPATIBLE) {
      reject(svc.api_version < q.minimum_api ? RejectionCategory::BELOW_MIN_VERSION : RejectionCategory::INCOMPATIBLE_API, verdict.detail); continue;
    }
    if (q.has_abi_requirement && svc.abi_version.major() != q.abi_requirement.major()) { reject(RejectionCategory::INCOMPATIBLE_ABI, "ABI major mismatch"); continue; }

    CandidateScore cs;
    cs.instance_id = inst.instance_id;
    auto addf = [&](SelectionFactor f, double v) { cs.factors.push_back({f, v}); cs.total += v; };
    addf(SelectionFactor::EXACT_SERVICE_ID, (q.exact_service_id && inst.service_id == q.exact_service_id) ? 1000.0 : 0.0);
    if (static_cast<bool>(q.protocol_requirement) && q.has_protocol_version) {
      addf(SelectionFactor::EXACT_PROTOCOL, negotiated == NegotiationOutcome::EXACT ? 200.0 : 100.0);
      inexact = inexact || negotiated != NegotiationOutcome::EXACT;
    }
    addf(SelectionFactor::EXACT_API_VERSION, (q.has_minimum_api && svc.api_version == q.minimum_api) ? 200.0 : 0.0);
    addf(SelectionFactor::EXACT_ABI, (q.has_abi_requirement && svc.abi_version == q.abi_requirement) ? 150.0 : (q.has_abi_requirement && svc.abi_version.major() == q.abi_requirement.major() ? 80.0 : 0.0));
    double capn = 0;
    for (CapabilityKind req2 : q.required_capabilities) { int sat2 = 1; for (CapabilityId cid2 : inst.capabilities) { auto cit2 = capabilities_.find(cid2); if (cit2 == capabilities_.end()) continue; if (capability_satisfaction(cit2->second, req2) == -1) { sat2 = -1; break; } } if (sat2 == -1) capn += 1.0; }
    addf(SelectionFactor::CAPABILITY_COMPLETENESS, q.required_capabilities.empty() ? 100.0 : (capn / static_cast<double>(q.required_capabilities.size()) * 100.0));
    addf(SelectionFactor::READINESS, inst.readiness == Readiness::READY ? 80.0 : (inst.readiness == Readiness::PARTIALLY_READY ? 40.0 : 0.0));
    addf(SelectionFactor::HEALTH, health == Health::HEALTHY ? 80.0 : (health == Health::DEGRADED ? 40.0 : 0.0));
    addf(SelectionFactor::LOCALITY, (q.preferred_node && inst.node == q.preferred_node) ? 100.0 : 0.0);
    addf(SelectionFactor::RUNTIME_PREFERENCE, (q.preferred_runtime && inst.runtime_id == q.preferred_runtime) ? 100.0 : 0.0);
    versions.emplace_back(svc.version, result.ranked.size());  // recency is relative; it is added below
    addf(SelectionFactor::ENDPOINT_REACHABILITY, inst.reachability == Reachability::REACHABLE ? 60.0 : (inst.reachability == Reachability::DEGRADED ? 30.0 : 0.0));
    addf(SelectionFactor::FRESHNESS, inst.freshness == Freshness::CURRENT ? 100.0 : 0.0);
    addf(SelectionFactor::POLICY_PREFERENCE, q.version_policy == VersionPolicy::PREFER_RECENT ? 10.0 : 0.0);
    result.ranked.push_back(cs);
  }

  // The newest version gets 100, and each distinct older one a step less.
  std::sort(versions.begin(), versions.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
  std::size_t distinct = 0;
  std::vector<std::size_t> place(versions.size());
  for (std::size_t i = 0; i < versions.size(); ++i) place[i] = distinct += i == 0 || versions[i - 1].first < versions[i].first;
  for (std::size_t i = 0; i < versions.size(); ++i) {
    CandidateScore& cs = result.ranked[versions[i].second];
    const double recency = 100.0 * static_cast<double>(place[i]) / static_cast<double>(distinct);
    cs.factors.push_back({SelectionFactor::VERSION_RECENCY, recency});
    cs.total += recency;
  }
  std::sort(result.rejected.begin(), result.rejected.end(), [](const CandidateRejection& a, const CandidateRejection& b) { return a.instance_id < b.instance_id; });
  std::sort(result.ranked.begin(), result.ranked.end(), [](const CandidateScore& a, const CandidateScore& b) { if (a.total != b.total) return a.total > b.total; return a.instance_id < b.instance_id; });
  for (std::size_t i = 0; i < result.ranked.size(); ++i) result.ranked[i].rank = static_cast<int>(i);
  for (const CandidateScore& cs : result.ranked) result.selected.push_back(cs.instance_id);
  if (result.selected.size() > q.max_results) result.selected.resize(q.max_results);

  if (!result.ranked.empty()) {
    if (result.ranked.size() == 1) result.outcome = inexact ? QueryOutcome::FOUND_COMPATIBLE : QueryOutcome::FOUND_EXACT;
    else result.outcome = QueryOutcome::FOUND_MULTIPLE;
  } else if (reasons.empty()) {
    result.outcome = saw_former ? QueryOutcome::STALE_ONLY : QueryOutcome::NOT_FOUND;
  } else {
    // "Only" says that one thing is wrong with every current instance.
    result.outcome = reasons.size() == 1 ? *reasons.begin() : QueryOutcome::INSUFFICIENT_EVIDENCE;
  }

  std::ostringstream why;
  why << "outcome " << to_string(result.outcome) << ": " << result.ranked.size() << " candidates, " << result.rejected.size() << " rejected";
  if (!result.ranked.empty()) {
    const CandidateScore& best = result.ranked.front();
    why << "; selected ServiceInstanceId " << best.instance_id.value() << " for";
    for (const auto& [factor, value] : best.factors) if (value != 0.0) why << ' ' << to_string(factor) << '=' << value;
  }
  constexpr std::size_t kListed = 16;
  for (std::size_t i = 0; i < result.rejected.size() && i < kListed; ++i)
    why << "; rejected ServiceInstanceId " << result.rejected[i].instance_id.value() << ": " << result.rejected[i].detail;
  if (result.rejected.size() > kListed) why << "; and " << result.rejected.size() - kListed << " more";
  result.explanation = why.str();
  return result;
}

RegistryResult Registry::query_and_account(const RegistryQuery& q) {
  std::lock_guard<std::recursive_mutex> lk(mtx_);
  RegistryResult r = query(q);
  ++accounting_.queries;
  if (r.outcome == QueryOutcome::FOUND_EXACT) ++accounting_.exact_hits;
  else if (r.outcome == QueryOutcome::FOUND_MULTIPLE || r.outcome == QueryOutcome::FOUND_COMPATIBLE) ++accounting_.compatible_hits;
  else if (r.outcome == QueryOutcome::STALE_ONLY) ++accounting_.stale_only;
  else if (r.outcome == QueryOutcome::UNREADY_ONLY) ++accounting_.unready_only;
  else if (r.outcome == QueryOutcome::INCOMPATIBLE_ONLY) ++accounting_.incompatible;
  else ++accounting_.misses;
  return r;
}

}  // namespace runtimeregistry