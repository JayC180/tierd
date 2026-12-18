// Factories for the built-in policies (implemented one per .cpp file).
#pragma once

#include <memory>

#include "policy/policy.h"

namespace tierd {

std::unique_ptr<Policy> make_none_policy();
std::unique_ptr<Policy> make_threshold_policy();
std::unique_ptr<Policy> make_recency_policy();
std::unique_ptr<Policy> make_topk_policy();
std::unique_ptr<Policy> make_adaptive_policy();
std::unique_ptr<Policy> make_pingpong_policy();

}  // namespace tierd
