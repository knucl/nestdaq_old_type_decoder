#include <fstream>
#include <iomanip>
#include <iostream>
#include <unordered_map>
#include <map>
#include <iterator>
#include <cstdint>
#include <vector>

#include "TFile.h"
#include "TString.h"
#include "TTree.h"

#include "AmQStrTdcData_RM.h"
#include "FileSinkHeader.h"
#include "FileSinkTrailer.h"
#include "FilterHeader.h"
#include "HeartbeatFrameHeader.h"
#include "SubTimeFrameHeader.h"
#include "TimeFrameHeader.h"

using namespace std;

enum {
	kFileSinkHeader,
  kTimeFrame,
  kSubTimeFrame,
  kFilter,
  kHeartbeatFrame,
  kFileSinkTrailer,
  kNumHeaderType
};
enum {
  kAmQData,
  kAmQHeartbeat,
  kAmQHeartbeat2nd,
  kAmQTrailer,
  kAmQThrottlingT1Start,
  kAmQThrottlingT1End,
  kAmQThrottlingT2Start,
  kAmQThrottlingT2End,
  kAmQStreamingRM
};
enum {
  kHRTDC = 5,
  kLRTDC = 6,
  kNumFETypes = 2
};

constexpr uint64_t kMagicWords[kNumHeaderType] = {FileSinkHeader::v1::MAGIC,
																									TimeFrame::v1::MAGIC,
                                                  SubTimeFrame::v1::MAGIC,
																									Filter::v1::MAGIC,
																									HeartbeatFrame::MAGIC,
																									FileSinkTrailer::v1::MAGIC};
constexpr int kDataSize[kNumHeaderType] = {38, 3, 6, 7, 2, 38};

constexpr uint32_t kHbFrameMask = 0x00ffffff;
constexpr uint32_t kHbFrameHalfRange = 0x00800000;

// Track observed intervals until EOF instead of diagnosing adjacent arrivals.
// Use signed, unwrapped positions: delayed frames may precede the first arrival.
// Assumption: reordering/discontinuities are less than half the 24-bit cycle.
struct FrameCoverage {
  bool initialized = false;
  int64_t highest = 0;
  std::map<int64_t, int64_t> ranges;
};
unordered_map<uint32_t, FrameCoverage> frameCoverageByFem;

void CheckFrameNumber(uint32_t femId, uint32_t frameNumber) {
  frameNumber &= kHbFrameMask;
  auto& coverage = frameCoverageByFem[femId];
  int64_t position = frameNumber;
  if (coverage.initialized) {
    const uint32_t delta =
        (frameNumber - (static_cast<uint32_t>(coverage.highest) & kHbFrameMask))
        & kHbFrameMask;
    position = coverage.highest + (delta < kHbFrameHalfRange
        ? static_cast<int64_t>(delta)
        : static_cast<int64_t>(delta) - (int64_t{1} << 24));
  } else {
    coverage.initialized = true;
    coverage.highest = position;
  }
  if (position > coverage.highest) coverage.highest = position;

  auto& ranges = coverage.ranges;
  auto next = ranges.upper_bound(position);
  auto current = ranges.end();
  if (next != ranges.begin()) {
    auto previous = std::prev(next);
    if (position <= previous->second) return; // duplicate META frame
    if (position == previous->second + 1) {
      previous->second = position;
      current = previous;
    }
  }
  if (current == ranges.end())
    current = ranges.emplace(position, position).first;
  if (next != ranges.end() && next->first == current->second + 1) {
    current->second = next->second;
    ranges.erase(next);
  }
}

void ReportFrameGaps() {
  // Only internal gaps in the observed input are knowable. Do not infer missing
  // frames before the first or after the last observed frame for an FE.
  for (const auto& entry : frameCoverageByFem) {
    const auto& ranges = entry.second.ranges;
    if (ranges.empty()) continue;
    auto previous = ranges.begin();
    for (auto current = std::next(previous); current != ranges.end(); ++current) {
      const auto delta = current->first - previous->second;
      cerr << Form(
          "Frame gap (EOF coverage): FEM=%08x previous=%u current=%u",
          entry.first,
          static_cast<uint32_t>(previous->second) & kHbFrameMask,
          static_cast<uint32_t>(current->first) & kHbFrameMask)
          << " delta=" << delta << " missing=" << (delta - 1) << endl;
      previous = current;
    }
  }
}

