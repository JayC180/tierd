#include "policy/policies.h"
#include "policy/policy.h"

namespace tierd {

std::unique_ptr<Policy> make_policy(const std::string& name) {
  if (name == "none") return make_none_policy();
  if (name == "threshold") return make_threshold_policy();
  if (name == "recency") return make_recency_policy();
  if (name == "topk") return make_topk_policy();
  if (name == "adaptive") return make_adaptive_policy();
  if (name == "pingpong") return make_pingpong_policy();
  return nullptr;
}

std::vector<std::string> policy_names() { return {"none", "threshold", "recency", "topk", "adaptive", "pingpong"}; }

}  // namespace tierd
