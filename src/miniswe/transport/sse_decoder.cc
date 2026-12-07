// Copyright 2026 MiniSWE++ contributors
// Use of this source code is governed by a BSD-style license.

#include "miniswe/transport/sse_decoder.h"

#include <utility>

namespace miniswe {

namespace {
constexpr uint8_t kBom[3] = {0xEF, 0xBB, 0xBF};

bool AllDigits(const std::string& value) {
  if (value.empty()) return false;
  for (char c : value) {
    if (c < '0' || c > '9') return false;
  }
  return true;
}
}  // namespace

SseDecoder::SseDecoder() = default;
SseDecoder::SseDecoder(Limits limits) : limits_(limits) {}
SseDecoder::~SseDecoder() = default;

size_t SseDecoder::buffered_bytes() const {
  return events_bytes_ + line_.size() + data_.size() + event_type_.size();
}

void SseDecoder::Fail(Error error) {
  if (error_ == Error::kNone) error_ = error;
}

SseDecoder::Error SseDecoder::Feed(base::span<const uint8_t> bytes) {
  for (uint8_t byte : bytes) {
    if (error_ != Error::kNone) break;
    if (stream_position_ < sizeof(kBom)) {
      if (byte == kBom[stream_position_]) {
        bom_candidate_.push_back(static_cast<char>(byte));
        ++stream_position_;
        if (stream_position_ == sizeof(kBom)) bom_candidate_.clear();  // BOM: drop
        continue;
      }
      // Not a BOM after all: replay the bytes held back so far.
      stream_position_ = sizeof(kBom);
      std::string held = std::move(bom_candidate_);
      bom_candidate_.clear();
      for (char c : held) ProcessByte(static_cast<uint8_t>(c));
      if (error_ != Error::kNone) break;
    }
    ProcessByte(byte);
  }
  return error_;
}

void SseDecoder::ProcessByte(uint8_t byte) {
  if (previous_was_cr_) {
    previous_was_cr_ = false;
    if (byte == '\n') return;  // second half of CRLF
  }
  if (byte == '\r') {
    previous_was_cr_ = true;
    EndOfLine();
    return;
  }
  if (byte == '\n') {
    EndOfLine();
    return;
  }
  line_.push_back(static_cast<char>(byte));
  if (line_.size() > limits_.max_line_bytes) {
    Fail(Error::kLineTooLong);
  } else if (buffered_bytes() > limits_.max_buffered_bytes) {
    Fail(Error::kBufferFull);
  }
}

void SseDecoder::EndOfLine() {
  ProcessLine();
  line_.clear();
}

void SseDecoder::ProcessLine() {
  if (line_.empty()) {
    DispatchEvent();
    return;
  }
  if (line_[0] == ':') return;  // comment / heartbeat

  std::string field;
  std::string value;
  size_t colon = line_.find(':');
  if (colon == std::string::npos) {
    field = line_;
  } else {
    field = line_.substr(0, colon);
    value = line_.substr(colon + 1);
    if (!value.empty() && value[0] == ' ') value.erase(0, 1);
  }

  if (field == "data") {
    data_ += value;
    data_ += '\n';
    has_data_ = true;
    event_has_content_ = true;
  } else if (field == "event") {
    event_type_ = std::move(value);
    event_has_content_ = true;
  } else if (field == "id") {
    if (value.find('\0') == std::string::npos) last_event_id_ = std::move(value);
    event_has_content_ = true;
  } else if (field == "retry") {
    if (AllDigits(value) && value.size() < 18) {
      retry_ms_ = std::stoll(value);
    }
    event_has_content_ = true;
  }
  // Unknown fields are ignored.

  if (data_.size() + event_type_.size() > limits_.max_event_bytes) {
    Fail(Error::kEventTooLarge);
  } else if (buffered_bytes() > limits_.max_buffered_bytes) {
    Fail(Error::kBufferFull);
  }
}

void SseDecoder::DispatchEvent() {
  if (!has_data_) {
    // No data: the event is not dispatched (the spec resets the buffers).
    event_type_.clear();
    data_.clear();
    event_has_content_ = false;
    return;
  }
  if (!data_.empty() && data_.back() == '\n') data_.pop_back();
  SseEvent event;
  event.event = event_type_.empty() ? "message" : event_type_;
  event.data = std::move(data_);
  event.id = last_event_id_;
  event.retry_ms = retry_ms_;
  events_bytes_ += event.data.size() + event.event.size() + event.id.size();
  events_.push_back(std::move(event));
  data_.clear();
  event_type_.clear();
  retry_ms_.reset();
  has_data_ = false;
  event_has_content_ = false;
}

void SseDecoder::Finish() {
  if (finished_) return;
  finished_ = true;
  if (error_ != Error::kNone) return;
  if (!bom_candidate_.empty()) {
    std::string held = std::move(bom_candidate_);
    bom_candidate_.clear();
    stream_position_ = sizeof(kBom);
    for (char c : held) ProcessByte(static_cast<uint8_t>(c));
  }
  // A final line without a terminator and an event without its blank line are
  // discarded, as the SSE specification requires.
  incomplete_at_eof_ = !line_.empty() || has_data_ || event_has_content_;
  line_.clear();
  data_.clear();
  event_type_.clear();
  has_data_ = false;
  event_has_content_ = false;
}

std::vector<SseEvent> SseDecoder::TakeEvents() {
  std::vector<SseEvent> out = std::move(events_);
  events_.clear();
  events_bytes_ = 0;
  return out;
}

}  // namespace miniswe
