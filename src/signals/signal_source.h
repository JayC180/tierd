// Signal source interface. See docs/architecture.md section 5.
#pragma once

#include <string>
#include <vector>

#include "common/types.h"

namespace tierd {

class SignalSource {
 public:
  virtual ~SignalSource() = default;
  virtual bool open(std::string* err) = 0;
  // Non-blocking. Appends new events to `out`. `now_ns` is the loop's current time;
  // live sources may ignore it for stamping (the runner re-stamps live events).
  virtual void poll(uint64_t now_ns, std::vector<AccessEvent>& out) = 0;
  virtual bool exhausted() const { return false; }
  virtual uint64_t lost() const { return 0; }  // samples the source knows it dropped
  virtual const char* name() const = 0;
};

}  // namespace tierd