void PrintThrottlingEvent(int eventType, uint32_t femId, uint32_t timeFrameId,
                          const char* section, int wordIndex, int ch) {
  const char* eventName = nullptr;
  switch (eventType) {
    case kAmQThrottlingT1Start: eventName = "T1 start"; break;
    case kAmQThrottlingT1End:   eventName = "T1 end";   break;
    case kAmQThrottlingT2Start: eventName = "T2 start"; break;
    case kAmQThrottlingT2End:   eventName = "T2 end";   break;
    default: return;
  }

  cout << Form(
      "Throttling %s: section=%s FEM=%08x IP=%u.%u.%u.%u TF=%u word=%d ch=%d",
      eventName,
      section,
      femId,
      (femId >> 24) & 0xff,
      (femId >> 16) & 0xff,
      (femId >>  8) & 0xff,
      femId & 0xff,
      timeFrameId,
      wordIndex,
      ch)
      << endl;
}

struct ThrottlingTree {
  enum Section : uint8_t { Meta = 0, Slice = 1 };
  ULong64_t meta_index = 0, raw_word = 0;
  uint32_t ip_addr = 0, tf_id = 0, word_index = 0;
  int32_t slice_index = -1;
  int32_t ch = -1;
  uint8_t level = 0, section = Meta;
  bool is_start = false;
  TTree tree{"tree4", "T1/T2 throttling markers in META and slices"};

  ThrottlingTree() {
    tree.Branch("meta_index", &meta_index, "meta_index/l");
    tree.Branch("ip_addr", &ip_addr, "ip_addr/i");
    tree.Branch("ch", &ch, "ch/I");
    tree.Branch("tf_id", &tf_id, "tf_id/i");
    tree.Branch("level", &level, "level/b");
    tree.Branch("is_start", &is_start, "is_start/O");
    tree.Branch("section", &section, "section/b");
    tree.Branch("slice_index", &slice_index, "slice_index/I");
    tree.Branch("word_index", &word_index, "word_index/i");
    tree.Branch("raw_word", &raw_word, "raw_word/l");
  }

  void Record(int eventType, uint32_t femId, uint32_t femType, uint32_t timeFrameId,
              ULong64_t metaIndex, Section origin, int32_t wordIndex,
              uint64_t word, int32_t sliceIndex = -1) {
    switch (eventType) {
      case kAmQThrottlingT1Start: level = 1; is_start = true;  break;
      case kAmQThrottlingT1End:   level = 1; is_start = false; break;
      case kAmQThrottlingT2Start: level = 2; is_start = true;  break;
      case kAmQThrottlingT2End:   level = 2; is_start = false; break;
      default: return;
    }
    meta_index = metaIndex;
    ip_addr = femId;
    // Channel layout differs between the low- and high-resolution TDC.
    ch = -1;
    if (femType == kLRTDC) ch = (word >> 50) & 0xffu;
    if (femType == kHRTDC) ch = (word >> 51) & 0x7fu;
    tf_id = timeFrameId;
    section = origin;
    word_index = wordIndex;
    raw_word = word;
    slice_index = sliceIndex;
    tree.Fill();
    PrintThrottlingEvent(eventType, femId, timeFrameId,
                         origin == Meta ? "META" : "SLICE", wordIndex, ch);
  }
};

bool read_u64_le(istream& is, uint64_t& out) {
  unsigned char b[8];
  if (!is.read(reinterpret_cast<char*>(b), 8)) return false;
  out = (uint64_t)b[0]
     | ((uint64_t)b[1] << 8)
     | ((uint64_t)b[2] << 16)
     | ((uint64_t)b[3] << 24)
     | ((uint64_t)b[4] << 32)
     | ((uint64_t)b[5] << 40)
     | ((uint64_t)b[6] << 48)
     | ((uint64_t)b[7] << 56);
  return true;
}

int CheckHeader(uint64_t buf) {
	for (int i = 0; i < kNumHeaderType; ++i) {
		if (buf == kMagicWords[i]) {
			return i;
		}
	}
	return -1;
}

