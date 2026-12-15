// Copyright 2026 MiniSWE++ contributors
// Use of this source code is governed by a BSD-style license.

/// @file
/// Text of a conversation that scrolls in the terminal, with a small block at the bottom
/// that is redrawn: bytes in, bytes out, no I/O. Everything above the block belongs to
/// the terminal and is never touched again.
///
/// Finished text is written as whole lines and the terminal wraps it, so a long line can
/// be copied in one piece and follows a resize. The rows of the block are cut by this
/// class and written with automatic wrapping off, so each is exactly one row. The line
/// that is still arriving belongs to the block until its end comes; once it needs more
/// than half of the screen, its upper rows are written as finished.
///
/// The cursor must stand at the start of an empty row before the first Draw(). A tab in
/// the text becomes spaces up to the next multiple of 8 in its line, so that its width
/// does not depend on where the line wraps. Other control characters and
/// escape sequences that are no colors are dropped.

#ifndef MINISWE_TERMINAL_LIVE_SCREEN_H_
#define MINISWE_TERMINAL_LIVE_SCREEN_H_

#include <string>
#include <string_view>
#include <vector>

namespace miniswe::terminal {

class LiveScreen {
 public:
  struct Block {
    std::vector<std::string> rows;  ///< may hold colors; cut to the width here
    int cursor_row = 0;             ///< in |rows|
    int cursor_column = 0;
  };

  LiveScreen(int columns, int rows);

  /// Text of the conversation. Shown by the next Draw().
  void Append(std::string_view text);
  /// The bytes that write the finished lines and draw the unfinished one and |block|.
  /// Empty if nothing changed. A block higher than the screen less one row (less the
  /// rows of the unfinished line) loses rows from the top, but not the one with the
  /// cursor.
  std::string Draw(const Block& block);
  /// The window has a new size; the terminal is expected to rewrap what it shows. The
  /// next Draw() draws afresh.
  void Resize(int columns, int rows);
  /// Removes the block and ends the unfinished line; the next Draw() starts afresh.
  std::string Leave();

 private:
  /// The first |length| bytes of the unfinished line become a finished one.
  void FinishRow(size_t length);
  /// Goes to the start of the block, clears it and writes the finished lines.
  std::string ReplaceBlock();
  /// Counts |above_| for the width that the window has now.
  void MeasureBlock();

  int columns_;
  int rows_;
  std::string held_;     ///< the start of an escape sequence or character
  std::string ready_;    ///< finished lines, each with its "\n", not yet written
  std::string tail_;     ///< the unfinished line, less the rows it gave up
  int given_up_ = 0;     ///< columns of those rows
  std::string color_;    ///< in force where |ready_| starts
  bool drawn_ = false;   ///< a block is on the screen
  bool dirty_ = false;   ///< something other than the block changed
  Block requested_;      ///< what Draw() was last asked for
  Block shown_;          ///< what it drew, with the unfinished line
  int above_ = 0;        ///< rows from the cursor up to where the block starts
};

}  // namespace miniswe::terminal

#endif  // MINISWE_TERMINAL_LIVE_SCREEN_H_
