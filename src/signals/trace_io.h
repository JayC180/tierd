// Binary trace of ingested events, for record/replay (docs/architecture.md section 5).
//
// File layout (little endian):
//   TraceHeader, then nranges * {uint64 start, uint64 end}, then TraceRec records.
#pragma once

#include <cstdint>
#include <cstdio>
#include <string>
#include <utility>
#include <vector>

#include "signals/signal_source.h"
#include "state/page_table.h"

namespace tierd {

struct TraceHeader {
  char magic[8];       // "TIERTRC1"
  uint32_t version;    // 1
  uint32_t nranges;
  uint64_t epoch_ns;   // epoch length of the recording run (replay default)
  uint64_t reserved[4];
};
static_assert(sizeof(TraceHeader) == 56, "TraceHeader layout");

struct TraceRec {
  uint64_t t_ns;
  uint64_t vaddr;
  uint32_t weight;
  uint8_t kind;
  uint8_t pad[3];
};
static_assert(sizeof(TraceRec) == 24, "TraceRec layout");

class TraceWriter {
 public:
  ~TraceWriter();
  bool open(const std::string& path, const std::vector<Range>& ranges, uint64_t epoch_ns,
            std::string* err);
  void write(const AccessEvent& ev);

 private:
  std::FILE* f_ = nullptr;
};

class TraceSource : public SignalSource {
 public:
  explicit TraceSource(std::string path) : path_(std::move(path)) {}
  ~TraceSource() override;

  bool open(std::string* err) override;
  // Releases every event with t_ns < now_ns.
  void poll(uint64_t now_ns, std::vector<AccessEvent>& out) override;
  bool exhausted() const override { return eof_ && pos_ >= buf_.size(); }
  const char* name() const override { return "trace"; }

  const std::vector<Range>& ranges() const { return ranges_; }
  uint64_t epoch_ns() const { return epoch_ns_; }

 private:
  bool refill();

  std::string path_;
  std::FILE* f_ = nullptr;
  std::vector<Range> ranges_;
  uint64_t epoch_ns_ = 0;
  std::vector<TraceRec> buf_;
  size_t pos_ = 0;
  bool eof_ = false;
};

}  // namespace tierd