void ReadExact(istream* ifs, void* dst, size_t n) {
  if (!ifs->read(reinterpret_cast<char*>(dst), (streamsize)n))
    throw runtime_error("EOF/IO error");
}

int CheckAMANEQHeader(AmQStrTdc::Data::v1::Bits bits) {
  namespace AmQ = AmQStrTdc::Data::v1;
  auto head = bits.head;
  if (head == AmQ::HeadTypes::Data) {
    return kAmQData;
  } else if (head == AmQ::HeadTypes::Heartbeat) {
    return kAmQHeartbeat;
  } else if (head == AmQ::HeadTypes::Heartbeat2nd) {
    return kAmQHeartbeat2nd;
  } else if (head == AmQ::HeadTypes::Trailer) {
    return kAmQTrailer;
  } else if (head == AmQ::HeadTypes::ThrottlingT1Start) {
    return kAmQThrottlingT1Start;
  } else if (head == AmQ::HeadTypes::ThrottlingT1End) {
    return kAmQThrottlingT1End;
  } else if (head == AmQ::HeadTypes::ThrottlingT2Start) {
    return kAmQThrottlingT2Start;
  } else if (head == AmQ::HeadTypes::ThrottlingT2End) {
    return kAmQThrottlingT2End;
  } else if (head == AmQ::HeadTypes::StreamingRM) {
    return kAmQStreamingRM;
  }
  return -1;
}

struct StfMetaTree {
  uint32_t ip_addr = 0;
  uint32_t tf_id   = 0;
  uint32_t payload_bytes = 0;
  TTree tree{"tree2", "STFs with the META bit set"};

  StfMetaTree() {
    tree.Branch("ip_addr", &ip_addr, "ip_addr/i");
    tree.Branch("tf_id",   &tf_id,   "tf_id/i");
    tree.Branch("payload_bytes", &payload_bytes, "payload_bytes/i");
  }

  void FillIfMeta(const SubTimeFrame::v1::Header& stf,
                  const HeartbeatFrame::Header& hbf) {
    if ((stf.type & SubTimeFrame::v1::META) == 0) {
      return;
    }
    ip_addr = stf.femId;
    tf_id   = stf.timeFrameId;
    if (hbf.length < sizeof(HeartbeatFrame::Header)) {
      throw runtime_error("Invalid HBF length for STF_META");
    }
    // Exclude the HBF header, but count the heartbeat delimiter words.
    payload_bytes = hbf.length - sizeof(HeartbeatFrame::Header);
    tree.Fill();
  }
};

struct HbdTree {
  ULong64_t meta_index = 0;
  uint32_t tf_id = 0, n_triggers = 0;
  vector<uint32_t> ip_addr, hbf_number, generated_size, transferred_size;
  vector<uint16_t> hb_flags, laccp_offset, user_reg;
  vector<uint8_t> hbd_valid;
  TTree tree{"tree3", "Heartbeat delimiters from TF_META"};

  HbdTree() {
    tree.Branch("meta_index", &meta_index, "meta_index/l");
    tree.Branch("tf_id", &tf_id, "tf_id/i");
    tree.Branch("n_triggers", &n_triggers, "n_triggers/i");
    tree.Branch("ip_addr", &ip_addr);
    tree.Branch("hbf_number", &hbf_number);
    tree.Branch("hb_flags", &hb_flags);
    tree.Branch("laccp_offset", &laccp_offset);
    tree.Branch("generated_size", &generated_size);
    tree.Branch("transferred_size", &transferred_size);
    tree.Branch("user_reg", &user_reg);
    tree.Branch("hbd_valid", &hbd_valid);
  }

  void Begin(uint32_t id, uint32_t triggers) {
    tf_id = id;
    n_triggers = triggers;
    ip_addr.clear();
    hbf_number.clear();
    hb_flags.clear();
    laccp_offset.clear();
    generated_size.clear();
    transferred_size.clear();
    user_reg.clear();
    hbd_valid.clear();
  }

  void AddFE(uint32_t fem, const AmQStrTdc::Data::v1::Bits& hbd1,
             const AmQStrTdc::Data::v1::Bits& hbd2, uint8_t valid) {
    ip_addr.push_back(fem);
    hbf_number.push_back((valid & 1u) ? hbd1.hbframe : 0);
    hb_flags.push_back((valid & 1u) ? hbd1.hbflag : 0);
    laccp_offset.push_back((valid & 1u) ? hbd1.toffset : 0);
    generated_size.push_back((valid & 2u) ? hbd2.geneSize : 0);
    transferred_size.push_back((valid & 2u) ? hbd2.transSize : 0);
    user_reg.push_back((valid & 2u) ? hbd2.userReg : 0);
    hbd_valid.push_back(valid);
  }
};

