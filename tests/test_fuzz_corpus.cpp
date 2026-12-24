#include "fuzz/fuzz_targets.hpp"
#include "pal.hpp"
#include "replayfold/cpg_format.hpp"
#include "replayfold/fold.hpp"
#include "replayfold/monitor.hpp"
#include "replayfold/proof_bundle.hpp"
#include "replayfold/types.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <random>
#include <string>
#include <string_view>
#include <vector>

namespace {

using FuzzFn = int (*)(const std::uint8_t*, std::size_t);

struct TargetSpec {
  std::string_view name;
  FuzzFn fn;
};

constexpr std::array<TargetSpec, 5> kTargets = {{
    {"cpg", &replayfold::fuzz::RunFuzzCpg},
    {"rftf", &replayfold::fuzz::RunFuzzRftf},
    {"rfbundle", &replayfold::fuzz::RunFuzzRfbundle},
    {"monitor", &replayfold::fuzz::RunFuzzMonitor},
    {"c_sdk", &replayfold::fuzz::RunFuzzCSdk},
}};

std::vector<std::uint8_t> ReadFileBytes(const std::filesystem::path& path) {
  std::ifstream in(path, std::ios::binary);
  if (!in) {
    return {};
  }
  return std::vector<std::uint8_t>(std::istreambuf_iterator<char>(in),
                                   std::istreambuf_iterator<char>());
}

void WriteFileBytes(const std::filesystem::path& path, const std::vector<std::uint8_t>& bytes) {
  std::filesystem::create_directories(path.parent_path());
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  if (!out) {
    std::cerr << "failed to write seed: " << replayfold::pal::PathToUtf8Safe(path) << "\n";
    std::exit(2);
  }
  if (!bytes.empty()) {
    out.write(reinterpret_cast<const char*>(bytes.data()),
              static_cast<std::streamsize>(bytes.size()));
  }
}

std::vector<replayfold::CpgEvent> MakeSampleCpgEvents() {
  std::vector<replayfold::CpgEvent> evs;
  auto push = [&](std::uint64_t id, std::uint64_t actor, std::uint64_t seq,
                  replayfold::CpgEventKind kind, std::string_view op,
                  std::initializer_list<std::uint64_t> deps, std::string_view in_s,
                  std::string_view st_s) {
    replayfold::CpgEvent ev;
    ev.event_id = id;
    ev.actor_id = actor;
    ev.seq_in_actor = seq;
    ev.kind = kind;
    ev.op_descriptor = std::string(op);
    ev.causal_deps.assign(deps.begin(), deps.end());
    ev.input_bytes.assign(in_s.begin(), in_s.end());
    ev.state_snapshot_bytes.assign(st_s.begin(), st_s.end());
    if (!st_s.empty()) {
      ev.event_flags |= replayfold::kCpgFlagHasStateSnapshot;
    }
    evs.push_back(std::move(ev));
  };
  push(1, 1, 1, replayfold::CpgEventKind::kCheckpoint, "init", {}, "",
       R"({"size":0,"cap":4,"enqueued":0,"dequeued":0})");
  push(2, 1, 2, replayfold::CpgEventKind::kOp, "enqueue", {1}, R"({"item":"A"})",
       R"({"size":1,"cap":4,"enqueued":1,"dequeued":0})");
  push(3, 2, 1, replayfold::CpgEventKind::kOp, "dequeue", {2}, "",
       R"({"size":0,"cap":4,"enqueued":1,"dequeued":1})");
  return evs;
}

std::vector<std::uint8_t> EncodeSampleRftb(const std::vector<replayfold::CpgEvent>& evs) {
  const auto tmp = std::filesystem::temp_directory_path() /
                   ("rf_seed_gen_" + std::to_string(replayfold::pal::CurrentProcessId()) + ".rftb");
  replayfold::CpgWriterOptions wopts;
  wopts.header.trace_id = 42ULL;
  wopts.force_overwrite = true;
  wopts.write_index = true;
  replayfold::CpgStreamWriter writer;
  replayfold::Diagnostic err;
  if (writer.OpenFile(tmp, wopts, err) != replayfold::Verdict::kClean) {
    std::abort();
  }
  for (const auto& ev : evs) {
    if (writer.WriteEvent(ev, err) != replayfold::Verdict::kClean) {
      std::abort();
    }
  }
  if (writer.Finalize(false, err) != replayfold::Verdict::kClean) {
    std::abort();
  }
  auto bytes = ReadFileBytes(tmp);
  std::error_code ec;
  std::filesystem::remove(tmp, ec);
  return bytes;
}

int GenerateSeeds(const std::filesystem::path& corpus_root) {
  const auto evs = MakeSampleCpgEvents();
  const auto rftb = EncodeSampleRftb(evs);

  replayfold::FoldedTrace ft;
  replayfold::FoldOptions fopts;
  fopts.mode = replayfold::FoldMode::kBitIdentical;
  fopts.trace_id = 42ULL;
  replayfold::Diagnostic err;
  if (replayfold::FoldedTrace::FoldEvents(evs, fopts, ft, err) != replayfold::Verdict::kClean) {
    std::abort();
  }
  std::vector<std::uint8_t> rftf;
  if (ft.EncodeBytes(rftf, err) != replayfold::Verdict::kClean) {
    std::abort();
  }

  const std::string_view spec_json =
      R"({"spec_version":1,"spec_id":"fuzz_seed","rules":[{"id":"bounds","kind":"state_invariant","expr":{"op":"and","args":[{"op":"ge","args":[{"op":"field","scope":"state","key":"size"},{"op":"int","value":0}]},{"op":"le","args":[{"op":"field","scope":"state","key":"size"},{"op":"field","scope":"state","key":"cap"}]}]}},{"id":"cons","kind":"conservation","scope":"state","lhs_keys":["enqueued"],"rhs_keys":["dequeued","size"],"constant":0,"require_all_keys":true}]})";
  replayfold::MonitorSpec spec;
  if (replayfold::ParseMonitorSpecJson(spec_json, spec, err) != replayfold::Verdict::kClean) {
    std::abort();
  }

  replayfold::ProofBundleCreateOptions bopts;
  bopts.trace_format = replayfold::RfbdTraceFormat::kRftb;
  bopts.trace_bytes = rftb;
  bopts.spec = spec;
  bopts.monitor_options.enforce_causal_order = true;
  bopts.trace_id = 42ULL;
  bopts.include_tla = true;
  bopts.include_smt = true;
  std::vector<std::uint8_t> bundle;
  replayfold::ProofBundleSummary bsum;
  if (replayfold::CreateProofBundleBytes(bopts, bundle, bsum, err) != replayfold::Verdict::kClean) {
    std::abort();
  }

  // Write valid + edge-case seeds for all 5 targets.
  WriteFileBytes(corpus_root / "cpg" / "valid_minimal.rftb", rftb);
  WriteFileBytes(corpus_root / "cpg" / "truncated_header.bin", {'R', 'F', 'T', 'B', 1, 0});
  WriteFileBytes(corpus_root / "cpg" / "empty.bin", {});

  WriteFileBytes(corpus_root / "rftf" / "valid_minimal.rftf", rftf);
  WriteFileBytes(corpus_root / "rftf" / "truncated_header.bin", {'R', 'F', 'T', 'F', 1, 0});
  WriteFileBytes(corpus_root / "rftf" / "empty.bin", {});

  WriteFileBytes(corpus_root / "rfbundle" / "valid_minimal.rfbundle", bundle);
  WriteFileBytes(corpus_root / "rfbundle" / "truncated_header.bin", {'R', 'F', 'B', 'D', 1, 0});
  WriteFileBytes(corpus_root / "rfbundle" / "empty.bin", {});

  std::vector<std::uint8_t> mon_seed(spec_json.begin(), spec_json.end());
  mon_seed.push_back(0U);
  mon_seed.insert(mon_seed.end(), {0x05, 0x09, 0x3F, 0x45, 0x01});
  WriteFileBytes(corpus_root / "monitor" / "valid_with_tail.bin", mon_seed);
  const std::string bad_utf8 = "{\"spec_version\":1,\"spec_id\":\"\xFF\xFE\",\"rules\":[]}";
  WriteFileBytes(corpus_root / "monitor" / "malformed_utf8.json",
                 std::vector<std::uint8_t>(bad_utf8.begin(), bad_utf8.end()));

  // C SDK seeds: 16-byte ABI/selector header (data[15]=0xA0) followed by full
  // untruncated RFTB and .rfbundle payloads so file-mode fuzz paths reach parsers.
  const std::vector<std::uint8_t> sdk_hdr = {0xFF, 0xFF, 0xFF, 0x7F, 0x00, 0x00, 0x02, 0x00,
                                             0x01, 0x01, 0x08, 0x00, 0x00, 0x00, 0x01, 0xA0};
  std::vector<std::uint8_t> sdk_rftb = sdk_hdr;
  sdk_rftb.insert(sdk_rftb.end(), rftb.begin(), rftb.end());
  WriteFileBytes(corpus_root / "c_sdk" / "adv_abi_and_rftb.bin", sdk_rftb);
  std::vector<std::uint8_t> sdk_bundle = sdk_hdr;
  sdk_bundle.insert(sdk_bundle.end(), bundle.begin(), bundle.end());
  WriteFileBytes(corpus_root / "c_sdk" / "adv_abi_and_rfbundle.bin", sdk_bundle);
  WriteFileBytes(corpus_root / "c_sdk" / "valid_spec.json",
                 std::vector<std::uint8_t>(spec_json.begin(), spec_json.end()));

  std::cout << "generated fuzz seeds under " << replayfold::pal::PathToUtf8Safe(corpus_root)
            << "\n";
  return 0;
}

void MutateInput(std::mt19937_64& rng, const std::vector<std::vector<std::uint8_t>>& seeds,
                 std::string_view target_name, std::vector<std::uint8_t>& buf) {
  static constexpr std::array<std::uint64_t, 7> kBoundaryInts = {
      0ULL,
      1ULL,
      0x7FFFFFFFULL,
      0x80000000ULL,
      0xFFFFFFFFULL,
      0x7FFFFFFFFFFFFFFFULL,
      0xFFFFFFFFFFFFFFFFULL,
  };
  static constexpr std::array<std::array<std::uint8_t, 4>, 4> kMagics = {{
      {'R', 'F', 'T', 'B'},
      {'R', 'F', 'T', 'F'},
      {'R', 'F', 'B', 'D'},
      {'R', 'F', 'T', 'E'},
  }};

  if (!seeds.empty() && (rng() % 5U != 0U)) {
    buf = seeds[static_cast<std::size_t>(rng() % seeds.size())];
  } else if (buf.empty()) {
    buf.resize(static_cast<std::size_t>((rng() % 32U) + 1U), 0U);
    for (auto& b : buf) {
      b = static_cast<std::uint8_t>(rng() & 0xFFU);
    }
  }

  const std::size_t n_ops = static_cast<std::size_t>((rng() % 4U) + 1U);
  for (std::size_t op = 0U; op < n_ops; ++op) {
    const std::uint64_t kind = rng() % 8U;
    if (kind == 0U && !buf.empty()) {
      // Single bit flip
      const std::size_t pos = static_cast<std::size_t>(rng() % buf.size());
      buf[pos] ^= static_cast<std::uint8_t>(1U << (rng() % 8U));
    } else if (kind == 1U && buf.size() < 8192U) {
      // Byte insert
      const std::size_t pos = static_cast<std::size_t>(rng() % (buf.size() + 1U));
      buf.insert(buf.begin() + static_cast<std::ptrdiff_t>(pos),
                 static_cast<std::uint8_t>(rng() & 0xFFU));
    } else if (kind == 2U && !buf.empty()) {
      // Byte delete / truncation
      const std::size_t pos = static_cast<std::size_t>(rng() % buf.size());
      if (rng() % 2U == 0U) {
        buf.resize(pos);
      } else {
        buf.erase(buf.begin() + static_cast<std::ptrdiff_t>(pos));
      }
    } else if (kind == 3U && buf.size() >= 4U) {
      // Magic-header splice
      const auto& m = kMagics[static_cast<std::size_t>(rng() % kMagics.size())];
      std::memcpy(buf.data(), m.data(), 4U);
    } else if (kind == 4U && buf.size() >= 8U) {
      // Integer-boundary injection (oversized lengths, cyclic parent IDs, INT64 extremes)
      const std::size_t pos = static_cast<std::size_t>(rng() % (buf.size() - 7U));
      const std::uint64_t val =
          kBoundaryInts[static_cast<std::size_t>(rng() % kBoundaryInts.size())];
      for (std::size_t k = 0U; k < 8U; ++k) {
        buf[pos + k] = static_cast<std::uint8_t>((val >> (k * 8U)) & 0xFFULL);
      }
    } else if (kind == 5U && !buf.empty()) {
      // Malformed UTF-8 injection
      static constexpr std::array<std::uint8_t, 5> kBadUtf8 = {0xC0U, 0xFEU, 0xFFU, 0x80U, 0xEDU};
      const std::size_t pos = static_cast<std::size_t>(rng() % buf.size());
      buf[pos] = kBadUtf8[static_cast<std::size_t>(rng() % kBadUtf8.size())];
    } else if (kind == 6U && target_name == "monitor" && buf.size() < 4096U) {
      // Structure-aware JSON splice for monitor specs
      static constexpr std::array<std::string_view, 4> kJsonFragments = {
          R"({"spec_version":1,"spec_id":"x","rules":[{"id":"r","kind":"fifo","enqueue_op":"e","dequeue_op":"d","value_key":"v"}]})",
          R"({"spec_version":1,"spec_id":"x","rules":[{"id":"r","kind":"linearizable","scope":"input","key":"k","version_key":"ver","value_key":"v","write_op":"w","read_op":"rd"}]})",
          R"({"spec_version":1,"spec_id":"x","rules":[{"id":"r","kind":"eventually_within","window_steps":2,"trigger":{"op":"bool","value":true},"target":{"op":"bool","value":false}}]})",
          R"({"spec_version":1,"spec_id":"x","rules":[{"id":"r","kind":"state_invariant","expr":{"op":"add","args":[{"op":"int","value":9223372036854775807},{"op":"int","value":1}]}}]})",
      };
      const std::string_view f =
          kJsonFragments[static_cast<std::size_t>(rng() % kJsonFragments.size())];
      buf.assign(f.begin(), f.end());
      buf.push_back(0U);
      buf.push_back(static_cast<std::uint8_t>(rng() & 0xFFU));
      buf.push_back(static_cast<std::uint8_t>(rng() & 0xFFU));
    } else if (!buf.empty()) {
      // Random chunk overwrite
      const std::size_t pos = static_cast<std::size_t>(rng() % buf.size());
      const std::size_t len =
          std::min<std::size_t>(buf.size() - pos, static_cast<std::size_t>((rng() % 16U) + 1U));
      for (std::size_t k = 0U; k < len; ++k) {
        buf[pos + k] = static_cast<std::uint8_t>(rng() & 0xFFU);
      }
    }
  }
}

}  // namespace

