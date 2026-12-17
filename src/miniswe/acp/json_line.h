// Copyright 2026 MiniSWE++ contributors
// Use of this source code is governed by a BSD-style license.

/// @file
/// Newline-delimited JSON, the framing of ACP on stdio: one message per line.

#ifndef MINISWE_ACP_JSON_LINE_H_
#define MINISWE_ACP_JSON_LINE_H_

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>

#include "base/values.h"

namespace miniswe::acp {

/// The longest line that a `LineSplitter` accepts, in bytes.
inline constexpr size_t kMaxLine = 64 << 20;

/// |text| with every invalid UTF-8 sequence replaced by U+FFFD, so that it can be put
/// into a JSON string (`base::WriteJson` refuses invalid UTF-8).
std::string ToValidUtf8(std::string_view text);

/// |message| as compact JSON followed by `"\n"`. Its strings must already be valid
/// UTF-8. Returns an empty string if it cannot be encoded.
std::string EncodeLine(const base::Value& message);

/// Cuts a byte stream into lines. A line ends at `"\n"`; a `"\r"` before it is dropped.
class LineSplitter {
 public:
  /// Appends bytes read from the stream.
  void Feed(std::string_view bytes);

  /// The next complete line without its terminator, or nullopt if there is none (or the
  /// splitter overflowed).
  std::optional<std::string> Next();

  /// Whether a line is longer than `kMaxLine`. The splitter then yields nothing more.
  bool overflowed() const { return overflowed_; }

 private:
  void Overflow();

  std::string buffer_;      ///< Bytes not yet returned, from |start_| on.
  size_t start_ = 0;        ///< Where the next line begins in |buffer_|.
  size_t scan_ = 0;         ///< Where the search for `"\n"` resumes.
  size_t tail_start_ = 0;   ///< Where the unfinished last line begins.
  bool overflowed_ = false;
};

}  // namespace miniswe::acp

#endif  // MINISWE_ACP_JSON_LINE_H_