int ReadMeta(int n_fe, ifstream* ifs, StfMetaTree& stf_meta, HbdTree& hbd,
             ThrottlingTree& throttling) {
  uint64_t buf;
  SubTimeFrame::v1::Header  h_stf{};
  HeartbeatFrame::Header    h_hbf{};
	AmQStrTdc::Data::v1::Bits h_amq{};
  for (int i = 0; i < n_fe; ++i) {
    // SUBTIME
    read_u64_le(*ifs, buf);
	  auto flag = CheckHeader(buf);
    if (flag != kSubTimeFrame) {
      cerr << Form("Unexpected flag (ReadMeta): %d != %d", flag, kSubTimeFrame) << endl;
      return -1;
    }
    ReadExact(ifs, reinterpret_cast<char*>(&h_stf) + sizeof(uint64_t), sizeof(SubTimeFrame::v1::Header) - sizeof(uint64_t));
    // HRTBEAT
    read_u64_le(*ifs, buf);
	  flag = CheckHeader(buf);
    if (flag != kHeartbeatFrame) {
      cerr << Form("Unexpected flag (ReadMeta): %d != %d", flag, kHeartbeatFrame) << endl;
      return -1;
    }
    ReadExact(ifs, reinterpret_cast<char*>(&h_hbf) + sizeof(uint64_t), sizeof(HeartbeatFrame::Header) - sizeof(uint64_t));
    stf_meta.FillIfMeta(h_stf, h_hbf);
    auto length = h_hbf.length / 8 - kDataSize[kHeartbeatFrame];
    AmQStrTdc::Data::v1::Bits hbd1{}, hbd2{};
    uint8_t valid = 0;
    for (int k = 0; k < length; ++k) {
      if (!read_u64_le(*ifs, buf)) throw runtime_error("Truncated META HBF payload");
      memcpy(&h_amq, &buf, 8);
      auto amq_flag = CheckAMANEQHeader(h_amq);
      throttling.Record(amq_flag, h_stf.femId, h_stf.femType, h_stf.timeFrameId,
                        hbd.meta_index, ThrottlingTree::Meta, k, buf);
      // A throttled STF can contain additional heartbeat words in its META
      // payload.  Only the first word of the final heartbeat delimiter pair
      // represents the HBF being summarized here; do not mix embedded frames
      // into the continuity check.
      const bool isFinalHeartbeat = (amq_flag == kAmQHeartbeat) && (k + 2 == length);
      if (isFinalHeartbeat) {
        CheckFrameNumber(h_stf.femId, h_amq.hbframe);
      }
      // Only inspect the final delimiter slots, not earlier embedded HBDs.
      if (isFinalHeartbeat || (amq_flag == kAmQHeartbeat && k + 1 == length)) {
        hbd1 = h_amq;
        valid |= 1u;
      } else if (amq_flag == kAmQHeartbeat2nd && k + 1 == length) {
        hbd2 = h_amq;
        valid |= 2u;
      }
    }
    hbd.AddFE(h_stf.femId, hbd1, hbd2, valid);
  }
  return 0;
}

