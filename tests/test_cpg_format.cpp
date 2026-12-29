#include "test_harness.hpp"

#include "replayfold/causal_clock.hpp"
#include "replayfold/cpg_format.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <optional>
#include <set>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

namespace {

using replayfold::ActorId;
using replayfold::CheckConsistentCut;
using replayfold::ClockStatus;
using replayfold::ClockTag;
using replayfold::CpgActorEntry;
using replayfold::CpgChunkHeader;
using replayfold::CpgChunkIndexEntry;
using replayfold::CpgChunkType;
using replayfold::CpgComputeCrc32c;
using replayfold::CpgDagValidationResult;
using replayfold::CpgEofStatus;
using replayfold::CpgEvent;
using replayfold::CpgEventKind;
using replayfold::CpgFileHeader;
using replayfold::CpgGapMetadata;
using replayfold::CpgLimits;
using replayfold::CpgMetadataEntry;
using replayfold::CpgReadStatus;
using replayfold::CpgStreamReader;
using replayfold::CpgStreamWriter;
using replayfold::CpgUpdateCrc32c;
using replayfold::CpgWriterOptions;
using replayfold::CutCheckResult;
using replayfold::CutStatus;
using replayfold::DecodeCpgEventRecord;
using replayfold::DecodeCpgFileHeader;
using replayfold::Diagnostic;
using replayfold::DropReason;
using replayfold::EncodeCpgChunk;
using replayfold::EncodeCpgEventRecord;
using replayfold::EncodeCpgFileHeader;
using replayfold::EventId;
using replayfold::IntervalTreeClock;
using replayfold::ToString;
using replayfold::ValidateCpgDag;
using replayfold::VectorClock;
using replayfold::Verdict;

void CheckEofStatus(CpgEofStatus actual, CpgEofStatus expected, const char* file, int line,
                    const char* expr) {
  if (actual == expected) {
    ++replayfold::test::g_checks_passed;
    return;
  }
  std::ostringstream detail;
  detail << expr << " == " << ToString(actual) << ", expected " << ToString(expected);
  replayfold::test::RecordCheckResult(false, file, line, "CHECK_EOF_STATUS failed", detail.str());
}

void CheckCutStatus(CutStatus actual, CutStatus expected, const char* file, int line,
                    const char* expr) {
  if (actual == expected) {
    ++replayfold::test::g_checks_passed;
    return;
  }
  std::ostringstream detail;
  detail << expr << " == " << ToString(actual) << ", expected " << ToString(expected);
  replayfold::test::RecordCheckResult(false, file, line, "CHECK_CUT_STATUS failed", detail.str());
}

#define CHECK_EOF_EQ(actual, expected) \
  CheckEofStatus((actual), (expected), __FILE__, __LINE__, #actual)
#define CHECK_CUT_EQ(actual, expected) \
  CheckCutStatus((actual), (expected), __FILE__, __LINE__, #actual)

struct SplitMix64 {
  std::uint64_t state;

  explicit SplitMix64(std::uint64_t seed) noexcept : state(seed) {}

  std::uint64_t Next() noexcept {
    std::uint64_t z = (state += 0x9E3779B97F4A7C15ULL);
    z = (z ^ (z >> 30U)) * 0xBF58476D1CE4E5B9ULL;
    z = (z ^ (z >> 27U)) * 0x94D049BB133111EBULL;
    return z ^ (z >> 31U);
  }

  std::size_t NextIndex(std::size_t bound) noexcept {
    if (bound == 0U) {
      return 0U;
    }
    return static_cast<std::size_t>(Next() % static_cast<std::uint64_t>(bound));
  }
};

// Independent bit-by-bit Castagnoli CRC32C oracle (reflected poly 0x82F63B78).
std::uint32_t OracleCrc32c(std::span<const std::uint8_t> data) noexcept {
  std::uint32_t crc = 0xFFFFFFFFU;
  for (std::uint8_t b : data) {
    crc ^= static_cast<std::uint32_t>(b);
    for (int bit = 0; bit < 8; ++bit) {
      if ((crc & 1U) != 0U) {
        crc = (crc >> 1U) ^ 0x82F63B78U;
      } else {
        crc >>= 1U;
      }
    }
  }
  return crc ^ 0xFFFFFFFFU;
}

void AppendU8(std::vector<std::uint8_t>& out, std::uint8_t v) {
  out.push_back(v);
}

void AppendU16Le(std::vector<std::uint8_t>& out, std::uint16_t v) {
  out.push_back(static_cast<std::uint8_t>(v & 0xFFU));
  out.push_back(static_cast<std::uint8_t>((v >> 8U) & 0xFFU));
}

void AppendU32Le(std::vector<std::uint8_t>& out, std::uint32_t v) {
  for (std::size_t i = 0U; i < 4U; ++i) {
    out.push_back(static_cast<std::uint8_t>((v >> (8U * i)) & 0xFFU));
  }
}

void AppendU64Le(std::vector<std::uint8_t>& out, std::uint64_t v) {
  for (std::size_t i = 0U; i < 8U; ++i) {
    out.push_back(static_cast<std::uint8_t>((v >> (8U * i)) & 0xFFU));
  }
}

void WriteU32Le(std::vector<std::uint8_t>& buf, std::size_t off, std::uint32_t v) {
  for (std::size_t i = 0U; i < 4U; ++i) {
    buf[off + i] = static_cast<std::uint8_t>((v >> (8U * i)) & 0xFFU);
  }
}

std::uint16_t ReadU16Le(std::span<const std::uint8_t> buf, std::size_t off) noexcept {
  return static_cast<std::uint16_t>(
      static_cast<std::uint16_t>(buf[off]) |
      static_cast<std::uint16_t>(static_cast<std::uint16_t>(buf[off + 1U]) << 8U));
}

std::uint32_t ReadU32Le(std::span<const std::uint8_t> buf, std::size_t off) noexcept {
  std::uint32_t v = 0U;
  for (std::size_t i = 0U; i < 4U; ++i) {
    v |= static_cast<std::uint32_t>(buf[off + i]) << (8U * i);
  }
  return v;
}

std::uint64_t ReadU64Le(std::span<const std::uint8_t> buf, std::size_t off) noexcept {
  std::uint64_t v = 0U;
  for (std::size_t i = 0U; i < 8U; ++i) {
    v |= static_cast<std::uint64_t>(buf[off + i]) << (8U * i);
  }
  return v;
}

void AppendBytes(std::vector<std::uint8_t>& out, std::string_view sv) {
  out.insert(out.end(), sv.begin(), sv.end());
}

void AppendBytes(std::vector<std::uint8_t>& out, std::span<const std::uint8_t> data) {
  out.insert(out.end(), data.begin(), data.end());
}

void FinalizeHeaderCrc(std::vector<std::uint8_t>& hdr) {
  const std::uint32_t crc = OracleCrc32c(std::span(hdr.data(), hdr.size() - 4U));
  WriteU32Le(hdr, hdr.size() - 4U, crc);
}

std::vector<std::uint8_t> BuildHeaderBytes(
    std::uint16_t format_major = 1U, std::uint16_t format_minor = 0U,
    std::uint16_t schema_major = 1U, std::uint16_t schema_minor = 0U,
    std::uint16_t header_len = 64U, std::uint16_t reserved0 = 0U, std::uint32_t feature_flags = 0U,
    std::uint16_t checksum_algo = 1U, std::uint16_t compression_algo = 0U,
    std::uint64_t trace_id = 1U, std::uint64_t seed = 0U, std::uint64_t created_unix_ns = 0U,
    std::uint32_t max_chunk_hint = 65536U, bool non_zero_reserved1 = false,
    std::uint8_t ext_fill = 0xABU) {
  std::vector<std::uint8_t> hdr;
  hdr.reserve(header_len >= 64U ? header_len : 64U);
  AppendBytes(hdr, "RFTB");
  AppendU16Le(hdr, format_major);
  AppendU16Le(hdr, format_minor);
  AppendU16Le(hdr, schema_major);
  AppendU16Le(hdr, schema_minor);
  AppendU16Le(hdr, header_len);
  AppendU16Le(hdr, reserved0);
  AppendU32Le(hdr, feature_flags);
  AppendU16Le(hdr, checksum_algo);
  AppendU16Le(hdr, compression_algo);
  AppendU64Le(hdr, trace_id);
  AppendU64Le(hdr, seed);
  AppendU64Le(hdr, created_unix_ns);
  AppendU32Le(hdr, max_chunk_hint);
  for (std::size_t i = 0U; i < 8U; ++i) {
    AppendU8(hdr, (non_zero_reserved1 && i == 3U) ? 0x01U : 0x00U);
  }
  if (header_len > 64U) {
    hdr.resize(static_cast<std::size_t>(header_len) - 4U, ext_fill);
  }
  AppendU32Le(hdr, 0U);
  FinalizeHeaderCrc(hdr);
  return hdr;
}

std::vector<std::uint8_t> BuildRawChunk(std::uint16_t chunk_type, std::uint16_t chunk_flags,
                                        std::uint32_t record_count, std::uint32_t reserved,
                                        std::span<const std::uint8_t> payload) {
  std::vector<std::uint8_t> chunk;
  chunk.reserve(20U + payload.size());
  AppendU16Le(chunk, chunk_type);
  AppendU16Le(chunk, chunk_flags);
  AppendU32Le(chunk, static_cast<std::uint32_t>(payload.size()));
  AppendU32Le(chunk, record_count);
  AppendU32Le(chunk, reserved);
  AppendBytes(chunk, payload);
  const std::uint32_t crc = OracleCrc32c(chunk);
  AppendU32Le(chunk, crc);
  return chunk;
}

std::vector<std::uint8_t> BuildTrailer(
    std::uint64_t total_events, std::uint64_t total_gap_events, std::uint64_t total_chunks,
    std::uint64_t index_offset, std::uint64_t trailer_offset, std::string_view eof_magic = "RFTE",
    std::uint16_t chunk_flags = 0U, std::uint32_t record_count = 0U, std::uint32_t reserved = 0U) {
  std::vector<std::uint8_t> payload;
  AppendU64Le(payload, total_events);
  AppendU64Le(payload, total_gap_events);
  AppendU64Le(payload, total_chunks);
  AppendU64Le(payload, index_offset);
  AppendU64Le(payload, trailer_offset);
  AppendBytes(payload, eof_magic);
  return BuildRawChunk(static_cast<std::uint16_t>(CpgChunkType::kEofTrailer), chunk_flags,
                       record_count, reserved, payload);
}

std::vector<std::uint8_t> BuildEventBodyRaw(
    EventId event_id, ActorId actor_id, std::uint64_t seq, std::uint8_t kind, std::uint8_t flags,
    std::uint8_t clock_tag, std::uint8_t reserved, std::span<const EventId> deps,
    std::span<const std::uint8_t> clock_bytes, std::string_view op_desc,
    std::span<const std::uint8_t> input_bytes, std::span<const std::uint8_t> output_bytes,
    std::span<const std::uint8_t> snapshot_bytes,
    const std::optional<std::array<std::uint8_t, 32>>& gap_block = std::nullopt) {
  std::vector<std::uint8_t> body;
  AppendU64Le(body, event_id);
  AppendU64Le(body, actor_id);
  AppendU64Le(body, seq);
  AppendU8(body, kind);
  AppendU8(body, flags);
  AppendU8(body, clock_tag);
  AppendU8(body, reserved);
  AppendU16Le(body, static_cast<std::uint16_t>(deps.size()));
  AppendU16Le(body, static_cast<std::uint16_t>(op_desc.size()));
  AppendU32Le(body, static_cast<std::uint32_t>(clock_bytes.size()));
  AppendU32Le(body, static_cast<std::uint32_t>(input_bytes.size()));
  AppendU32Le(body, static_cast<std::uint32_t>(output_bytes.size()));
  AppendU32Le(body, static_cast<std::uint32_t>(snapshot_bytes.size()));
  if (gap_block.has_value()) {
    AppendBytes(body, *gap_block);
  }
  for (EventId dep : deps) {
    AppendU64Le(body, dep);
  }
  AppendBytes(body, clock_bytes);
  AppendBytes(body, op_desc);
  AppendBytes(body, input_bytes);
  AppendBytes(body, output_bytes);
  AppendBytes(body, snapshot_bytes);
  return body;
}

std::array<std::uint8_t, 32> MakeGapBlock(std::uint64_t dropped_count, std::uint64_t first_seq,
                                          std::uint64_t last_seq, std::uint8_t reason,
                                          std::uint8_t reserved_byte = 0U) {
  std::vector<std::uint8_t> tmp;
  AppendU64Le(tmp, dropped_count);
  AppendU64Le(tmp, first_seq);
  AppendU64Le(tmp, last_seq);
  AppendU8(tmp, reason);
  for (std::size_t i = 0U; i < 7U; ++i) {
    AppendU8(tmp, i == 0U ? reserved_byte : 0U);
  }
  std::array<std::uint8_t, 32> out{};
  std::memcpy(out.data(), tmp.data(), 32U);
  return out;
}

std::vector<std::uint8_t> EncodeVcBytes(const std::vector<std::pair<ActorId, std::uint64_t>>& ps) {
  VectorClock vc;
  for (const auto& [actor, count] : ps) {
    for (std::uint64_t i = 0U; i < count; ++i) {
      CHECK_EQ(vc.Tick(actor), ClockStatus::kOk);
    }
  }
  return vc.Encode();
}

std::string BytesToString(std::span<const std::uint8_t> bytes) {
  return std::string(reinterpret_cast<const char*>(bytes.data()), bytes.size());
}

std::vector<std::uint8_t> StringToBytes(std::string_view sv) {
  return std::vector<std::uint8_t>(sv.begin(), sv.end());
}

struct ReadAllResult {
  Verdict open_verdict = Verdict::kClean;
  Verdict read_verdict = Verdict::kClean;
  std::vector<CpgEvent> events;
  CpgEofStatus eof_status = CpgEofStatus::kNone;
  std::uint64_t unknown_skipped = 0U;
  std::vector<CpgActorEntry> actors;
  std::vector<CpgMetadataEntry> metadata;
  std::vector<CpgChunkIndexEntry> index;
  std::optional<replayfold::CpgEofTrailer> trailer;
};

ReadAllResult ReadAllFromBytes(std::span<const std::uint8_t> bytes, const CpgLimits& limits = {},
                               bool validate_unique_ids = true) {
  ReadAllResult res;
  std::istringstream iss(BytesToString(bytes), std::ios::binary);
  CpgStreamReader reader;
  Diagnostic err;
  res.open_verdict = reader.OpenStream(iss, limits, validate_unique_ids, &err);
  if (res.open_verdict != Verdict::kClean) {
    res.read_verdict = res.open_verdict;
    res.eof_status = reader.EofStatus();
    return res;
  }
  for (;;) {
    CpgEvent ev;
    CpgReadStatus st = CpgReadStatus::kError;
    const Verdict v = reader.NextEvent(ev, st, err);
    if (v != Verdict::kClean || st == CpgReadStatus::kError) {
      res.read_verdict = v;
      break;
    }
    if (st == CpgReadStatus::kEndOfFile) {
      break;
    }
    res.events.push_back(std::move(ev));
  }
  res.eof_status = reader.EofStatus();
  res.unknown_skipped = reader.Summary().unknown_optional_chunks_skipped;
  res.actors = reader.Actors();
  res.metadata = reader.Metadata();
  res.index = reader.ChunkIndex();
  res.trailer = reader.Trailer();
  return res;
}

void TestToStringNonEmpty() {
  for (std::uint8_t k = 1U; k <= 9U; ++k) {
    CHECK_FALSE(ToString(static_cast<CpgEventKind>(k)).empty());
  }
  CHECK_FALSE(ToString(ClockTag::kNone).empty());
  CHECK_FALSE(ToString(ClockTag::kVectorClock).empty());
  CHECK_FALSE(ToString(ClockTag::kIntervalTreeClock).empty());
  for (std::uint8_t r = 0U; r <= 5U; ++r) {
    CHECK_FALSE(ToString(static_cast<DropReason>(r)).empty());
  }
  CHECK_FALSE(ToString(CpgEofStatus::kNone).empty());
  CHECK_FALSE(ToString(CpgEofStatus::kEofComplete).empty());
  CHECK_FALSE(ToString(CpgEofStatus::kEofTruncatedCleanBoundary).empty());
  CHECK_FALSE(ToString(CpgEofStatus::kEofTruncatedMidRecord).empty());
  CHECK_FALSE(ToString(CpgEofStatus::kEofError).empty());
}

void TestCrc32cVectorsAndInvariance() {
  CHECK_EQ(CpgComputeCrc32c({}), 0x00000000U);
  const auto vec_123456789 = StringToBytes("123456789");
  CHECK_EQ(CpgComputeCrc32c(vec_123456789), 0xE3069283U);

  // Compare against independent bit-by-bit oracle over lengths 0..300.
  std::vector<std::uint8_t> buf(300U);
  SplitMix64 rng(0x435243333243ULL);
  for (auto& b : buf) {
    b = static_cast<std::uint8_t>(rng.Next() & 0xFFU);
  }
  for (std::size_t len = 0U; len <= buf.size(); ++len) {
    const std::span<const std::uint8_t> slice(buf.data(), len);
    CHECK_EQ(CpgComputeCrc32c(slice), OracleCrc32c(slice));
  }

  // Incremental split invariance across odd chunk sizes.
  const std::uint32_t whole = CpgComputeCrc32c(buf);
  const std::array<std::size_t, 11> step_sizes = {1U, 2U, 3U, 5U, 7U, 8U, 9U, 13U, 17U, 64U, 127U};
  for (std::size_t step : step_sizes) {
    std::uint32_t crc = 0U;
    for (std::size_t off = 0U; off < buf.size(); off += step) {
      const std::size_t n = std::min(step, buf.size() - off);
      crc = CpgUpdateCrc32c(crc, std::span(buf.data() + off, n));
    }
    CHECK_EQ(crc, whole);
  }

  // Every single-bit flip in "123456789" changes CRC.
  for (std::size_t i = 0U; i < vec_123456789.size(); ++i) {
    for (std::uint8_t bit = 0U; bit < 8U; ++bit) {
      auto flipped = vec_123456789;
      flipped[i] = static_cast<std::uint8_t>(flipped[i] ^ (1U << bit));
      CHECK_NE(CpgComputeCrc32c(flipped), 0xE3069283U);
    }
  }
}

void TestHeaderLayoutAndRejections() {
  CpgFileHeader hdr;
  hdr.format_major = 1U;
  hdr.format_minor = 0U;
  hdr.schema_major = 1U;
  hdr.schema_minor = 7U;
  hdr.header_len = 64U;
  hdr.reserved0 = 0U;
  hdr.feature_flags = replayfold::kRftbFeatVectorClock | replayfold::kRftbOptHasChunkIndex;
  hdr.checksum_algo = replayfold::kRftbChecksumCrc32c;
  hdr.compression_algo = replayfold::kRftbCompressionNone;
  hdr.trace_id = 0x0102030405060708ULL;
  hdr.seed = 0x1112131415161718ULL;
  hdr.created_unix_ns = 0x2122232425262728ULL;
  hdr.max_chunk_hint = 0x31323334U;

  std::array<std::uint8_t, 64> raw{};
  Diagnostic err;
  CHECK_EQ(EncodeCpgFileHeader(hdr, raw, err), Verdict::kClean);

  // Byte-by-byte verification against docs/CAUSAL_TRACE.md section 2.1.
  CHECK_EQ(raw[0], static_cast<std::uint8_t>('R'));
  CHECK_EQ(raw[1], static_cast<std::uint8_t>('F'));
  CHECK_EQ(raw[2], static_cast<std::uint8_t>('T'));
  CHECK_EQ(raw[3], static_cast<std::uint8_t>('B'));
  CHECK_EQ(ReadU16Le(raw, 4U), 1U);
  CHECK_EQ(ReadU16Le(raw, 6U), 0U);
  CHECK_EQ(ReadU16Le(raw, 8U), 1U);
  CHECK_EQ(ReadU16Le(raw, 10U), 7U);
  CHECK_EQ(ReadU16Le(raw, 12U), 64U);
  CHECK_EQ(ReadU16Le(raw, 14U), 0U);
  CHECK_EQ(ReadU32Le(raw, 16U), hdr.feature_flags);
  CHECK_EQ(ReadU16Le(raw, 20U), 1U);
  CHECK_EQ(ReadU16Le(raw, 22U), 0U);
  CHECK_EQ(ReadU64Le(raw, 24U), 0x0102030405060708ULL);
  CHECK_EQ(ReadU64Le(raw, 32U), 0x1112131415161718ULL);
  CHECK_EQ(ReadU64Le(raw, 40U), 0x2122232425262728ULL);
  CHECK_EQ(ReadU32Le(raw, 48U), 0x31323334U);
  for (std::size_t i = 52U; i < 60U; ++i) {
    CHECK_EQ(static_cast<unsigned>(raw[i]), 0U);
  }
  CHECK_EQ(ReadU32Le(raw, 60U), OracleCrc32c(std::span(raw.data(), 60U)));

  CpgFileHeader decoded;
  CpgLimits limits;
  CHECK_EQ(DecodeCpgFileHeader(raw, decoded, limits, err), Verdict::kClean);
  CHECK_EQ(decoded.trace_id, hdr.trace_id);
  CHECK_EQ(decoded.seed, hdr.seed);
  CHECK_EQ(decoded.created_unix_ns, hdr.created_unix_ns);
  CHECK_EQ(decoded.max_chunk_hint, hdr.max_chunk_hint);
  CHECK_EQ(decoded.schema_minor, 7U);
  CHECK_EQ(decoded.feature_flags, hdr.feature_flags);

  // Truncated header.
  CHECK_NE(DecodeCpgFileHeader(std::span(raw.data(), 63U), decoded, limits, err), Verdict::kClean);

  // Bad magic.
  {
    auto bad = BuildHeaderBytes();
    bad[2] = static_cast<std::uint8_t>('X');
    FinalizeHeaderCrc(bad);
    CHECK_NE(DecodeCpgFileHeader(bad, decoded, limits, err), Verdict::kClean);
  }
  // Wrong format_major / schema_major / checksum / compression.
  CHECK_NE(DecodeCpgFileHeader(BuildHeaderBytes(/*format_major=*/2U), decoded, limits, err),
           Verdict::kClean);
  CHECK_NE(DecodeCpgFileHeader(BuildHeaderBytes(/*format_major=*/0U), decoded, limits, err),
           Verdict::kClean);
  CHECK_NE(DecodeCpgFileHeader(BuildHeaderBytes(1U, 0U, /*schema_major=*/2U), decoded, limits, err),
           Verdict::kClean);
  CHECK_NE(DecodeCpgFileHeader(BuildHeaderBytes(1U, 0U, 1U, 0U, 64U, 0U, 0U, /*checksum=*/2U),
                               decoded, limits, err),
           Verdict::kClean);
  CHECK_NE(
      DecodeCpgFileHeader(BuildHeaderBytes(1U, 0U, 1U, 0U, 64U, 0U, 0U, 1U, /*compression=*/1U),
                          decoded, limits, err),
      Verdict::kClean);

  // Non-zero reserved0 / reserved1 in v1.0.
  CHECK_NE(DecodeCpgFileHeader(BuildHeaderBytes(1U, 0U, 1U, 0U, 64U, /*reserved0=*/1U), decoded,
                               limits, err),
           Verdict::kClean);
  CHECK_NE(DecodeCpgFileHeader(BuildHeaderBytes(1U, 0U, 1U, 0U, 64U, 0U, 0U, 1U, 0U, 1U, 0U, 0U,
                                                65536U, /*non_zero_reserved1=*/true),
                               decoded, limits, err),
           Verdict::kClean);

  // header_len != 64 in v1.0.
  CHECK_NE(DecodeCpgFileHeader(BuildHeaderBytes(1U, 0U, 1U, 0U, /*header_len=*/80U), decoded,
                               limits, err),
           Verdict::kClean);

  // Extended header_len in format_minor > 0 accepted (and exceeding max_header_bytes rejected).
  const auto ext_hdr = BuildHeaderBytes(1U, /*format_minor=*/1U, 1U, 0U, /*header_len=*/80U);
  CHECK_EQ(DecodeCpgFileHeader(ext_hdr, decoded, limits, err), Verdict::kClean);
  CHECK_EQ(decoded.header_len, 80U);
  CHECK_EQ(decoded.format_minor, 1U);
  // Also readable through CpgStreamReader followed by a valid trailer.
  {
    auto stream = ext_hdr;
    auto trailer = BuildTrailer(0U, 0U, 0U, 0U, ext_hdr.size());
    AppendBytes(stream, trailer);
    const auto rd = ReadAllFromBytes(stream);
    CHECK_EQ(rd.open_verdict, Verdict::kClean);
    CHECK_EQ(rd.read_verdict, Verdict::kClean);
    CHECK_EOF_EQ(rd.eof_status, CpgEofStatus::kEofComplete);
  }
  CpgLimits small_hdr_limits;
  small_hdr_limits.max_header_bytes = 72U;
  CHECK_NE(DecodeCpgFileHeader(ext_hdr, decoded, small_hdr_limits, err), Verdict::kClean);

  // Unknown mandatory feature bit rejected; unknown optional feature bit accepted.
  CHECK_NE(DecodeCpgFileHeader(BuildHeaderBytes(1U, 0U, 1U, 0U, 64U, 0U, 0x00000004U), decoded,
                               limits, err),
           Verdict::kClean);
  CHECK_NE(DecodeCpgFileHeader(BuildHeaderBytes(1U, 0U, 1U, 0U, 64U, 0U, 0x00008000U), decoded,
                               limits, err),
           Verdict::kClean);
  CHECK_EQ(DecodeCpgFileHeader(BuildHeaderBytes(1U, 0U, 1U, 0U, 64U, 0U, 0x80080000U), decoded,
                               limits, err),
           Verdict::kClean);

  // Header CRC flip rejected.
  {
    auto flipped = BuildHeaderBytes();
    flipped[60] = static_cast<std::uint8_t>(flipped[60] ^ 0x01U);
    CHECK_NE(DecodeCpgFileHeader(flipped, decoded, limits, err), Verdict::kClean);
  }
}

void TestChunkFramingForwardCompatAndIndexChecks() {
  // EncodeCpgChunk direct check (layout + CRC32C + limit rejection).
  {
    std::vector<std::uint8_t> framed;
    Diagnostic err;
    CpgLimits limits;
    const auto payload = StringToBytes("chunk-body");
    CHECK_EQ(EncodeCpgChunk(0x1234U, replayfold::kRftbChunkFlagOptional, 3U, payload, limits,
                            framed, err),
             Verdict::kClean);
    CHECK_EQ(framed.size(), 20U + payload.size());
    CHECK_EQ(ReadU16Le(framed, 0U), 0x1234U);
    CHECK_EQ(ReadU16Le(framed, 2U), replayfold::kRftbChunkFlagOptional);
    CHECK_EQ(ReadU32Le(framed, 4U), static_cast<std::uint32_t>(payload.size()));
    CHECK_EQ(ReadU32Le(framed, 8U), 3U);
    CHECK_EQ(ReadU32Le(framed, 12U), 0U);
    CHECK_EQ(ReadU32Le(framed, framed.size() - 4U),
             OracleCrc32c(std::span(framed.data(), framed.size() - 4U)));
    limits.max_payload_bytes = 4U;
    CHECK_NE(EncodeCpgChunk(0x1234U, replayfold::kRftbChunkFlagOptional, 3U, payload, limits,
                            framed, err),
             Verdict::kClean);
  }

  // Unknown mandatory chunk rejected.
  {
    auto stream = BuildHeaderBytes();
    const auto bad_chunk = BuildRawChunk(0x1234U, 0U, 0U, 0U, StringToBytes("mandatory"));
    AppendBytes(stream, bad_chunk);
    AppendBytes(stream, BuildTrailer(0U, 0U, 1U, 0U, stream.size()));
    const auto rd = ReadAllFromBytes(stream);
    CHECK_NE(rd.read_verdict, Verdict::kClean);
  }

  // Unknown kOptional chunks (small + >64 KiB) skipped cleanly with valid CRC.
  {
    auto stream = BuildHeaderBytes();
    const auto opt_small =
        BuildRawChunk(0x1234U, replayfold::kRftbChunkFlagOptional, 1U, 0U, StringToBytes("hello"));
    std::vector<std::uint8_t> big_payload(131072U + 13U, 0x5AU);
    const auto opt_big =
        BuildRawChunk(0x4321U, replayfold::kRftbChunkFlagOptional, 0U, 0U, big_payload);
    AppendBytes(stream, opt_small);
    AppendBytes(stream, opt_big);
    AppendBytes(stream, BuildTrailer(0U, 0U, 2U, 0U, stream.size()));

    const auto rd = ReadAllFromBytes(stream);
    CHECK_EQ(rd.open_verdict, Verdict::kClean);
    CHECK_EQ(rd.read_verdict, Verdict::kClean);
    CHECK_EOF_EQ(rd.eof_status, CpgEofStatus::kEofComplete);
    CHECK_EQ(rd.unknown_skipped, 2U);

    // Also verify NextChunk reports empty out_payload for skipped optional chunk.
    std::istringstream iss(BytesToString(stream), std::ios::binary);
    CpgStreamReader reader;
    Diagnostic err;
    CHECK_EQ(reader.OpenStream(iss, {}, true, &err), Verdict::kClean);
    CpgChunkHeader ch;
    std::vector<std::uint8_t> pl;
    CpgReadStatus st = CpgReadStatus::kError;
    CHECK_EQ(reader.NextChunk(ch, pl, st, err), Verdict::kClean);
    CHECK_EQ(static_cast<unsigned>(st), static_cast<unsigned>(CpgReadStatus::kChunk));
    CHECK_EQ(ch.chunk_type, 0x1234U);
    CHECK_TRUE(pl.empty());
  }

  // Unknown kOptional chunk with flipped CRC byte rejected.
  {
    auto stream = BuildHeaderBytes();
    auto opt =
        BuildRawChunk(0x1234U, replayfold::kRftbChunkFlagOptional, 0U, 0U, StringToBytes("opt"));
    opt.back() = static_cast<std::uint8_t>(opt.back() ^ 0x80U);
    AppendBytes(stream, opt);
    AppendBytes(stream, BuildTrailer(0U, 0U, 1U, 0U, stream.size()));
    const auto rd = ReadAllFromBytes(stream);
    CHECK_NE(rd.read_verdict, Verdict::kClean);
  }

  // OOM-bomb payload_len = 0xFFFFFFF0 rejected immediately without allocating.
  {
    auto stream = BuildHeaderBytes();
    AppendU16Le(stream, static_cast<std::uint16_t>(CpgChunkType::kEvents));
    AppendU16Le(stream, 0U);
    AppendU32Le(stream, 0xFFFFFFF0U);
    AppendU32Le(stream, 0U);
    AppendU32Le(stream, 0U);
    const auto rd = ReadAllFromBytes(stream);
    CHECK_NE(rd.read_verdict, Verdict::kClean);
  }

  // Known chunk with unknown flag bit or non-zero reserved rejected.
  {
    auto stream = BuildHeaderBytes();
    AppendBytes(stream, BuildRawChunk(static_cast<std::uint16_t>(CpgChunkType::kActorTable),
                                      0x0002U, 0U, 0U, {}));
    AppendBytes(stream, BuildTrailer(0U, 0U, 1U, 0U, stream.size()));
    CHECK_NE(ReadAllFromBytes(stream).read_verdict, Verdict::kClean);

    auto stream2 = BuildHeaderBytes();
    AppendBytes(stream2, BuildRawChunk(static_cast<std::uint16_t>(CpgChunkType::kActorTable), 0U,
                                       0U, 1U, {}));
    AppendBytes(stream2, BuildTrailer(0U, 0U, 1U, 0U, stream2.size()));
    CHECK_NE(ReadAllFromBytes(stream2).read_verdict, Verdict::kClean);
  }

  // kActorTable, kMetadata, kChunkIndex round-trip via CpgStreamWriter -> CpgStreamReader.
  {
    std::vector<std::uint8_t> sink;
    CpgStreamWriter writer;
    CpgWriterOptions opts;
    opts.header.feature_flags = replayfold::kRftbFeatVectorClock;
    opts.max_chunk_events = 2U;
    opts.write_index = true;
    Diagnostic err;
    CHECK_EQ(writer.OpenCallback(
                 [&](std::span<const std::uint8_t> b, Diagnostic&) {
                   AppendBytes(sink, b);
                   return Verdict::kClean;
                 },
                 [&](bool, Diagnostic&) { return Verdict::kClean; }, opts, err),
             Verdict::kClean);
    CHECK_EQ(writer.WriteActorEntry({1U, "alpha"}, err), Verdict::kClean);
    CHECK_EQ(writer.WriteActorEntry({2U, "beta"}, err), Verdict::kClean);
    CHECK_EQ(writer.WriteMetadataEntry({"env", StringToBytes("synthetic")}, err), Verdict::kClean);

    CpgEvent e1;
    e1.event_id = 100U;
    e1.actor_id = 1U;
    e1.seq_in_actor = 1U;
    e1.kind = CpgEventKind::kOp;
    e1.clock_tag = ClockTag::kVectorClock;
    e1.clock_bytes = EncodeVcBytes({{1U, 1U}});
    e1.op_descriptor = "start";
    CHECK_EQ(writer.WriteEvent(e1, err), Verdict::kClean);
    CHECK_EQ(writer.Finalize(false, err), Verdict::kClean);

    const auto rd = ReadAllFromBytes(sink);
    CHECK_EQ(rd.open_verdict, Verdict::kClean);
    CHECK_EQ(rd.read_verdict, Verdict::kClean);
    CHECK_EOF_EQ(rd.eof_status, CpgEofStatus::kEofComplete);
    CHECK_EQ(rd.actors.size(), 2U);
    CHECK_EQ(rd.actors[0].actor_id, 1U);
    CHECK_EQ(rd.actors[0].label, "alpha");
    CHECK_EQ(rd.actors[1].actor_id, 2U);
    CHECK_EQ(rd.actors[1].label, "beta");
    CHECK_EQ(rd.metadata.size(), 1U);
    CHECK_EQ(rd.metadata[0].key, "env");
    CHECK_TRUE(rd.metadata[0].value == StringToBytes("synthetic"));
    CHECK_FALSE(rd.index.empty());
    CHECK_TRUE(rd.trailer.has_value());
    CHECK_EQ(rd.trailer->total_events, 1U);
  }

  // Malformed kChunkIndex: non-increasing offset and record_count * 40 overflow.
  {
    auto stream = BuildHeaderBytes();
    const auto actor_chunk =
        BuildRawChunk(static_cast<std::uint16_t>(CpgChunkType::kActorTable), 0U, 0U, 0U, {});
    AppendBytes(stream, actor_chunk);
    const std::uint64_t idx_off = stream.size();
    std::vector<std::uint8_t> idx_payload;
    // Two entries with identical offset 64 (non-increasing).
    for (int i = 0; i < 2; ++i) {
      AppendU64Le(idx_payload, 64U);
      AppendU32Le(idx_payload, 0U);
      AppendU32Le(idx_payload, 0U);
      AppendU16Le(idx_payload, static_cast<std::uint16_t>(CpgChunkType::kActorTable));
      AppendU16Le(idx_payload, 0U);
      AppendU64Le(idx_payload, 0U);
      AppendU64Le(idx_payload, 0U);
      AppendU32Le(idx_payload, 0U);
    }
    AppendBytes(stream, BuildRawChunk(static_cast<std::uint16_t>(CpgChunkType::kChunkIndex), 0U, 2U,
                                      0U, idx_payload));
    AppendBytes(stream, BuildTrailer(0U, 0U, 2U, idx_off, stream.size()));
    CHECK_NE(ReadAllFromBytes(stream).read_verdict, Verdict::kClean);

    // record_count overflow.
    auto stream2 = BuildHeaderBytes();
    const std::uint64_t idx_off2 = stream2.size();
    AppendBytes(stream2, BuildRawChunk(static_cast<std::uint16_t>(CpgChunkType::kChunkIndex), 0U,
                                       0x10000000U, 0U, {}));
    AppendBytes(stream2, BuildTrailer(0U, 0U, 1U, idx_off2, stream2.size()));
    CHECK_NE(ReadAllFromBytes(stream2).read_verdict, Verdict::kClean);
  }

  // Trailing bytes after kEofTrailer rejected as kMalformedInput.
  {
    auto stream = BuildHeaderBytes();
    AppendBytes(stream, BuildTrailer(0U, 0U, 0U, 0U, stream.size()));
    AppendU8(stream, 0x00U);
    const auto rd = ReadAllFromBytes(stream);
    CHECK_EQ(rd.read_verdict, Verdict::kMalformedInput);
  }

  // Corrupt EOF magic / wrong counts / wrong trailer_offset.
  {
    auto bad_magic = BuildHeaderBytes();
    AppendBytes(bad_magic, BuildTrailer(0U, 0U, 0U, 0U, bad_magic.size(), "BAD!"));
    CHECK_NE(ReadAllFromBytes(bad_magic).read_verdict, Verdict::kClean);

    auto bad_count = BuildHeaderBytes();
    AppendBytes(bad_count, BuildTrailer(5U, 0U, 0U, 0U, bad_count.size()));
    CHECK_NE(ReadAllFromBytes(bad_count).read_verdict, Verdict::kClean);

    auto bad_off = BuildHeaderBytes();
    AppendBytes(bad_off, BuildTrailer(0U, 0U, 0U, 0U, 999U));
    CHECK_NE(ReadAllFromBytes(bad_off).read_verdict, Verdict::kClean);
  }

  // No-clobber OpenFile.
  {
    replayfold::test::ScopedTempDir tmp("rf-cpg-noclobber");
    const auto path = tmp.path() / "trace.rftb";
    {
      CpgStreamWriter w;
      CpgWriterOptions opts;
      Diagnostic err;
      CHECK_EQ(w.OpenFile(path, opts, err), Verdict::kClean);
      CHECK_EQ(w.Finalize(false, err), Verdict::kClean);
    }
    {
      CpgStreamWriter w2;
      CpgWriterOptions opts;
      opts.force_overwrite = false;
      Diagnostic err;
      CHECK_NE(w2.OpenFile(path, opts, err), Verdict::kClean);
      opts.force_overwrite = true;
      CHECK_EQ(w2.OpenFile(path, opts, err), Verdict::kClean);
      CHECK_EQ(w2.Finalize(false, err), Verdict::kClean);
    }
  }
}

void TestCrashTruncationEveryByteOffset() {
  std::vector<std::uint8_t> file_bytes;
  CpgStreamWriter writer;
  CpgWriterOptions opts;
  opts.header.feature_flags = replayfold::kRftbFeatVectorClock;
  opts.max_chunk_events = 2U;
  opts.write_index = true;
  Diagnostic err;
  CHECK_EQ(writer.OpenCallback(
               [&](std::span<const std::uint8_t> b, Diagnostic&) {
                 AppendBytes(file_bytes, b);
                 return Verdict::kClean;
               },
               [&](bool, Diagnostic&) { return Verdict::kClean; }, opts, err),
           Verdict::kClean);
  CHECK_EQ(writer.WriteActorEntry({1U, "a"}, err), Verdict::kClean);
  CHECK_EQ(writer.WriteActorEntry({2U, "b"}, err), Verdict::kClean);
  CHECK_EQ(writer.WriteMetadataEntry({"k", StringToBytes("v")}, err), Verdict::kClean);

  for (std::uint64_t i = 1U; i <= 4U; ++i) {
    CpgEvent ev;
    ev.event_id = i * 10U;
    ev.actor_id = (i % 2U == 1U) ? 1U : 2U;
    ev.seq_in_actor = (i + 1U) / 2U;
    ev.kind = CpgEventKind::kOp;
    ev.clock_tag = ClockTag::kVectorClock;
    ev.clock_bytes = EncodeVcBytes({{ev.actor_id, ev.seq_in_actor}});
    ev.op_descriptor = "op";
    CHECK_EQ(writer.WriteEvent(ev, err), Verdict::kClean);
  }
  const auto opt_payload = StringToBytes("future");
  CHECK_EQ(writer.WriteRawChunk(0x5555U, replayfold::kRftbChunkFlagOptional, 0U, opt_payload, err),
           Verdict::kClean);
  CpgEvent gap;
  gap.event_id = 50U;
  gap.actor_id = 1U;
  gap.seq_in_actor = 4U;
  gap.kind = CpgEventKind::kDiscontinuityGap;
  gap.gap = CpgGapMetadata{2U, 3U, 4U, DropReason::kRingFull};
  gap.op_descriptor = "gap";
  CHECK_EQ(writer.WriteEvent(gap, err), Verdict::kClean);
  CHECK_EQ(writer.Finalize(false, err), Verdict::kClean);

  // Independently compute exact inter-chunk boundary offsets (including header_len and trailer
  // start).
  std::set<std::size_t> clean_boundaries;
  std::size_t pos = 64U;
  CHECK_TRUE(file_bytes.size() > pos + 64U);
  while (pos < file_bytes.size()) {
    clean_boundaries.insert(pos);
    const std::uint32_t payload_len = ReadU32Le(file_bytes, pos + 4U);
    pos += 20U + static_cast<std::size_t>(payload_len);
  }
  CHECK_EQ(pos, file_bytes.size());
  CHECK_TRUE(clean_boundaries.size() >= 5U);

  // Full file must be kEofComplete.
  {
    const auto full = ReadAllFromBytes(file_bytes);
    CHECK_EQ(full.open_verdict, Verdict::kClean);
    CHECK_EQ(full.read_verdict, Verdict::kClean);
    CHECK_EOF_EQ(full.eof_status, CpgEofStatus::kEofComplete);
    CHECK_EQ(full.events.size(), 5U);
  }

  // Test EVERY byte truncation offset 0 .. file_size - 1.
  for (std::size_t len = 0U; len < file_bytes.size(); ++len) {
    const auto rd = ReadAllFromBytes(std::span(file_bytes.data(), len));
    CHECK_NE(rd.eof_status, CpgEofStatus::kEofComplete);
    if (clean_boundaries.find(len) != clean_boundaries.end()) {
      CHECK_EOF_EQ(rd.eof_status, CpgEofStatus::kEofTruncatedCleanBoundary);
    } else {
      CHECK_EOF_EQ(rd.eof_status, CpgEofStatus::kEofTruncatedMidRecord);
    }
  }
}

void TestEventRecordsAllKindsAndValidation() {
  CpgLimits limits;
  Diagnostic err;

  // All 9 CpgEventKinds round-trip cleanly.
  const std::array<CpgEventKind, 9> all_kinds = {
      CpgEventKind::kOp,
      CpgEventKind::kSpawn,
      CpgEventKind::kJoin,
      CpgEventKind::kSyncSend,
      CpgEventKind::kSyncRecv,
      CpgEventKind::kCheckpoint,
      CpgEventKind::kDiscontinuityGap,
      CpgEventKind::kThreadExit,
      CpgEventKind::kMetadata,
  };
  for (std::size_t i = 0U; i < all_kinds.size(); ++i) {
    CpgEvent ev;
    ev.event_id = 100U + i;
    ev.actor_id = (all_kinds[i] == CpgEventKind::kMetadata) ? 0U : 1U;
    ev.seq_in_actor = 1U + i;
    ev.kind = all_kinds[i];
    ev.op_descriptor = "op-caf\xC3\xA9-\xF0\x9F\x9A\x80";
    if (all_kinds[i] == CpgEventKind::kDiscontinuityGap) {
      ev.gap = CpgGapMetadata{3U, ev.seq_in_actor - 2U, ev.seq_in_actor, DropReason::kRingFull};
    } else {
      ev.input_bytes = StringToBytes("in");
      ev.output_bytes = StringToBytes("out");
    }
    if (all_kinds[i] == CpgEventKind::kCheckpoint) {
      ev.event_flags = replayfold::kCpgFlagHasStateSnapshot;
      ev.state_snapshot_bytes = StringToBytes("snap");
    }

    std::vector<std::uint8_t> encoded;
    CHECK_EQ(EncodeCpgEventRecord(ev, 0U, limits, encoded, err), Verdict::kClean);
    CpgEvent decoded;
    CHECK_EQ(DecodeCpgEventRecord(encoded, 0U, limits, decoded, err), Verdict::kClean);
    CHECK_TRUE(decoded == ev);
  }

  // Gap metadata arithmetic checks.
  CpgEvent out_ev;
  CHECK_NE(DecodeCpgEventRecord(BuildEventBodyRaw(1U, 1U, 5U, 7U, 0U, 0U, 0U, {}, {}, "g", {}, {},
                                                  {}, MakeGapBlock(0U, 5U, 5U, 1U)),
                                0U, limits, out_ev, err),
           Verdict::kClean);  // dropped_count == 0
  CHECK_NE(DecodeCpgEventRecord(BuildEventBodyRaw(1U, 1U, 5U, 7U, 0U, 0U, 0U, {}, {}, "g", {}, {},
                                                  {}, MakeGapBlock(1U, 0U, 0U, 1U)),
                                0U, limits, out_ev, err),
           Verdict::kClean);  // first_dropped_seq == 0
  CHECK_NE(DecodeCpgEventRecord(BuildEventBodyRaw(1U, 1U, 5U, 7U, 0U, 0U, 0U, {}, {}, "g", {}, {},
                                                  {}, MakeGapBlock(2U, 6U, 5U, 1U)),
                                0U, limits, out_ev, err),
           Verdict::kClean);  // last < first
  CHECK_NE(DecodeCpgEventRecord(BuildEventBodyRaw(1U, 1U, 5U, 7U, 0U, 0U, 0U, {}, {}, "g", {}, {},
                                                  {}, MakeGapBlock(3U, 4U, 5U, 1U)),
                                0U, limits, out_ev, err),
           Verdict::kClean);  // last - first != count - 1
  CHECK_NE(DecodeCpgEventRecord(BuildEventBodyRaw(1U, 1U, 6U, 7U, 0U, 0U, 0U, {}, {}, "g", {}, {},
                                                  {}, MakeGapBlock(2U, 4U, 5U, 1U)),
                                0U, limits, out_ev, err),
           Verdict::kClean);  // last != seq_in_actor
  CHECK_NE(DecodeCpgEventRecord(BuildEventBodyRaw(1U, 1U, 5U, 7U, 0U, 0U, 0U, {}, {}, "g", {}, {},
                                                  {}, MakeGapBlock(1U, 5U, 5U, 0U)),
                                0U, limits, out_ev, err),
           Verdict::kClean);  // reason == 0
  CHECK_EQ(DecodeCpgEventRecord(BuildEventBodyRaw(1U, 1U, 5U, 7U, 0U, 0U, 0U, {}, {}, "g", {}, {},
                                                  {}, MakeGapBlock(1U, 5U, 5U, 6U)),
                                0U, limits, out_ev, err),
           Verdict::kClean);  // reason == 6 (kWindowWrapped)
  CHECK_EQ(out_ev.gap->drop_reason, replayfold::DropReason::kWindowWrapped);
  CHECK_NE(DecodeCpgEventRecord(BuildEventBodyRaw(1U, 1U, 5U, 7U, 0U, 0U, 0U, {}, {}, "g", {}, {},
                                                  {}, MakeGapBlock(1U, 5U, 5U, 7U)),
                                0U, limits, out_ev, err),
           Verdict::kClean);  // reason == 7
  CHECK_NE(DecodeCpgEventRecord(BuildEventBodyRaw(1U, 1U, 5U, 7U, 0U, 0U, 0U, {}, {}, "g", {}, {},
                                                  {}, MakeGapBlock(1U, 5U, 5U, 1U, 0x01U)),
                                0U, limits, out_ev, err),
           Verdict::kClean);  // non-zero gap reserved byte
  // Missing gap block on kDiscontinuityGap.
  CHECK_NE(
      DecodeCpgEventRecord(BuildEventBodyRaw(1U, 1U, 5U, 7U, 0U, 0U, 0U, {}, {}, "g", {}, {}, {}),
                           0U, limits, out_ev, err),
      Verdict::kClean);

  // causal_deps rejections: 0, self-edge, duplicate.
  const std::array<EventId, 1> dep_zero = {0U};
  CHECK_NE(DecodeCpgEventRecord(
               BuildEventBodyRaw(1U, 1U, 1U, 1U, 0U, 0U, 0U, dep_zero, {}, "op", {}, {}, {}), 0U,
               limits, out_ev, err),
           Verdict::kClean);
  const std::array<EventId, 1> dep_self = {5U};
  CHECK_NE(DecodeCpgEventRecord(
               BuildEventBodyRaw(5U, 1U, 1U, 1U, 0U, 0U, 0U, dep_self, {}, "op", {}, {}, {}), 0U,
               limits, out_ev, err),
           Verdict::kClean);
  const std::array<EventId, 2> dep_dup = {2U, 2U};
  CHECK_NE(DecodeCpgEventRecord(
               BuildEventBodyRaw(5U, 1U, 1U, 1U, 0U, 0U, 0U, dep_dup, {}, "op", {}, {}, {}), 0U,
               limits, out_ev, err),
           Verdict::kClean);

  // Clock feature-flag gating and validation.
  const auto vc_bytes = EncodeVcBytes({{1U, 1U}});
  CHECK_NE(DecodeCpgEventRecord(
               BuildEventBodyRaw(1U, 1U, 1U, 1U, 0U, 1U, 0U, {}, vc_bytes, "op", {}, {}, {}), 0U,
               limits, out_ev, err),
           Verdict::kClean);
  CHECK_EQ(DecodeCpgEventRecord(
               BuildEventBodyRaw(1U, 1U, 1U, 1U, 0U, 1U, 0U, {}, vc_bytes, "op", {}, {}, {}),
               replayfold::kRftbFeatVectorClock, limits, out_ev, err),
           Verdict::kClean);
  auto vc_trailing = vc_bytes;
  vc_trailing.push_back(0x00U);
  CHECK_NE(DecodeCpgEventRecord(
               BuildEventBodyRaw(1U, 1U, 1U, 1U, 0U, 1U, 0U, {}, vc_trailing, "op", {}, {}, {}),
               replayfold::kRftbFeatVectorClock, limits, out_ev, err),
           Verdict::kClean);

  std::vector<std::uint8_t> itc_bytes;
  CHECK_EQ(IntervalTreeClock::Seed().Encode(itc_bytes), ClockStatus::kOk);
  CHECK_NE(DecodeCpgEventRecord(
               BuildEventBodyRaw(1U, 1U, 1U, 1U, 0U, 2U, 0U, {}, itc_bytes, "op", {}, {}, {}), 0U,
               limits, out_ev, err),
           Verdict::kClean);
  CHECK_EQ(DecodeCpgEventRecord(
               BuildEventBodyRaw(1U, 1U, 1U, 1U, 0U, 2U, 0U, {}, itc_bytes, "op", {}, {}, {}),
               replayfold::kRftbFeatIntervalTreeClock, limits, out_ev, err),
           Verdict::kClean);

  // kNone with non-empty clock_bytes rejected.
  CHECK_NE(DecodeCpgEventRecord(
               BuildEventBodyRaw(1U, 1U, 1U, 1U, 0U, 0U, 0U, {}, vc_bytes, "op", {}, {}, {}),
               replayfold::kRftbFeatVectorClock, limits, out_ev, err),
           Verdict::kClean);

  // Invalid UTF-8 and control bytes in op_descriptor.
  const std::array<std::string_view, 7> bad_ops = {
      std::string_view("\x80", 1),         std::string_view("\xC0\xAF", 2),
      std::string_view("\xED\xA0\x80", 3), std::string_view("\x00", 1),
      std::string_view("\n", 1),           std::string_view("\x1F", 1),
      std::string_view("\x7F", 1),
  };
  for (std::string_view bad_op : bad_ops) {
    CHECK_NE(DecodeCpgEventRecord(
                 BuildEventBodyRaw(1U, 1U, 1U, 1U, 0U, 0U, 0U, {}, {}, bad_op, {}, {}, {}), 0U,
                 limits, out_ev, err),
             Verdict::kClean);
  }

  // snapshot_len > 0 without kHasStateSnapshot rejected; unknown event flag rejected; reserved !=
  // 0.
  const auto snap = StringToBytes("snap");
  CHECK_NE(DecodeCpgEventRecord(
               BuildEventBodyRaw(1U, 1U, 1U, 1U, 0U, 0U, 0U, {}, {}, "op", {}, {}, snap), 0U,
               limits, out_ev, err),
           Verdict::kClean);
  CHECK_NE(DecodeCpgEventRecord(
               BuildEventBodyRaw(1U, 1U, 1U, 1U, 0x10U, 0U, 0U, {}, {}, "op", {}, {}, {}), 0U,
               limits, out_ev, err),
           Verdict::kClean);
  CHECK_NE(
      DecodeCpgEventRecord(BuildEventBodyRaw(1U, 1U, 1U, 1U, 0U, 0U, 1U, {}, {}, "op", {}, {}, {}),
                           0U, limits, out_ev, err),
      Verdict::kClean);

  // Trailing byte inside record_len rejected; actor_id=0 on non-kMetadata rejected.
  auto with_tail = BuildEventBodyRaw(1U, 1U, 1U, 1U, 0U, 0U, 0U, {}, {}, "op", {}, {}, {});
  with_tail.push_back(0xFFU);
  CHECK_NE(DecodeCpgEventRecord(with_tail, 0U, limits, out_ev, err), Verdict::kClean);
  CHECK_NE(
      DecodeCpgEventRecord(BuildEventBodyRaw(1U, 0U, 1U, 1U, 0U, 0U, 0U, {}, {}, "op", {}, {}, {}),
                           0U, limits, out_ev, err),
      Verdict::kClean);
}

void TestValidateDagAndCheckConsistentCut() {
  // Out-of-order cross-thread drain order with parent ID > child ID accepted.
  {
    CpgEvent child;
    child.event_id = 10U;
    child.actor_id = 2U;
    child.seq_in_actor = 1U;
    child.kind = CpgEventKind::kSyncRecv;
    child.causal_deps = {200U};
    child.clock_tag = ClockTag::kVectorClock;
    child.clock_bytes = EncodeVcBytes({{1U, 1U}, {2U, 1U}});

    CpgEvent parent;
    parent.event_id = 200U;
    parent.actor_id = 1U;
    parent.seq_in_actor = 1U;
    parent.kind = CpgEventKind::kSyncSend;
    parent.clock_tag = ClockTag::kVectorClock;
    parent.clock_bytes = EncodeVcBytes({{1U, 1U}});

    const std::array<CpgEvent, 2> events = {child, parent};
    const CpgDagValidationResult res = ValidateCpgDag(events);
    CHECK_EQ(res.verdict, Verdict::kClean);
    CHECK_EQ(res.node_count, 2U);
    CHECK_EQ(res.edge_count, 1U);
    CHECK_FALSE(res.has_gaps);

    // CheckConsistentCut wrapper.
    const CutCheckResult cut_bad = CheckConsistentCut(events, std::array<EventId, 1>{10U});
    CHECK_CUT_EQ(cut_bad.status, CutStatus::kInconsistent);
    const CutCheckResult cut_ok = CheckConsistentCut(events, std::array<EventId, 2>{200U, 10U});
    CHECK_CUT_EQ(cut_ok.status, CutStatus::kConsistent);
  }

  // Duplicate event_id rejected.
  auto make_cpg = [](EventId id, ActorId actor, std::uint64_t seq, std::vector<EventId> deps = {},
                     ClockTag tag = ClockTag::kNone, std::vector<std::uint8_t> clock = {}) {
    CpgEvent ev;
    ev.event_id = id;
    ev.actor_id = actor;
    ev.seq_in_actor = seq;
    ev.clock_tag = tag;
    ev.causal_deps = std::move(deps);
    ev.clock_bytes = std::move(clock);
    return ev;
  };
  {
    const CpgEvent a = make_cpg(1U, 1U, 1U);
    const CpgEvent b = make_cpg(1U, 2U, 1U);
    CHECK_NE(ValidateCpgDag(std::array<CpgEvent, 2>{a, b}).verdict, Verdict::kClean);
  }

  // Causal cycle rejected.
  {
    const CpgEvent a = make_cpg(1U, 1U, 1U, {2U});
    const CpgEvent b = make_cpg(2U, 2U, 1U, {1U});
    CHECK_NE(ValidateCpgDag(std::array<CpgEvent, 2>{a, b}).verdict, Verdict::kClean);
  }

  // Missing dep flagged with gap awareness.
  {
    const CpgEvent a = make_cpg(2U, 1U, 1U, {99U});
    const auto r1 = ValidateCpgDag(std::array<CpgEvent, 1>{a});
    CHECK_NE(r1.verdict, Verdict::kClean);
    CHECK_FALSE(r1.missing_dep_with_trace_gap);

    CpgEvent gap;
    gap.event_id = 3U;
    gap.actor_id = 2U;
    gap.seq_in_actor = 2U;
    gap.kind = CpgEventKind::kDiscontinuityGap;
    gap.gap = CpgGapMetadata{2U, 1U, 2U, DropReason::kRingFull};
    const auto r2 = ValidateCpgDag(std::array<CpgEvent, 2>{a, gap});
    CHECK_NE(r2.verdict, Verdict::kClean);
    CHECK_TRUE(r2.missing_dep_with_trace_gap);
  }

  // Clock-edge non-monotonicity rejected (VC and ITC), including intra-actor program order.
  {
    const CpgEvent p = make_cpg(1U, 1U, 1U, {}, ClockTag::kVectorClock, EncodeVcBytes({{1U, 2U}}));
    const CpgEvent c =
        make_cpg(2U, 2U, 1U, {1U}, ClockTag::kVectorClock, EncodeVcBytes({{1U, 1U}, {2U, 1U}}));
    CHECK_NE(ValidateCpgDag(std::array<CpgEvent, 2>{p, c}).verdict, Verdict::kClean);

    const CpgEvent s1 = make_cpg(1U, 1U, 1U, {}, ClockTag::kVectorClock, EncodeVcBytes({{1U, 5U}}));
    const CpgEvent s2 = make_cpg(2U, 1U, 2U, {}, ClockTag::kVectorClock, EncodeVcBytes({{1U, 1U}}));
    CHECK_NE(ValidateCpgDag(std::array<CpgEvent, 2>{s1, s2}).verdict, Verdict::kClean);
    const CpgEvent eq2 =
        make_cpg(2U, 1U, 2U, {}, ClockTag::kVectorClock, EncodeVcBytes({{1U, 5U}}));
    CHECK_NE(ValidateCpgDag(std::array<CpgEvent, 2>{s1, eq2}).verdict, Verdict::kClean);
  }
  {
    IntervalTreeClock root = IntervalTreeClock::Seed();
    IntervalTreeClock l;
    IntervalTreeClock r;
    CHECK_EQ(root.Fork(l, r), ClockStatus::kOk);
    CHECK_EQ(l.Event(), ClockStatus::kOk);
    CHECK_EQ(r.Event(), ClockStatus::kOk);
    std::vector<std::uint8_t> lb;
    std::vector<std::uint8_t> rb;
    CHECK_EQ(l.Encode(lb), ClockStatus::kOk);
    CHECK_EQ(r.Encode(rb), ClockStatus::kOk);
    const CpgEvent p = make_cpg(1U, 1U, 1U, {}, ClockTag::kIntervalTreeClock, lb);
    const CpgEvent c = make_cpg(2U, 2U, 1U, {1U}, ClockTag::kIntervalTreeClock, rb);
    CHECK_NE(ValidateCpgDag(std::array<CpgEvent, 2>{p, c}).verdict, Verdict::kClean);
  }

  // CheckConsistentCut rejects invalid seq_in_actor == 0.
  {
    const CpgEvent bad = make_cpg(1U, 1U, 0U);
    const CutCheckResult res =
        CheckConsistentCut(std::array<CpgEvent, 1>{bad}, std::array<EventId, 1>{1U});
    CHECK_CUT_EQ(res.status, CutStatus::kInconsistent);
    CHECK_EQ(res.code, "invalid_seq_in_actor");
  }

  // Actor seq gap rejected without gap event, accepted with matching gap event.
  {
    const CpgEvent e1 = make_cpg(1U, 1U, 1U);
    const CpgEvent e3 = make_cpg(3U, 1U, 3U);
    CHECK_NE(ValidateCpgDag(std::array<CpgEvent, 2>{e1, e3}).verdict, Verdict::kClean);

    CpgEvent gap;
    gap.event_id = 2U;
    gap.actor_id = 1U;
    gap.seq_in_actor = 2U;
    gap.kind = CpgEventKind::kDiscontinuityGap;
    gap.gap = CpgGapMetadata{1U, 2U, 2U, DropReason::kRingFull};
    const auto ok = ValidateCpgDag(std::array<CpgEvent, 3>{e1, gap, e3});
    CHECK_EQ(ok.verdict, Verdict::kClean);
    CHECK_TRUE(ok.has_gaps);
  }
}

bool IsValidFuzzVerdict(Verdict v) noexcept {
  return v == Verdict::kClean || v == Verdict::kMalformedInput ||
         v == Verdict::kResourceExhaustion || v == Verdict::kInternalError;
}

void TestDeterministicFuzzSmoke() {
  CpgLimits limits;
  limits.max_file_bytes = 128ULL * 1024ULL;
  limits.max_header_bytes = 256U;
  limits.max_chunk_bytes = 64ULL * 1024ULL;
  limits.max_payload_bytes = 64ULL * 1024ULL - 20U;
  limits.max_record_bytes = 8192U;
  limits.max_events = 256U;
  limits.max_deps = 16U;
  limits.max_actors = 64U;
  limits.max_clock_bytes = 1024U;
  limits.max_input_bytes = 1024U;
  limits.max_output_bytes = 1024U;
  limits.max_snapshot_bytes = 1024U;
  limits.max_index_entries = 128U;

  // Seed corpus of valid RFTB traces.
  std::vector<std::vector<std::uint8_t>> corpus;
  {
    auto empty = BuildHeaderBytes();
    AppendBytes(empty, BuildTrailer(0U, 0U, 0U, 0U, empty.size()));
    corpus.push_back(std::move(empty));
  }
  {
    std::vector<std::uint8_t> buf;
    CpgStreamWriter w;
    CpgWriterOptions opts;
    opts.header.feature_flags = replayfold::kRftbFeatVectorClock;
    opts.max_chunk_events = 1U;
    Diagnostic err;
    CHECK_EQ(w.OpenCallback(
                 [&](std::span<const std::uint8_t> b, Diagnostic&) {
                   AppendBytes(buf, b);
                   return Verdict::kClean;
                 },
                 [&](bool, Diagnostic&) { return Verdict::kClean; }, opts, err),
             Verdict::kClean);
    CHECK_EQ(w.WriteActorEntry({1U, "w"}, err), Verdict::kClean);
    CpgEvent ev;
    ev.event_id = 1U;
    ev.actor_id = 1U;
    ev.seq_in_actor = 1U;
    ev.clock_tag = ClockTag::kVectorClock;
    ev.clock_bytes = EncodeVcBytes({{1U, 1U}});
    ev.op_descriptor = "step";
    ev.input_bytes = StringToBytes("ab");
    CHECK_EQ(w.WriteEvent(ev, err), Verdict::kClean);
    CpgEvent gap;
    gap.event_id = 2U;
    gap.actor_id = 1U;
    gap.seq_in_actor = 3U;
    gap.kind = CpgEventKind::kDiscontinuityGap;
    gap.gap = CpgGapMetadata{2U, 2U, 3U, DropReason::kRingFull};
    CHECK_EQ(w.WriteEvent(gap, err), Verdict::kClean);
    CHECK_EQ(w.WriteRawChunk(0x9999U, replayfold::kRftbChunkFlagOptional, 0U, StringToBytes("skip"),
                             err),
             Verdict::kClean);
    CHECK_EQ(w.Finalize(false, err), Verdict::kClean);
    corpus.push_back(std::move(buf));
  }

  SplitMix64 rng(0x5246544246555A5AULL);
  constexpr std::size_t kMutationIters = 25000U;
  constexpr std::size_t kRandomIters = 2000U;

  for (std::size_t iter = 0U; iter < kMutationIters; ++iter) {
    std::vector<std::uint8_t> buf = corpus[rng.NextIndex(corpus.size())];
    const std::size_t muts = 1U + rng.NextIndex(3U);
    for (std::size_t m = 0U; m < muts; ++m) {
      const std::size_t op = rng.NextIndex(5U);
      if (op == 0U && !buf.empty()) {
        const std::size_t pos = rng.NextIndex(buf.size());
        buf[pos] = static_cast<std::uint8_t>(buf[pos] ^ (1U << rng.NextIndex(8U)));
      } else if (op == 1U && !buf.empty()) {
        buf.resize(rng.NextIndex(buf.size()));
      } else if (op == 2U && buf.size() >= 4U) {
        const std::size_t pos = rng.NextIndex(buf.size() - 3U);
        WriteU32Le(buf, pos, static_cast<std::uint32_t>(rng.Next()));
      } else if (op == 3U && !buf.empty()) {
        const std::size_t pos = rng.NextIndex(buf.size());
        buf[pos] = static_cast<std::uint8_t>(rng.Next() & 0xFFU);
      } else if (op == 4U && buf.size() < 4096U) {
        const std::size_t extra = rng.NextIndex(16U);
        for (std::size_t e = 0U; e < extra; ++e) {
          buf.push_back(static_cast<std::uint8_t>(rng.Next() & 0xFFU));
        }
      }
    }

    const auto rd = ReadAllFromBytes(buf, limits);
    CHECK_TRUE(IsValidFuzzVerdict(rd.open_verdict));
    CHECK_TRUE(IsValidFuzzVerdict(rd.read_verdict));
    if (rd.read_verdict == Verdict::kClean && rd.eof_status == CpgEofStatus::kEofComplete) {
      const auto dag = ValidateCpgDag(rd.events, limits);
      CHECK_TRUE(IsValidFuzzVerdict(dag.verdict) || dag.verdict == Verdict::kInvalidHistory);
    }
  }

  for (std::size_t iter = 0U; iter < kRandomIters; ++iter) {
    const std::size_t len = rng.NextIndex(256U);
    std::vector<std::uint8_t> buf(len);
    for (auto& b : buf) {
      b = static_cast<std::uint8_t>(rng.Next() & 0xFFU);
    }
    if ((iter % 4U) == 0U && buf.size() >= 4U) {
      buf[0] = 'R';
      buf[1] = 'F';
      buf[2] = 'T';
      buf[3] = 'B';
    }
    const auto rd = ReadAllFromBytes(buf, limits);
    CHECK_TRUE(IsValidFuzzVerdict(rd.open_verdict));
    CHECK_TRUE(IsValidFuzzVerdict(rd.read_verdict));
  }
}

void TestAuditRegressions() {
  // OpenFile must validate options/header before creating or truncating disk files.
  const auto tmp_dir = std::filesystem::temp_directory_path() / "replayfold_cpg_audit_test";
  std::error_code ec;
  std::filesystem::remove_all(tmp_dir, ec);
  std::filesystem::create_directories(tmp_dir, ec);
  const auto missing_path = tmp_dir / "should_not_exist.rftb";
  const auto existing_path = tmp_dir / "preserve_me.rftb";
  {
    std::ofstream out(existing_path, std::ios::binary);
    out << "KEEP";
  }

  CpgWriterOptions bad_opts;
  bad_opts.max_chunk_events = 0U;
  bad_opts.force_overwrite = true;
  CpgStreamWriter writer;
  Diagnostic err;
  CHECK_NE(writer.OpenFile(missing_path, bad_opts, err), Verdict::kClean);
  CHECK_FALSE(std::filesystem::exists(missing_path));
  CHECK_NE(writer.OpenFile(existing_path, bad_opts, err), Verdict::kClean);
  {
    std::ifstream in(existing_path, std::ios::binary);
    const std::string body((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    CHECK_EQ(body, "KEEP");
  }
  std::filesystem::remove_all(tmp_dir, ec);

  // Tiny truncated file declaring an 8 MiB chunk payload must fail cleanly.
  CpgFileHeader hdr;
  std::array<std::uint8_t, 64U> hdr_bytes{};
  CHECK_EQ(EncodeCpgFileHeader(hdr, hdr_bytes, err), Verdict::kClean);
  std::vector<std::uint8_t> truncated(hdr_bytes.begin(), hdr_bytes.end());
  const std::uint16_t ev_type = static_cast<std::uint16_t>(CpgChunkType::kEvents);
  truncated.push_back(static_cast<std::uint8_t>(ev_type & 0xFFU));
  truncated.push_back(static_cast<std::uint8_t>((ev_type >> 8U) & 0xFFU));
  truncated.push_back(0U);
  truncated.push_back(0U);
  // 8 MiB payload_len LE = 00 00 80 00.
  truncated.push_back(0x00U);
  truncated.push_back(0x00U);
  truncated.push_back(0x80U);
  truncated.push_back(0x00U);
  for (int i = 0; i < 8; ++i) {
    truncated.push_back(0U);
  }
  const auto rd = ReadAllFromBytes(truncated, CpgLimits{});
  CHECK_NE(rd.read_verdict, Verdict::kClean);
  CHECK_EQ(rd.eof_status, CpgEofStatus::kEofTruncatedMidRecord);
}

}  // namespace

int main() {
  using replayfold::test::RunTest;
  RunTest("to_string_non_empty", TestToStringNonEmpty);
  RunTest("crc32c_vectors_and_invariance", TestCrc32cVectorsAndInvariance);
  RunTest("header_layout_and_rejections", TestHeaderLayoutAndRejections);
  RunTest("chunk_framing_forward_compat_and_index_checks",
          TestChunkFramingForwardCompatAndIndexChecks);
  RunTest("crash_truncation_every_byte_offset", TestCrashTruncationEveryByteOffset);
  RunTest("event_records_all_kinds_and_validation", TestEventRecordsAllKindsAndValidation);
  RunTest("validate_dag_and_check_consistent_cut", TestValidateDagAndCheckConsistentCut);
  RunTest("deterministic_fuzz_smoke_27000_iters", TestDeterministicFuzzSmoke);
  RunTest("audit_regressions", TestAuditRegressions);
  return replayfold::test::SummarizeAndExitCode("test_cpg_format");
}