int main(int argc, char** argv) {
#ifdef REPLAYFOLD_SOURCE_DIR
  std::filesystem::path corpus_root =
      std::filesystem::path(REPLAYFOLD_SOURCE_DIR) / "tests" / "fuzz_corpus";
#else
  std::filesystem::path corpus_root = std::filesystem::path("tests") / "fuzz_corpus";
#endif
  std::uint64_t seed = 0x5EED1234ULL;
  std::size_t campaign_iters = 0U;
  bool do_gen_seeds = false;

  for (int i = 1; i < argc; ++i) {
    const std::string_view arg = argv[i];
    if (arg == "--gen-seeds" && i + 1 < argc) {
      do_gen_seeds = true;
      corpus_root = argv[++i];
    } else if (arg == "--corpus" && i + 1 < argc) {
      corpus_root = argv[++i];
    } else if (arg == "--campaign" && i + 1 < argc) {
      campaign_iters = static_cast<std::size_t>(std::strtoull(argv[++i], nullptr, 10));
    } else if (arg == "--seed" && i + 1 < argc) {
      seed = std::strtoull(argv[++i], nullptr, 10);
    } else {
      std::cerr << "usage: test_fuzz_corpus [--corpus <dir>] [--campaign <iters_per_target>] "
                   "[--seed <u64>] [--gen-seeds <dir>]\n";
      return 2;
    }
  }

  if (do_gen_seeds) {
    return GenerateSeeds(corpus_root);
  }

  std::size_t total_files = 0U;
  std::size_t total_muts = 0U;
  const std::size_t smoke_muts = (campaign_iters > 0U) ? campaign_iters : 500U;
  std::mt19937_64 rng(seed);

  for (const auto& target : kTargets) {
    const auto dir = corpus_root / target.name;
    if (!std::filesystem::is_directory(dir)) {
      std::cerr << "missing corpus directory: " << replayfold::pal::PathToUtf8Safe(dir) << "\n";
      return 1;
    }
    std::vector<std::filesystem::path> files;
    for (const auto& entry : std::filesystem::directory_iterator(dir)) {
      if (entry.is_regular_file()) {
        files.push_back(entry.path());
      }
    }
    std::sort(files.begin(), files.end());
    if (files.empty()) {
      std::cerr << "empty corpus directory: " << replayfold::pal::PathToUtf8Safe(dir) << "\n";
      return 1;
    }

    std::vector<std::vector<std::uint8_t>> seeds;
    for (const auto& fp : files) {
      auto bytes = ReadFileBytes(fp);
      target.fn(bytes.empty() ? reinterpret_cast<const std::uint8_t*>("") : bytes.data(),
                bytes.size());
      seeds.push_back(std::move(bytes));
      ++total_files;
    }

    std::vector<std::uint8_t> buf;
    for (std::size_t iter = 0U; iter < smoke_muts; ++iter) {
      MutateInput(rng, seeds, target.name, buf);
      target.fn(buf.empty() ? reinterpret_cast<const std::uint8_t*>("") : buf.data(), buf.size());
      ++total_muts;
    }
  }

  std::cout << "test_fuzz_corpus: OK (corpus_files=" << total_files << ", mutations=" << total_muts
            << ", seed=" << seed << ")\n";
  return 0;
}