int main(int argc, char* argv[]) {
  if (argc != 3) {
    cerr << "./bin [input.dat] [output.root]" << endl;
    return -1;
  }
  auto in_name  = TString(argv[1]);
  auto out_name = TString(argv[2]);

  ifstream ifs(in_name);
  if (!ifs) {
    cerr << "failed to open " << in_name << endl;
    return -1;
  }

	auto out_file = TFile(out_name, "recreate");
  ULong64_t run_number = 0;
  Long64_t start_unixtime = 0, stop_unixtime = 0;
  bool has_header = false, has_trailer = false;
  TTree run_info{"run_info", "FileSink run number and timestamps"};
  run_info.Branch("run_number", &run_number, "run_number/l");
  run_info.Branch("start_unixtime", &start_unixtime, "start_unixtime/L");
  run_info.Branch("stop_unixtime", &stop_unixtime, "stop_unixtime/L");
  run_info.Branch("has_header", &has_header, "has_header/O");
  run_info.Branch("has_trailer", &has_trailer, "has_trailer/O");
	auto out_tree = TTree("tree", "tree");
  auto out_tree1 = TTree("tree1", "tag");
  StfMetaTree stf_meta;
  HbdTree hbd;
  ThrottlingTree throttling;
// filter
  uint32_t frame_number;
  uint32_t laccp_offset;
  uint32_t hb_flags;
  uint16_t flt_type;
  uint32_t n_triggers;
  uint32_t worker_id;
  uint32_t elapse_time;
  uint64_t flt_sec;
  uint64_t flt_usec;
  uint16_t tth_type;
  uint32_t trg_time;
  vector<uint32_t> trg_type;
// hit
  int n_hits;
  vector<uint32_t> fem_type;
  vector<uint32_t> ip_addr;
  vector<uint8_t>  ip2;
  vector<uint8_t>  ip3;
  vector<uint64_t> tdc;
  vector<uint64_t> tot;
  vector<uint64_t> ch;
  vector<uint64_t> data_type;
  out_tree.Branch("meta_index",   &hbd.meta_index, "meta_index/l");
  out_tree.Branch("frame_number", &frame_number, "frame_number/i");
  out_tree.Branch("laccp_offset", &laccp_offset, "laccp_offset/i");
  out_tree.Branch("hb_flags",     &hb_flags,     "hb_flags/i");
  out_tree.Branch("flt_type",     &flt_type,    "flt_type/s");
  out_tree.Branch("n_triggers",   &n_triggers,  "n_triggers/i");
  out_tree.Branch("worker_id",    &worker_id,   "worker_id/i");
  out_tree.Branch("elapse_time",  &elapse_time, "elapse_time/i");
  out_tree.Branch("flt_sec",      &flt_sec,     "flt_sec/l");
  out_tree.Branch("flt_usec",     &flt_usec,    "flt_usec/l");
  out_tree.Branch("tth_type",     &tth_type,    "tth_type/s");
  out_tree.Branch("trg_time",     &trg_time,    "trg_time/i");
  out_tree.Branch("trg_type",     &trg_type);
  out_tree.Branch("fem_type",     &fem_type);
  out_tree.Branch("n_hits",       &n_hits,       "n_hits/I");
  out_tree.Branch("ip_addr",      &ip_addr);
  out_tree.Branch("ip2",          &ip2);
  out_tree.Branch("ip3",          &ip3);
  out_tree.Branch("tdc",          &tdc);
  out_tree.Branch("tot",          &tot);
  out_tree.Branch("ch",           &ch);
  out_tree.Branch("data_type",    &data_type);
 
  int rm_ch;
  int spill_id;
  int event_id;
  int rm_tdc;
  out_tree1.Branch("frame_number", &frame_number, "frame_number/i");
  out_tree1.Branch("ch",           &rm_ch,        "ch/I");
  out_tree1.Branch("spill_id",     &spill_id,     "spill_id/I");
  out_tree1.Branch("event_id",     &event_id,     "event_id/I");
  out_tree1.Branch("tdc",          &rm_tdc,       "tdc/I");

  uint64_t buf;
  uint32_t tf_id_from_tf = 0;
  FileSinkHeader::v1::Header   h_fsh{};
  TimeFrame::v1::Header        h_tf{};
  SubTimeFrame::v1::Header     h_stf{};
	Filter::v1::Header           h_flt{};
  Filter::v1::TrgTimeHeader    h_tth{};
  Filter::v1::TrgTime          h_tt{};
  HeartbeatFrame::Header       h_hbf{};
	FileSinkTrailer::v1::Trailer h_fst{};
	AmQStrTdc::Data::v1::Bits    h_amq{};
  int tmp_ip_addr;
  int tmp_ip2;
  int tmp_ip3;
  vector<uint32_t> tmp_trg_time;
  int n_tf = 0;
  while (read_u64_le(ifs, buf)) {
		auto flag = CheckHeader(buf);
//cerr << "data: " << hex << buf << endl;
//cerr << "flag: " << dec << flag << endl;
		if (flag == -1) {
			cerr << "Invalid magic word: " << hex << buf << endl;
			break;
		}
		if (flag == kFileSinkHeader) {
    	ReadExact(&ifs, reinterpret_cast<char*>(&h_fsh) + sizeof(uint64_t), sizeof(FileSinkHeader::v1::Header) - sizeof(uint64_t));
      has_header = true;
      run_number = h_fsh.runNumber;
      start_unixtime = h_fsh.startUnixtime;
		  cout << "FairMQ device type: " << h_fsh.fairMQDeviceType << endl;
		  cout << "Run number: "         << h_fsh.runNumber        << endl;
		  tm tm = *localtime(&h_fsh.startUnixtime);
      cout << "Start: " << put_time(&tm, "%Y-%m-%d %H:%M:%S %Z") << endl;
    } else if (flag == kTimeFrame) {
    	ReadExact(&ifs, reinterpret_cast<char*>(&h_tf) + sizeof(uint64_t), sizeof(TimeFrame::v1::Header) - sizeof(uint64_t));
      auto n_fe = h_tf.numSource;
      // FLTLOGI
      read_u64_le(ifs, buf);
		  flag = CheckHeader(buf);
      if (flag != kFilter) {
        cerr << Form("Unexpected flag: %d != %d, position: %d", flag, kFilter, ifs.tellg()) << endl;
        return -1;
      }
      ReadExact(&ifs, reinterpret_cast<char*>(&h_flt) + sizeof(uint64_t), sizeof(Filter::Header) - sizeof(uint64_t));
      flt_type    = h_flt.type;
//           tf_id       = h_flt.timeFrameId;
      n_triggers  = h_flt.numTrigs;
      worker_id   = h_flt.workerId;
//      auto n_messages  = h_flt.numMessages;
      elapse_time = h_flt.elapseTime;
      flt_sec     = h_flt.timeSec;
      flt_usec    = h_flt.timeUSec;
      tmp_trg_time.clear();
      trg_type.clear();
      tmp_trg_time.resize(n_triggers);
      trg_type.resize(n_triggers);
//cerr << Form("%d %d %d %d %d %d %d %d %d %d", h_flt.length, h_flt.hLength, h_flt.type, h_flt.timeFrameId, h_flt.numTrigs, h_flt.workerId, h_flt.numMessages, h_flt.elapseTime, h_flt.timeSec, h_flt.timeUSec) << endl;
      // TRGTIME
      ReadExact(&ifs, reinterpret_cast<char*>(&h_tth), sizeof(Filter::TrgTimeHeader));
      tth_type = h_tth.type;
//cerr << Form("%d %d %d", h_tth.length, h_tth.hLength, h_tth.type) << endl;
      for (int i = 0; i < n_triggers; ++i) {
        read_u64_le(ifs, buf);
        memcpy(&h_tt, &buf, 8);
        tmp_trg_time[i] = h_tt.time * 4;
        trg_type[i] = h_tt.type & 0x00ffffffu;
			}
      hbd.Begin(h_tf.timeFrameId, n_triggers);
      if (ReadMeta(n_fe, &ifs, stf_meta, hbd, throttling) != 0) return -1;
      hbd.tree.Fill();
      for (int i = 0; i < n_triggers; ++i) {
        fem_type.clear();
        ip_addr.clear();
        ip2.clear();
        ip3.clear();
        tdc.clear();
        tot.clear();
        ch.clear();
        data_type.clear();
        // TIMEFRM
        read_u64_le(ifs, buf);
		    flag = CheckHeader(buf);
        if (flag != kTimeFrame) {
          cerr << Form("Unexpected flag: %d != %d", flag, kTimeFrame) << endl;
          return -1;
        }
    	  ReadExact(&ifs, reinterpret_cast<char*>(&h_tf) + sizeof(uint64_t), sizeof(TimeFrame::v1::Header) - sizeof(uint64_t));
        n_fe = h_tf.numSource;
        for (int j = 0; j < n_fe; ++j) {
          // SUBTIME
          read_u64_le(ifs, buf);
		      flag = CheckHeader(buf);
          if (flag != kSubTimeFrame) {
            cerr << Form("Unexpected flag: %d != %d", flag, kSubTimeFrame) << endl;
            return -1;
          }
    	    ReadExact(&ifs, reinterpret_cast<char*>(&h_stf) + sizeof(uint64_t), sizeof(SubTimeFrame::v1::Header) - sizeof(uint64_t));
          fem_type.push_back(h_stf.femType);
          tmp_ip_addr = h_stf.femId;
          tmp_ip2 = (tmp_ip_addr >> 8) & 0xFF;
          tmp_ip3 = (tmp_ip_addr >> 0) & 0xFF;
          // HRTBEAT
          read_u64_le(ifs, buf);
		      flag = CheckHeader(buf);
          if (flag != kHeartbeatFrame) {
            cerr << Form("Unexpected flag: %d != %d", flag, kHeartbeatFrame) << endl;
            return -1;
          }
          ReadExact(&ifs, reinterpret_cast<char*>(&h_hbf) + sizeof(uint64_t), sizeof(HeartbeatFrame::Header) - sizeof(uint64_t));
          stf_meta.FillIfMeta(h_stf, h_hbf);
          auto length = h_hbf.length / 8 - kDataSize[kHeartbeatFrame];
          for (int k = 0; k < length; ++k) {
            read_u64_le(ifs, buf);
            memcpy(&h_amq, &buf, 8);
            auto amq_flag = CheckAMANEQHeader(h_amq);
            if (amq_flag == kAmQData) {
              if (fem_type.back() == kLRTDC) {
                tdc.push_back(h_amq.tdc);
                tot.push_back(h_amq.tot);
                ch.push_back(h_amq.ch);
                data_type.push_back(h_amq.dtype);
              } else if (fem_type.back() == kHRTDC) {
                tdc.push_back(h_amq.hrtdc);
                tot.push_back(h_amq.hrtot);
                ch.push_back(h_amq.hrch);
                data_type.push_back(h_amq.hrdtype);
              }
              ip_addr.push_back(tmp_ip_addr);
              ip2.push_back(tmp_ip2);
              ip3.push_back(tmp_ip3);
            } else if (amq_flag == kAmQHeartbeat) {
              hb_flags     = h_amq.hbflag;
//cerr << tmp_ip3 << " " << hb_flags << endl;
              laccp_offset = h_amq.toffset;
              frame_number = h_amq.hbframe;
            } else if (amq_flag == kAmQHeartbeat2nd) {
            } else if (amq_flag == kAmQThrottlingT1Start ||
                       amq_flag == kAmQThrottlingT1End   ||
                       amq_flag == kAmQThrottlingT2Start ||
                       amq_flag == kAmQThrottlingT2End) {
              throttling.Record(amq_flag, h_stf.femId, h_stf.femType, h_stf.timeFrameId,
                                hbd.meta_index, ThrottlingTree::Slice, k, buf, i);
            } else if (amq_flag == kAmQStreamingRM) {
              rm_ch    = h_amq.rmch;
              spill_id = h_amq.spillID;
              event_id = h_amq.eventID;
              rm_tdc   = h_amq.rmtdc;
              out_tree1.Fill();
              tdc.push_back(h_amq.rmtdc);
              tot.push_back(UINT64_MAX);
              ch.push_back(UINT64_MAX);
              data_type.push_back(UINT64_MAX);
            } else if (amq_flag == -1) {
              cerr << "Invalid header: " << hex << h_amq.head << endl;
              return -1;
            }
          }
        }
        n_hits = tdc.size();
        trg_time = tmp_trg_time[i];
        out_tree.Fill();
      }
      ++hbd.meta_index;
		} else if (flag == kFileSinkTrailer) {
    	ReadExact(&ifs, reinterpret_cast<char*>(&h_fst) + sizeof(uint64_t),
	  					  sizeof(FileSinkTrailer::v1::Trailer) - sizeof(uint64_t));
      has_trailer = true;
      if (!has_header) run_number = h_fst.runNumber;
      if (start_unixtime == 0) start_unixtime = h_fst.startUnixtime;
      stop_unixtime = h_fst.stopUnixtime;
		  tm tm = *localtime(&h_fst.stopUnixtime);
      cout << "Stop: " << put_time(&tm, "%Y-%m-%d %H:%M:%S %Z") << endl;
		}
	}
  ReportFrameGaps();
  run_info.Fill();
  out_file.Write();
  return 0;
}
