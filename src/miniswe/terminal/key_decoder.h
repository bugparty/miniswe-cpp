// Copyright 2026 MiniSWE++ contributors
// Use of this source code is governed by a BSD-style license.

/// @file
/// Bytes from a terminal to keys, pastes and replies of the terminal. Knows no clock:
/// the caller says when the silence is over. Does no I/O.

#ifndef MINISWE_TERMINAL_KEY_DECODER_H_
#define MINISWE_TERMINAL_KEY_DECODER_H_

#include <string>
#include <string_view>
#include <vector>

namespace miniswe::terminal {

struct Key {
  enum class Code {
    kText,      ///< |text| is one character
    kPaste,     ///< |text| is all of it, "\n" for every line end, no other control but tab
    kControl,   ///< |text| is the lower-case letter; Ctrl+J is one of them
    kEnter, kTab, kEscape, kBackspace, kDelete,
    kUp, kDown, kLeft, kRight, kHome, kEnd,
    kKittyReply,        ///< the terminal speaks the Kitty keyboard protocol
    kDeviceAttributes,  ///< answer to `CSI c`
  };
  Code code = Code::kText;
  std::string text;
  bool shift = false;
  bool alt = false;
  bool alone = false;  ///< nothing else came in the same Feed() and nothing was pending
};

/// Understands the legacy sequences, `CSI ... u` (Kitty keyboard protocol, flag 1) and
/// `CSI 27;m;c ~` (modifyOtherKeys). Esc before a key is Alt, also before a sequence.
/// Unknown sequences and OSC, DCS and APC strings are dropped, so are keys with Ctrl
/// that are no letter and keys with Super, Hyper or Meta.
class KeyDecoder {
 public:
  enum class Pending { kNone, kEscape, kSequence };

  std::vector<Key> Feed(std::string_view bytes);
  /// What waits for more bytes. The caller runs Flush() after 10 ms (`kEscape`) or 50 ms
  /// (`kSequence`) of silence. Inside a paste nothing is pending: it ends only at
  /// `CSI 201~`, however long the terminal is silent.
  Pending pending() const;
  /// `kEscape` becomes the Esc key; an incomplete sequence or character is dropped.
  std::vector<Key> Flush();

 private:
  /// Decodes one key at the start of |in|. Returns the bytes it used, 0 if more are
  /// needed. Keys go to |out|; the bytes of a dropped sequence are used without a key.
  size_t Parse(std::string_view in, bool flush, std::vector<Key>& out);
  size_t ParseCsi(std::string_view in, std::vector<Key>& out);
  /// Decodes what is buffered; returns how many pieces of input it used.
  size_t Run(bool flush, std::vector<Key>& out);

  std::string buffer_;
  bool in_paste_ = false;
  std::string paste_;
};

}  // namespace miniswe::terminal

#endif  // MINISWE_TERMINAL_KEY_DECODER_H_
