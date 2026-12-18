#include "signals/trace_io.h"

#include <cstring>

namespace tierd {
namespace {
constexpr size_t kBlockRecs = 1 << 16;
}

TraceWriter::~TraceWriter() {
  if (f_) std::fclose(f_);
}

bool TraceWriter::open(const std::string& path, const std::vector<Range>& ranges,
                       uint64_t epoch_ns, std::string* err) {
  f_ = std::fopen(path.c_str(), "wb");
  if (!f_) {
    *err = "cannot open trace output " + path;
    return false;
  }
  // Large stdio buffer: events arrive in bursts.
  std::setvbuf(f_, nullptr, _IOFBF, 1 << 20);
  TraceHeader h;
  std::memset(&h, 0, sizeof h);
  std::memcpy(h.magic, "TIERTRC1", 8);
  h.version = 1;
  h.nranges = uint32_t(ranges.size());
  h.epoch_ns = epoch_ns;
  bool ok = std::fwrite(&h, sizeof h, 1, f_) == 1;
  for (const Range& r : ranges) {
    uint64_t pair[2] = {r.start, r.end};
    ok = ok && std::fwrite(pair, sizeof pair, 1, f_) == 1;
  }
  if (!ok) *err = "failed writing trace header";
  return ok;
}

void TraceWriter::write(const AccessEvent& ev) {
  if (!f_) return;
  TraceRec r;
  std::memset(&r, 0, sizeof r);
  r.t_ns = ev.t_ns;
  r.vaddr = ev.vaddr;
  r.weight = ev.weight;
  r.kind = uint8_t(ev.kind);
  std::fwrite(&r, sizeof r, 1, f_);
}

TraceSource::~TraceSource() {
  if (f_) std::fclose(f_);
}

bool TraceSource::open(std::string* err) {
  f_ = std::fopen(path_.c_str(), "rb");
  if (!f_) {
    *err = "cannot open trace " + path_;
    return false;
  }
  TraceHeader h;
  if (std::fread(&h, sizeof h, 1, f_) != 1 || std::memcmp(h.magic, "TIERTRC1", 8) != 0 ||
      h.version != 1) {
    *err = "not a TIERTRC1 v1 trace: " + path_;
    return false;
  }
  epoch_ns_ = h.epoch_ns;
  for (uint32_t i = 0; i < h.nranges; ++i) {
    uint64_t pair[2];
    if (std::fread(pair, sizeof pair, 1, f_) != 1) {
      *err = "truncated trace header: " + path_;
      return false;
    }
    ranges_.push_back(Range{pair[0], pair[1]});
  }
  buf_.reserve(kBlockRecs);
  refill();
  return true;
}

bool TraceSource::refill() {
  buf_.resize(kBlockRecs);
  size_t got = std::fread(buf_.data(), sizeof(TraceRec), kBlockRecs, f_);
  buf_.resize(got);
  pos_ = 0;
  if (got < kBlockRecs) eof_ = true;
  return got > 0;
}

void TraceSource::poll(uint64_t now_ns, std::vector<AccessEvent>& out) {
  for (;;) {
    while (pos_ < buf_.size()) {
      const TraceRec& r = buf_[pos_];
      if (r.t_ns >= now_ns) return;
      AccessEvent ev;
      ev.t_ns = r.t_ns;
      ev.vaddr = r.vaddr;
      ev.weight = r.weight;
      ev.kind = AccessKind(r.kind);
      out.push_back(ev);
      ++pos_;
    }
    if (eof_) return;
    refill();
    if (buf_.empty()) return;
  }
}

}  // namespace tierd
