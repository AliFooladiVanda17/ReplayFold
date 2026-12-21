#pragma once

#include "replayfold/trace.hpp"

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace replayfold {

// Callback used by ParseTraceEventLine to record and check uniqueness of
// event_id before validating remaining fields (matching ParseTraceJsonl order).
// Returns true if inserted (new), false if duplicate.
using EventIdInsertFn = bool (*)(void* ctx, EventId id);

// Strips a single trailing '\r' (CRLF line ending), rejects embedded '\r' and
// blank lines. Operates on a single line with its trailing '\n' removed.
Verdict NormalizeTraceLine(std::string_view& line, std::size_t line_num, Diagnostic& out_error);

// Strictly validates and parses line 1 (header record) of a JSONL trace.
bool ParseTraceHeaderLine(std::string_view raw_line, std::size_t line_num, const Limits& limits,
                          TraceHeader& out_header, ParseResult& out_error);

// Strictly validates and parses an event record line of a JSONL trace.
// `insert_id` may be null only if duplicate checking is handled externally.
bool ParseTraceEventLine(std::string_view raw_line, std::size_t line_num, Model model,
                         const Limits& limits, EventIdInsertFn insert_id, void* insert_ctx,
                         Event& out_event, ParseResult& out_error);

// Appends canonical LF-terminated JSONL header / event lines to `out`.
void AppendTraceHeaderJsonl(const TraceHeader& header, std::uint64_t event_count, bool is_ordered,
                            std::string& out);
void AppendTraceEventJsonl(const Event& ev, std::string& out);

}  // namespace replayfold
