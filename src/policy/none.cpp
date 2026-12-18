// Never migrates. With the numa backend this is the static first-touch baseline (B1) plus
// monitoring cost; with shadow/replay it measures the signal pipeline alone.
#include "policy/policies.h"

namespace tierd {
namespace {

class NonePolicy : public Policy {
 public:
  void decide(const EpochCtx&, Decision& out) override { out.clear(); }
  const char* name() const override { return "none"; }
};

}  // namespace

std::unique_ptr<Policy> make_none_policy() { return std::make_unique<NonePolicy>(); }

}  // namespace tierd
