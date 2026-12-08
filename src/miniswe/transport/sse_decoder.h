// Copyright 2026 MiniSWE++ contributors
// Use of this source code is governed by a BSD-style license.

/// @file
/// Incremental Server-Sent Events decoder (WHATWG HTML "event stream" parsing). It knows
/// nothing about OpenAI: "[DONE]" is just a data string here.

#ifndef MINISWE_TRANSPORT_SSE_DECODER_H_
#define MINISWE_TRANSPORT_SSE_DECODER_H_

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "base/containers/span.h"

namespace miniswe {

struct SseEvent {
  std::string event;  ///< "message" when the stream gave no event field
  std::string data;   ///< data lines joined with `\n` (no trailing newline)
  std::string id;     ///< last event ID seen on the stream so far
  std::optional<int64_t> retry_ms;
};

class SseDecoder {
 public:
  struct Limits {
    size_t max_line_bytes = 1 << 20;
    size_t max_event_bytes = 4 << 20;   ///< data + event + id of one event
    size_t max_buffered_bytes = 8 << 20;  ///< undelivered events plus partial input
  };

  enum class Error { kNone, kLineTooLong, kEventTooLarge, kBufferFull };

  SseDecoder();
  explicit SseDecoder(Limits limits);
  ~SseDecoder();

  /// Accepts any slicing of the stream. Complete events become available through
  /// TakeEvents(). After an error the decoder ignores further input and keeps
  /// reporting the error. Events completed before the error remain available.
  Error Feed(base::span<const uint8_t> bytes);

  /// Signals end of input. A pending incomplete event is discarded (per the SSE spec)
  /// and reported through has_incomplete_event().
  void Finish();

  std::vector<SseEvent> TakeEvents();

  Error error() const { return error_; }
  /// True after Finish() if input ended inside an event (data/fields without the
  /// terminating blank line, or a partial line).
  bool has_incomplete_event() const { return incomplete_at_eof_; }
  /// Bytes currently buffered (partial line, partial event and undelivered events).
  size_t buffered_bytes() const;

 private:
  void ProcessByte(uint8_t byte);
  void EndOfLine();
  void ProcessLine();
  void DispatchEvent();
  void Fail(Error error);

  Limits limits_;
  Error error_ = Error::kNone;
  std::vector<SseEvent> events_;
  size_t events_bytes_ = 0;

  /// BOM handling: the first 3 bytes of the stream.
  size_t stream_position_ = 0;
  std::string bom_candidate_;

  std::string line_;
  bool previous_was_cr_ = false;

  std::string data_;
  bool has_data_ = false;
  std::string event_type_;
  std::string last_event_id_;
  std::optional<int64_t> retry_ms_;
  bool event_has_content_ = false;  ///< any field line seen since the last dispatch
  bool incomplete_at_eof_ = false;
  bool finished_ = false;
};

}  // namespace miniswe

#endif  // MINISWE_TRANSPORT_SSE_DECODER_H_
