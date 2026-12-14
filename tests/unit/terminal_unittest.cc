// Copyright 2026 MiniSWE++ contributors
// Use of this source code is governed by a BSD-style license.

/// @file
/// The parts of the interactive terminal that do no I/O. The live screen is tested
/// against a model of a terminal that lives here: cursor moves, `J`, colors, automatic
/// wrapping with the wrap pending after the last column, scrolling into a scrollback,
/// and a resize that either rewraps the text (most terminals) or cuts it (xterm).

#include <algorithm>
#include <cstdio>
#include <deque>
#include <random>
#include <string>
#include <vector>

#include "miniswe/terminal/editor.h"
#include "miniswe/terminal/key_decoder.h"
#include "miniswe/terminal/live_screen.h"
#include "miniswe/terminal/menu.h"
#include "miniswe/terminal/width.h"
#include "tests/terminal_model.h"
#include "tests/test_util.h"

using namespace miniswe::terminal;

namespace {

std::string Utf8(char32_t code) {
  std::string out;
  if (code < 0x80) {
    out += static_cast<char>(code);
  } else if (code < 0x800) {
    out += static_cast<char>(0xC0 | (code >> 6));
    out += static_cast<char>(0x80 | (code & 0x3F));
  } else if (code < 0x10000) {
    out += static_cast<char>(0xE0 | (code >> 12));
    out += static_cast<char>(0x80 | ((code >> 6) & 0x3F));
    out += static_cast<char>(0x80 | (code & 0x3F));
  } else {
    out += static_cast<char>(0xF0 | (code >> 18));
    out += static_cast<char>(0x80 | ((code >> 12) & 0x3F));
    out += static_cast<char>(0x80 | ((code >> 6) & 0x3F));
    out += static_cast<char>(0x80 | (code & 0x3F));
  }
  return out;
}

// ---------------------------------------------------------------------------------------
// Widths

MINISWE_TEST(WidthOfTextAndCut) {
  EXPECT_EQ(ColumnsOf(U'a'), 1);
  EXPECT_EQ(ColumnsOf(U'世'), 2);
  EXPECT_EQ(ColumnsOf(U'́'), 0);
  EXPECT_EQ(ColumnsOf(U'\x01'), -1);
  EXPECT_EQ(ColumnsOf(std::string_view("a\xe4\xb8\x96\x1b[31mb\x1b[0m\t")), 8);
  EXPECT_EQ(ColumnsOf(std::string_view("")), 0);
  EXPECT_EQ(CutToColumns("abcdef", 3), std::string("abc"));
  EXPECT_EQ(CutToColumns("a\xe4\xb8\x96", 2), std::string("a"));  // a wide one does not fit
  EXPECT_EQ(CutToColumns("a\xe4\xb8\x96", 3), std::string("a\xe4\xb8\x96"));
  // Colors stay, also those after the cut, so that the reset is not lost.
  EXPECT_EQ(CutToColumns("ab\x1b[31mcd\x1b[0m", 3), std::string("ab\x1b[31mc\x1b[0m"));
  EXPECT_EQ(CutToColumns("abc", 0), std::string());
  EXPECT_EQ(CutToColumns("\tab", 5), std::string("\ta"));
}

// ---------------------------------------------------------------------------------------
// Key decoder

std::string Describe(const Key& key) {
  static const char* const kNames[] = {"text", "paste", "control", "enter", "tab", "escape",
                                       "backspace", "delete", "up", "down", "left", "right",
                                       "home", "end", "kitty", "attributes"};
  std::string out = kNames[static_cast<int>(key.code)];
  if (!key.text.empty()) out += ":" + key.text;
  if (key.shift) out += "+shift";
  if (key.alt) out += "+alt";
  return out;
}

std::string Describe(const std::vector<Key>& keys) {
  std::string out;
  for (const Key& key : keys) out += (out.empty() ? "" : " ") + Describe(key);
  return out;
}

struct Case {
  std::string bytes;
  std::string keys;
};

const std::vector<Case>& Cases() {
  static const std::vector<Case> cases = {
      {"a", "text:a"},
      {"\xc3\xa9", "text:\xc3\xa9"},
      {"\xf0\x9f\x98\x80", "text:\xf0\x9f\x98\x80"},
      {"\r", "enter"},
      {"\n", "control:j"},
      {"\t", "tab"},
      {"\x7f", "backspace"},
      {"\x08", "backspace"},
      {"\x01", "control:a"},
      {"\x03", "control:c"},
      {"\x04", "control:d"},
      {"\x1a", "control:z"},
      {"\x1c", ""},
      {"\x1b[A", "up"},
      {"\x1b[B", "down"},
      {"\x1b[C", "right"},
      {"\x1b[D", "left"},
      {"\x1b[H", "home"},
      {"\x1b[F", "end"},
      {"\x1b[1~", "home"},
      {"\x1b[4~", "end"},
      {"\x1b[7~", "home"},
      {"\x1b[8~", "end"},
      {"\x1b[3~", "delete"},
      {"\x1bOA", "up"},
      {"\x1bOH", "home"},
      {"\x1bOP", ""},
      {"\x1b[Z", "tab+shift"},
      {"\x1b[1;3A", "up+alt"},
      {"\x1b\x1b[A", "up+alt"},
      {"\x1b[1;2A", "up+shift"},
      {"\x1b[1;5A", ""},  // Ctrl+Up: no use for it
      {"\x1b[1;1:3A", ""},
      {"\x1b\r", "enter+alt"},
      {"\x1b" "b", "text:b+alt"},
      {"\x1b\x7f", "backspace+alt"},
      // Kitty keyboard protocol, flag 1.
      {"\x1b[13;2u", "enter+shift"},
      {"\x1b[13;2:1u", "enter+shift"},
      {"\x1b[13;3u", "enter+alt"},
      {"\x1b[13u", "enter"},
      {"\x1b[57414u", "enter"},
      {"\x1b[57417u", "left"},  // the number pad
      {"\x1b[57419u", "up"},
      {"\x1b[57426u", "delete"},
      {"\x1b[9u", "tab"},
      {"\x1b[27u", "escape"},
      {"\x1b[127u", "backspace"},
      {"\x1b[97;1:3u", ""},       // a release
      {"\x1b[97;1:2u", "text:a"},  // a repeat
      {"\x1b[97;65u", "text:a"},   // Caps Lock is masked
      {"\x1b[97;129u", "text:a"},  // Num Lock too
      {"\x1b[97;3u", "text:a+alt"},
      {"\x1b[97;2u", "text:A+shift"},
      {"\x1b[99;5u", "control:c"},
      {"\x1b[99;6u", "control:c+shift"},
      {"\x1b[106;5u", "control:j"},
      {"\x1b[228u", "text:\xc3\xa4"},
      {"\x1b[57344u", ""},   // a key without text
      {"\x1b[49;5u", ""},    // Ctrl+1
      {"\x1b[97;9u", ""},    // Super
      {"\x1b[?1u", "kitty"},
      {"\x1b[?0u", "kitty"},
      // modifyOtherKeys.
      {"\x1b[27;2;13~", "enter+shift"},
      {"\x1b[27;3;13~", "enter+alt"},
      {"\x1b[27;5;99~", "control:c"},
      {"\x1b[27;1;97~", "text:a"},
      {"\x1b[?62;4c", "attributes"},
      // Dropped.
      {"\x1b[2~", ""},
      {"\x1b[5~", ""},
      {"\x1b[<0;10;5M", ""},
      {"\x1b[M ab", ""},
      {"\x1b[?25l", ""},
      {"\x1b[38;5;1m", ""},
      {"\x1b[201~", ""},
      {"\x1b]0;title\x07", ""},
      {"\x1b]52;c;abc\x1b\\", ""},
      {"\x1bP>|term\x1b\\", ""},
      {"\x1b_Gi=1;OK\x1b\\", ""},
      {"\xff", ""},
  };
  return cases;
}

MINISWE_TEST(KeyDecoderTable) {
  for (const Case& test : Cases()) {
    KeyDecoder decoder;
    const std::string got = Describe(decoder.Feed(test.bytes));
    if (got != test.keys) {
      ::miniswe::testing::Fail(__FILE__, __LINE__,
                               "bytes of '" + test.keys + "' gave '" + got + "'");
    }
    EXPECT_EQ(decoder.pending() == KeyDecoder::Pending::kNone, true);
  }
}

// Every sequence split at each byte, and cut in two at each place: the keys are the same
// and nothing shows before the last byte.
MINISWE_TEST(KeyDecoderEverySplit) {
  for (const Case& test : Cases()) {
    const std::string& bytes = test.bytes;
    {
      KeyDecoder decoder;
      std::vector<Key> keys;
      for (size_t i = 0; i < bytes.size(); ++i) {
        const std::vector<Key> part = decoder.Feed(bytes.substr(i, 1));
        if (i + 1 < bytes.size() && !part.empty() && test.keys != "") {
          // A text and its Alt form differ only by a byte that comes first.
          if (bytes.size() != 2 || bytes[0] != '\x1b') {
            ::miniswe::testing::Fail(__FILE__, __LINE__,
                                     "key before the end of '" + test.keys + "'");
          }
        }
        keys.insert(keys.end(), part.begin(), part.end());
      }
      EXPECT_EQ(Describe(keys), test.keys);
    }
    for (size_t cut = 1; cut < bytes.size(); ++cut) {
      KeyDecoder decoder;
      std::vector<Key> keys = decoder.Feed(bytes.substr(0, cut));
      const std::vector<Key> rest = decoder.Feed(bytes.substr(cut));
      keys.insert(keys.end(), rest.begin(), rest.end());
      EXPECT_EQ(Describe(keys), test.keys);
    }
  }
}

MINISWE_TEST(KeyDecoderEscape) {
  KeyDecoder decoder;
  EXPECT_EQ(Describe(decoder.Feed("\x1b")), std::string());
  EXPECT_TRUE(decoder.pending() == KeyDecoder::Pending::kEscape);
  const std::vector<Key> flushed = decoder.Flush();
  EXPECT_EQ(Describe(flushed), std::string("escape"));
  ASSERT_TRUE(flushed.size() == 1);
  EXPECT_TRUE(flushed[0].alone);
  EXPECT_TRUE(decoder.pending() == KeyDecoder::Pending::kNone);
  EXPECT_EQ(Describe(decoder.Flush()), std::string());

  // Esc before another key, in one read or two, is Alt.
  EXPECT_EQ(Describe(decoder.Feed("\x1b" "x")), std::string("text:x+alt"));
  decoder.Feed("\x1b");
  EXPECT_EQ(Describe(decoder.Feed("\x1b[A")), std::string("up+alt"));
  // Esc Esc: Alt+Esc after silence.
  decoder.Feed("\x1b\x1b");
  EXPECT_TRUE(decoder.pending() == KeyDecoder::Pending::kEscape);
  EXPECT_EQ(Describe(decoder.Flush()), std::string("escape+alt"));
  // A thousand escapes do not recurse a thousand deep.
  decoder.Feed(std::string(100000, '\x1b'));
  decoder.Flush();
  EXPECT_TRUE(decoder.pending() == KeyDecoder::Pending::kNone);
}

MINISWE_TEST(KeyDecoderIncompleteIsDropped) {
  KeyDecoder decoder;
  EXPECT_EQ(Describe(decoder.Feed("\x1b[1;")), std::string());
  EXPECT_TRUE(decoder.pending() == KeyDecoder::Pending::kSequence);
  EXPECT_EQ(Describe(decoder.Flush()), std::string());
  EXPECT_TRUE(decoder.pending() == KeyDecoder::Pending::kNone);
  EXPECT_EQ(Describe(decoder.Feed("A")), std::string("text:A"));  // not the end of a sequence

  decoder.Feed("\xe4\xb8");  // half a character
  EXPECT_TRUE(decoder.pending() == KeyDecoder::Pending::kSequence);
  EXPECT_EQ(Describe(decoder.Flush()), std::string());
  decoder.Feed("\x1b]0;a long title");  // an unfinished string
  EXPECT_TRUE(decoder.pending() == KeyDecoder::Pending::kSequence);
  decoder.Flush();
  EXPECT_EQ(Describe(decoder.Feed("b")), std::string("text:b"));
}

MINISWE_TEST(KeyDecoderBrokenUtf8) {
  KeyDecoder decoder;
  // A stray continuation byte, a lead byte followed by ASCII, an overlong form, a
  // surrogate, and a code point above U+10FFFF are dropped; the rest stays.
  EXPECT_EQ(Describe(decoder.Feed("\x80" "a\xc3(b\xc0\x80" "c\xed\xa0\x80" "d\xf4\x90\x80\x80" "e")),
            std::string("text:a text:( text:b text:c text:d text:e"));
  // C1 controls are no text.
  EXPECT_EQ(Describe(decoder.Feed("\xc2\x9b")), std::string());
}

MINISWE_TEST(KeyDecoderAlone) {
  KeyDecoder decoder;
  std::vector<Key> keys = decoder.Feed("\r");
  ASSERT_TRUE(keys.size() == 1);
  EXPECT_TRUE(keys[0].alone);
  keys = decoder.Feed("\r\r");
  ASSERT_TRUE(keys.size() == 2);
  EXPECT_FALSE(keys[0].alone);
  EXPECT_FALSE(keys[1].alone);
  keys = decoder.Feed("a\r");
  ASSERT_TRUE(keys.size() == 2);
  EXPECT_FALSE(keys[1].alone);
  keys = decoder.Feed("\x1b[A");
  ASSERT_TRUE(keys.size() == 1);
  EXPECT_TRUE(keys[0].alone);
  // Something was pending: the Enter is not alone.
  decoder.Feed("\x1b");
  keys = decoder.Feed("\r");
  ASSERT_TRUE(keys.size() == 1);
  EXPECT_FALSE(keys[0].alone);
  // A dropped sequence in the same read.
  keys = decoder.Feed("\x1b[?25l\r");
  ASSERT_TRUE(keys.size() == 1);
  EXPECT_FALSE(keys[0].alone);
  // The key before the half of a sequence.
  keys = decoder.Feed("\r\x1b[");
  ASSERT_TRUE(keys.size() == 1);
  EXPECT_FALSE(keys[0].alone);
  decoder.Flush();
}

MINISWE_TEST(KeyDecoderPaste) {
  KeyDecoder decoder;
  // Escape sequences inside a paste are text, without their escape: pasted text never
  // acts as keys.
  std::vector<Key> keys = decoder.Feed(
      "\x1b[200~a\r\nb\rc\x1b[31m\tx\x01\x7f\xe4\xb8\x96\xff\x1b[201~");
  EXPECT_EQ(Describe(keys), std::string("paste:a\nb\nc[31m\tx\xe4\xb8\x96"));
  // An end marker that lies inside the paste's own escape sequence start.
  keys = decoder.Feed("\x1b[200~x\x1b[200~y\x1b[201~z");
  EXPECT_EQ(Describe(keys), std::string("paste:x[200~y text:z"));
  // A paste in pieces, also across a long silence, ends only at its marker.
  EXPECT_EQ(Describe(decoder.Feed("\x1b[200~one\n")), std::string());
  EXPECT_TRUE(decoder.pending() == KeyDecoder::Pending::kNone);
  EXPECT_EQ(Describe(decoder.Flush()), std::string());
  EXPECT_EQ(Describe(decoder.Feed("two\x1b[20")), std::string());
  EXPECT_EQ(Describe(decoder.Feed("1")), std::string());
  EXPECT_EQ(Describe(decoder.Feed("~")), std::string("paste:one\ntwo"));
  // Every split of one paste.
  const std::string bytes = "\x1b[200~h\xc3\xa9llo\r\nw\x1b[201~";
  for (size_t cut = 0; cut <= bytes.size(); ++cut) {
    KeyDecoder split;
    std::vector<Key> got = split.Feed(bytes.substr(0, cut));
    const std::vector<Key> rest = split.Feed(bytes.substr(cut));
    got.insert(got.end(), rest.begin(), rest.end());
    EXPECT_EQ(Describe(got), std::string("paste:h\xc3\xa9llo\nw"));
  }
  // Keys after a paste work again; an empty paste gives nothing.
  EXPECT_EQ(Describe(decoder.Feed("\x1b[200~\x1b[201~\r")), std::string("enter"));
  // The marker at the very start of a read of keys, a lone end marker is dropped.
  EXPECT_EQ(Describe(decoder.Feed("\x1b[201~a")), std::string("text:a"));
}

// ---------------------------------------------------------------------------------------
// Editor

Key Text(const std::string& text) {
  Key key;
  key.code = Key::Code::kText;
  key.text = text;
  return key;
}
Key Code(Key::Code code, bool shift = false, bool alt = false) {
  Key key;
  key.code = code;
  key.shift = shift;
  key.alt = alt;
  return key;
}
Key Ctrl(char letter) {
  Key key;
  key.code = Key::Code::kControl;
  key.text = std::string(1, letter);
  return key;
}
Key Paste(const std::string& text) {
  Key key;
  key.code = Key::Code::kPaste;
  key.text = text;
  return key;
}
/// Types |text| (UTF-8 characters, "\n" is Shift+Enter).
void Type(Editor& editor, const std::string& text) {
  for (size_t i = 0; i < text.size();) {
    char32_t code = 0;
    const size_t length = static_cast<size_t>(DecodeUtf8(text, i, &code));
    if (text[i] == '\n') editor.Handle(Code(Key::Code::kEnter, true));
    else editor.Handle(Text(text.substr(i, length)));
    i += length;
  }
}
std::string Joined(const Editor::Rows& rows) {
  std::string out;
  for (const std::string& row : rows.rows) out += (out.empty() ? "" : "|") + row;
  return out;
}

MINISWE_TEST(EditorTypingAndErasing) {
  Editor editor;
  EXPECT_TRUE(editor.empty());
  Type(editor, "h\xc3\xa9llo");
  EXPECT_EQ(editor.text(), std::string("h\xc3\xa9llo"));
  editor.Handle(Code(Key::Code::kLeft));
  editor.Handle(Code(Key::Code::kLeft));
  Type(editor, "X");
  EXPECT_EQ(editor.text(), std::string("h\xc3\xa9lXlo"));
  editor.Handle(Code(Key::Code::kHome));
  editor.Handle(Code(Key::Code::kRight));
  editor.Handle(Code(Key::Code::kRight));
  editor.Handle(Code(Key::Code::kBackspace));  // the whole of the two-byte character
  EXPECT_EQ(editor.text(), std::string("hlXlo"));
  editor.Handle(Code(Key::Code::kDelete));
  EXPECT_EQ(editor.text(), std::string("hXlo"));
  editor.Handle(Code(Key::Code::kEnd));
  editor.Handle(Code(Key::Code::kBackspace));
  editor.Handle(Code(Key::Code::kBackspace));
  EXPECT_EQ(editor.text(), std::string("hX"));
  editor.Clear();
  EXPECT_TRUE(editor.empty());
  // Backspace and Delete at the ends do nothing.
  EXPECT_TRUE(editor.Handle(Code(Key::Code::kBackspace)));
  EXPECT_TRUE(editor.Handle(Code(Key::Code::kDelete)));
  EXPECT_TRUE(editor.empty());
}

MINISWE_TEST(EditorCombiningMarksMoveTogether) {
  Editor editor;
  Type(editor, "e\xcc\x81x");  // e, combining acute accent, x
  editor.Handle(Code(Key::Code::kLeft));
  editor.Handle(Code(Key::Code::kLeft));  // over the accent and its letter
  Type(editor, "-");
  EXPECT_EQ(editor.text(), std::string("-e\xcc\x81x"));
  editor.Handle(Code(Key::Code::kRight));
  editor.Handle(Code(Key::Code::kBackspace));
  EXPECT_EQ(editor.text(), std::string("-x"));
}

MINISWE_TEST(EditorKeysThatAreNotForEditing) {
  Editor editor;
  Type(editor, "a");
  EXPECT_FALSE(editor.Handle(Code(Key::Code::kEnter)));
  EXPECT_FALSE(editor.Handle(Code(Key::Code::kEnter, false, true)));  // Alt+Enter
  EXPECT_FALSE(editor.Handle(Code(Key::Code::kUp, false, true)));     // Alt+Up
  EXPECT_FALSE(editor.Handle(Code(Key::Code::kTab)));
  EXPECT_FALSE(editor.Handle(Code(Key::Code::kEscape)));
  EXPECT_FALSE(editor.Handle(Ctrl('c')));
  EXPECT_FALSE(editor.Handle(Ctrl('z')));
  EXPECT_FALSE(editor.Handle(Code(Key::Code::kKittyReply)));
  EXPECT_FALSE(editor.Handle(Code(Key::Code::kDeviceAttributes)));
  EXPECT_EQ(editor.text(), std::string("a"));
  EXPECT_TRUE(editor.Handle(Code(Key::Code::kEnter, true)));  // Shift+Enter
  EXPECT_TRUE(editor.Handle(Ctrl('j')));
  EXPECT_EQ(editor.text(), std::string("a\n\n"));
  editor.Clear();
  EXPECT_FALSE(editor.Handle(Ctrl('d')));  // an empty box: the program quits
}

MINISWE_TEST(EditorControlLetters) {
  Editor editor;
  Type(editor, "one two\nthree four");
  editor.Handle(Ctrl('a'));
  Type(editor, ">");
  EXPECT_EQ(editor.text(), std::string("one two\n>three four"));
  editor.Handle(Ctrl('e'));
  editor.Handle(Ctrl('w'));
  EXPECT_EQ(editor.text(), std::string("one two\n>three "));
  editor.Handle(Ctrl('w'));
  EXPECT_EQ(editor.text(), std::string("one two\n"));
  Type(editor, "abc");
  editor.Handle(Ctrl('u'));  // to the start of the line
  EXPECT_EQ(editor.text(), std::string("one two\n"));
  editor.Handle(Ctrl('u'));  // at the start: the line end goes
  EXPECT_EQ(editor.text(), std::string("one two"));
  editor.Handle(Ctrl('a'));
  editor.Handle(Ctrl('f'));
  editor.Handle(Ctrl('f'));
  editor.Handle(Ctrl('b'));
  editor.Handle(Ctrl('k'));
  EXPECT_EQ(editor.text(), std::string("o"));
  Type(editor, "ne\ntwo");
  editor.Handle(Ctrl('a'));
  editor.Handle(Code(Key::Code::kLeft));
  editor.Handle(Ctrl('k'));  // at the end of a line: joins the next
  EXPECT_EQ(editor.text(), std::string("onetwo"));
  editor.Handle(Ctrl('a'));
  editor.Handle(Ctrl('d'));
  EXPECT_EQ(editor.text(), std::string("netwo"));
}

MINISWE_TEST(EditorRowsWithWideCharacters) {
  Editor editor;
  editor.SetColumns(4);
  Type(editor, "\xe4\xb8\x96\xe7\x95\x8c" "ab");  // two wide characters, then ab
  Editor::Rows rows = editor.Layout(10);
  EXPECT_EQ(Joined(rows), std::string("\xe4\xb8\x96\xe7\x95\x8c|ab"));
  EXPECT_EQ(rows.cursor_row, 1);
  EXPECT_EQ(rows.cursor_column, 2);
  // A wide character that does not fit moves to the next row.
  editor.Clear();
  editor.SetColumns(5);
  Type(editor, "abcd\xe4\xb8\x96");
  rows = editor.Layout(10);
  EXPECT_EQ(Joined(rows), std::string("abcd|\xe4\xb8\x96"));
  EXPECT_EQ(rows.cursor_row, 1);
  EXPECT_EQ(rows.cursor_column, 2);
  editor.Handle(Code(Key::Code::kLeft));
  rows = editor.Layout(10);
  EXPECT_EQ(rows.cursor_row, 1);  // before the character that moved
  EXPECT_EQ(rows.cursor_column, 0);
}

MINISWE_TEST(EditorCursorAfterTheLastColumn) {
  Editor editor;
  editor.SetColumns(4);
  Type(editor, "abcd");
  Editor::Rows rows = editor.Layout(5);
  EXPECT_EQ(Joined(rows), std::string("abcd"));
  EXPECT_EQ(rows.cursor_row, 0);
  EXPECT_EQ(rows.cursor_column, 4);  // the cursor may stand after the last column
  Type(editor, "e");
  rows = editor.Layout(5);
  EXPECT_EQ(Joined(rows), std::string("abcd|e"));
  EXPECT_EQ(rows.cursor_row, 1);
  EXPECT_EQ(rows.cursor_column, 1);
  editor.Handle(Code(Key::Code::kLeft));
  rows = editor.Layout(5);
  EXPECT_EQ(rows.cursor_row, 1);
  EXPECT_EQ(rows.cursor_column, 0);
  Editor empty;
  EXPECT_EQ(Joined(empty.Layout(3)), std::string());
  EXPECT_EQ(empty.Layout(3).rows.size(), static_cast<size_t>(1));
}

MINISWE_TEST(EditorMovesByRowKeepingTheColumn) {
  Editor editor;
  editor.SetColumns(20);
  Type(editor, "abcd\n\xe4\xb8\x96\xe7\x95\x8cx");
  Editor::Rows rows = editor.Layout(10);
  EXPECT_EQ(rows.cursor_row, 1);
  EXPECT_EQ(rows.cursor_column, 5);
  editor.Handle(Code(Key::Code::kUp));  // the row is shorter: the end of it
  rows = editor.Layout(10);
  EXPECT_EQ(rows.cursor_row, 0);
  EXPECT_EQ(rows.cursor_column, 4);
  editor.Handle(Code(Key::Code::kDown));  // the column wanted was 5: the end again
  rows = editor.Layout(10);
  EXPECT_EQ(rows.cursor_row, 1);
  EXPECT_EQ(rows.cursor_column, 5);
  editor.Handle(Code(Key::Code::kLeft));
  editor.Handle(Code(Key::Code::kLeft));  // before the second wide one, column 2
  editor.Handle(Code(Key::Code::kRight));
  editor.Handle(Code(Key::Code::kLeft));
  editor.Handle(Code(Key::Code::kLeft));  // column 0
  editor.Handle(Code(Key::Code::kRight));  // column 2
  editor.Handle(Code(Key::Code::kUp));
  rows = editor.Layout(10);
  EXPECT_EQ(rows.cursor_column, 2);
  // Into the middle of a wide character: before it.
  editor.SetText("\xe4\xb8\x96\xe4\xb8\x96\xe4\xb8\x96\nab");
  editor.Handle(Code(Key::Code::kLeft));  // before the b: column 1
  editor.Handle(Code(Key::Code::kUp));
  rows = editor.Layout(10);
  EXPECT_EQ(rows.cursor_row, 0);
  EXPECT_EQ(rows.cursor_column, 0);
  // A soft-wrapped row: Up from the second goes to the first.
  editor.SetColumns(4);
  editor.SetText("abcdefgh");
  editor.Handle(Code(Key::Code::kLeft));  // before h, row 1 column 3
  editor.Handle(Code(Key::Code::kUp));
  rows = editor.Layout(10);
  EXPECT_EQ(rows.cursor_row, 0);
  EXPECT_EQ(rows.cursor_column, 3);
}

MINISWE_TEST(EditorHistory) {
  Editor editor;
  editor.AddHistory("one");
  editor.AddHistory("two");
  editor.AddHistory("two");  // not twice in a row
  editor.AddHistory("");
  Type(editor, "draft");
  editor.Handle(Code(Key::Code::kUp));
  EXPECT_EQ(editor.text(), std::string("two"));
  editor.Handle(Code(Key::Code::kUp));
  EXPECT_EQ(editor.text(), std::string("one"));
  editor.Handle(Code(Key::Code::kUp));
  EXPECT_EQ(editor.text(), std::string("one"));
  editor.Handle(Code(Key::Code::kDown));
  EXPECT_EQ(editor.text(), std::string("two"));
  editor.Handle(Code(Key::Code::kDown));  // leaving at the end gives the draft back
  EXPECT_EQ(editor.text(), std::string("draft"));
  editor.Handle(Code(Key::Code::kDown));
  EXPECT_EQ(editor.text(), std::string("draft"));
  // Up goes through the history only in the first row.
  editor.SetText("a\nb");
  editor.Handle(Code(Key::Code::kUp));
  EXPECT_EQ(editor.text(), std::string("a\nb"));
  editor.Handle(Code(Key::Code::kUp));
  EXPECT_EQ(editor.text(), std::string("two"));
  // An edit leaves the history: the edited text is the new draft.
  Type(editor, "!");
  EXPECT_EQ(editor.text(), std::string("two!"));
  editor.Handle(Code(Key::Code::kUp));
  EXPECT_EQ(editor.text(), std::string("two"));
  editor.Handle(Code(Key::Code::kDown));
  EXPECT_EQ(editor.text(), std::string("two!"));
  // The last 100.
  Editor many;
  for (int i = 0; i < 150; ++i) many.AddHistory("h" + std::to_string(i));
  for (int i = 0; i < 200; ++i) many.Handle(Code(Key::Code::kUp));
  EXPECT_EQ(many.text(), std::string("h50"));
  // Without any, Up does nothing.
  Editor none;
  none.Handle(Code(Key::Code::kUp));
  EXPECT_TRUE(none.empty());
}

MINISWE_TEST(EditorPastes) {
  Editor editor;
  editor.SetColumns(40);
  editor.Handle(Paste("a\nb"));  // short: the text itself
  EXPECT_EQ(editor.text(), std::string("a\nb"));
  EXPECT_EQ(Joined(editor.Layout(5)), std::string("a|b"));
  editor.Clear();
  editor.SetColumns(80);

  std::string big;
  for (int i = 0; i < 10; ++i) big += "l\n";
  big += "l";  // eleven lines
  editor.Handle(Paste(big));
  EXPECT_EQ(Joined(editor.Layout(5)), std::string("[paste #1 +11 lines]"));
  EXPECT_EQ(editor.text(), big);  // sent in full
  Type(editor, "x");
  editor.Handle(Paste(std::string(1001, 'q')));
  EXPECT_EQ(Joined(editor.Layout(5)), std::string("[paste #1 +11 lines]x[paste #2 1001 chars]"));
  EXPECT_EQ(editor.text(), big + "x" + std::string(1001, 'q'));
  // One unit for the cursor.
  editor.Handle(Code(Key::Code::kLeft));
  editor.Handle(Code(Key::Code::kLeft));
  editor.Handle(Code(Key::Code::kLeft));
  EXPECT_EQ(editor.Layout(5).cursor_column, 0);
  editor.Handle(Code(Key::Code::kRight));
  editor.Handle(Code(Key::Code::kBackspace));  // the whole of paste 1
  EXPECT_EQ(editor.text(), std::string(1, 'x') + std::string(1001, 'q'));
  // Numbers go on until the box is cleared, also after a send.
  editor.Handle(Paste(big));
  EXPECT_EQ(Joined(editor.Layout(5)), std::string("[paste #3 +11 lines]x[paste #2 1001 chars]"));
  editor.Clear();
  editor.Handle(Paste(big));
  EXPECT_EQ(Joined(editor.Layout(5)), std::string("[paste #1 +11 lines]"));
  // Ten lines and a thousand characters are still text.
  editor.Clear();
  editor.Handle(Paste(std::string(1000, 'z')));
  EXPECT_EQ(editor.text(), std::string(1000, 'z'));
  editor.SetColumns(1200);
  EXPECT_EQ(Joined(editor.Layout(5)).size(), static_cast<size_t>(1000));
  editor.SetColumns(80);
  // Tabs stay tabs in the text and show as four spaces; other controls go.
  editor.Clear();
  editor.Handle(Paste("a\tb\x01\r\nc"));
  EXPECT_EQ(editor.text(), std::string("a\tb\nc"));
  EXPECT_EQ(Joined(editor.Layout(5)), std::string("a    b|c"));
  // A mark wider than the row is split rather than lost.
  editor.Clear();
  editor.SetColumns(6);
  editor.Handle(Paste(big));
  EXPECT_EQ(Joined(editor.Layout(9)), std::string("[paste| #1 +1|1 line|s]"));
}

MINISWE_TEST(EditorSetTextAndHeight) {
  Editor editor;
  editor.SetText("a\r\nb\x01\tc\xff");
  EXPECT_EQ(editor.text(), std::string("a\nb\tc"));
  Type(editor, "!");
  EXPECT_EQ(editor.text(), std::string("a\nb\tc!"));  // the cursor is at the end

  Editor tall;
  tall.SetColumns(10);
  std::string lines;
  for (int i = 0; i < 10; ++i) lines += (i ? "\n" : "") + std::to_string(i);
  tall.SetText(lines);
  Editor::Rows rows = tall.Layout(3);
  EXPECT_EQ(Joined(rows), std::string("7|8|9"));
  EXPECT_EQ(rows.cursor_row, 2);
  tall.Handle(Code(Key::Code::kUp));
  rows = tall.Layout(3);
  EXPECT_EQ(Joined(rows), std::string("7|8|9"));  // the window stays
  EXPECT_EQ(rows.cursor_row, 1);
  tall.Handle(Code(Key::Code::kUp));
  tall.Handle(Code(Key::Code::kUp));
  rows = tall.Layout(3);
  EXPECT_EQ(Joined(rows), std::string("6|7|8"));  // it follows the cursor
  EXPECT_EQ(rows.cursor_row, 0);
  for (int i = 0; i < 20; ++i) tall.Handle(Code(Key::Code::kUp));
  rows = tall.Layout(3);
  EXPECT_EQ(Joined(rows), std::string("0|1|2"));
  EXPECT_EQ(rows.cursor_row, 0);
  EXPECT_EQ(tall.Layout(1).rows.size(), static_cast<size_t>(1));
}

// ---------------------------------------------------------------------------------------
// Menu

/// The entries of the command table, in its order.
std::vector<Menu::Entry> CommandEntries() {
  std::vector<Menu::Entry> entries;
  for (const char* name :
       {"resume", "session", "thinking", "new", "compact", "y", "c", "h", "quit"}) {
    entries.push_back({name, name, std::string("About ") + name, ""});
  }
  return entries;
}

std::string SelectedValue(const Menu& menu) {
  const Menu::Entry* entry = menu.selected();
  return entry ? entry->value : std::string("<none>");
}

MINISWE_TEST(Menu_ExactNameWins) {
  Menu menu;
  menu.Open(CommandEntries(), "h");
  ASSERT_TRUE(menu.open());
  EXPECT_EQ(SelectedValue(menu), std::string("h"));
  menu.Move(1);
  EXPECT_EQ(SelectedValue(menu), std::string("thinking"));
  menu.Open(CommandEntries(), "c");
  EXPECT_EQ(SelectedValue(menu), std::string("c"));
  menu.Move(1);
  EXPECT_EQ(SelectedValue(menu), std::string("compact"));
  // The filter is narrowed in place and the selection goes back to the first.
  menu.SetFilter("th");
  EXPECT_EQ(SelectedValue(menu), std::string("thinking"));
  menu.SetFilter("RES");
  EXPECT_EQ(SelectedValue(menu), std::string("resume"));
}

MINISWE_TEST(Menu_EqualRanksKeepTheOrder) {
  Menu menu;
  menu.Open(CommandEntries(), "");
  std::string seen;
  for (int i = 0; i < 9; ++i) {
    seen += SelectedValue(menu) + " ";
    menu.Move(1);
  }
  EXPECT_EQ(seen, std::string("resume session thinking new compact y c h quit "));
  // Three entries that match a filter equally stay in their order.
  std::vector<Menu::Entry> same = {{"b2", "xa", "", ""}, {"b1", "ya", "", ""},
                                   {"b3", "za", "", ""}};
  menu.Open(same, "a");
  EXPECT_EQ(SelectedValue(menu), std::string("b2"));
  menu.Move(1);
  EXPECT_EQ(SelectedValue(menu), std::string("b1"));
  menu.Move(1);
  EXPECT_EQ(SelectedValue(menu), std::string("b3"));
}

MINISWE_TEST(Menu_WrapsAround) {
  Menu menu;
  menu.Open(CommandEntries(), "");
  menu.Move(-1);
  EXPECT_EQ(SelectedValue(menu), std::string("quit"));
  menu.Move(1);
  EXPECT_EQ(SelectedValue(menu), std::string("resume"));
  menu.Move(1);
  menu.Move(-1);
  EXPECT_EQ(SelectedValue(menu), std::string("resume"));
}

MINISWE_TEST(Menu_ShowsFiveAndTheCount) {
  Menu menu;
  const Style plain(false);
  menu.Open(CommandEntries(), "");
  std::vector<std::string> rows = menu.Rows(plain);
  ASSERT_TRUE(rows.size() == 6);
  EXPECT_TRUE(rows[0].find("\xe2\x86\x92 resume") != std::string::npos);
  EXPECT_TRUE(rows[1].find("session") != std::string::npos);
  EXPECT_TRUE(rows[1].find("\xe2\x86\x92") == std::string::npos);
  EXPECT_TRUE(rows[5].find("(1/9)") != std::string::npos);
  for (int i = 0; i < 6; ++i) menu.Move(1);
  EXPECT_EQ(SelectedValue(menu), std::string("c"));
  rows = menu.Rows(plain);
  ASSERT_TRUE(rows.size() == 6);
  int arrows = 0;
  for (size_t i = 0; i < 5; ++i) {
    if (rows[i].find("\xe2\x86\x92") != std::string::npos) {
      ++arrows;
      EXPECT_TRUE(rows[i].find("About c") != std::string::npos);
    }
  }
  EXPECT_EQ(arrows, 1);
  EXPECT_TRUE(rows[5].find("(7/9)") != std::string::npos);
  // At the end the window stops at the last entry.
  for (int i = 0; i < 7; ++i) menu.Move(-1);
  EXPECT_EQ(SelectedValue(menu), std::string("quit"));
  rows = menu.Rows(plain);
  EXPECT_TRUE(rows[4].find("quit") != std::string::npos);
  EXPECT_TRUE(rows[5].find("(9/9)") != std::string::npos);
  // Five entries or fewer have no count.
  menu.SetFilter("re");
  EXPECT_TRUE(menu.Rows(plain).size() <= 5);
  menu.Open({{"a", "a", "", ""}, {"b", "b", "", ""}, {"c", "c", "", ""}, {"d", "d", "", ""},
             {"e", "e", "", ""}},
            "");
  EXPECT_EQ(menu.Rows(plain).size(), size_t{5});
}

// A small window gives the menu fewer rows; the selected entry and the count stay.
MINISWE_TEST(Menu_FitsTheRoomItIsGiven) {
  Menu menu;
  const Style plain(false);
  menu.Open(CommandEntries(), "");
  EXPECT_EQ(menu.Rows(plain, 6).size(), size_t{6});
  std::vector<std::string> rows = menu.Rows(plain, 3);
  ASSERT_TRUE(rows.size() == 3);
  EXPECT_TRUE(rows[0].find("\xe2\x86\x92 resume") != std::string::npos);
  EXPECT_TRUE(rows[2].find("(1/9)") != std::string::npos);
  for (int i = 0; i < 4; ++i) menu.Move(1);
  rows = menu.Rows(plain, 3);
  ASSERT_TRUE(rows.size() == 3);
  EXPECT_TRUE(rows[0].find("\xe2\x86\x92") != std::string::npos ||
              rows[1].find("\xe2\x86\x92") != std::string::npos);
  EXPECT_TRUE(rows[2].find("(5/9)") != std::string::npos);
  // Five entries that all fit get no count, and fewer rows than that cut them.
  menu.Open({{"a", "a", "", ""}, {"b", "b", "", ""}, {"c", "c", "", ""}}, "");
  EXPECT_EQ(menu.Rows(plain, 3).size(), size_t{3});
  rows = menu.Rows(plain, 2);
  ASSERT_TRUE(rows.size() == 2);
  EXPECT_TRUE(rows[1].find("(1/3)") != std::string::npos);
}

MINISWE_TEST(Menu_NoMatchIsClosed) {
  Menu menu;
  menu.Open(CommandEntries(), "zzz");
  EXPECT_FALSE(menu.open());
  EXPECT_TRUE(menu.selected() == nullptr);
  EXPECT_TRUE(menu.Rows(Style(false)).empty());
  menu.Move(1);  // nothing to move
  menu.SetFilter("h");
  EXPECT_TRUE(menu.open());
  menu.Close();
  EXPECT_FALSE(menu.open());
  EXPECT_TRUE(menu.selected() == nullptr);
  menu.Open({}, "");
  EXPECT_FALSE(menu.open());
}

MINISWE_TEST(Menu_WideLabelsAlign) {
  Menu menu;
  menu.Open({{"a", "ab", "first", ""},
             {"b", "\xe4\xb8\x96\xe7\x95\x8c\xe4\xb8\x96", "second", ""},
             {"c", "x", "third", ""}},
            "");
  const std::vector<std::string> rows = menu.Rows(Style(false));
  ASSERT_TRUE(rows.size() == 3);
  std::vector<int> columns;
  for (const std::string& row : rows) {
    const size_t at = std::min({row.find("first"), row.find("second"), row.find("third")});
    columns.push_back(ColumnsOf(std::string_view(row).substr(0, at)));
  }
  EXPECT_EQ(columns[0], columns[1]);
  EXPECT_EQ(columns[1], columns[2]);
  EXPECT_EQ(columns[0], 4 + 6 + 2);  // the margin, the widest label, the gap
  // A long label is cut, and the description still starts in one column.
  menu.Open({{"a", std::string(50, 'x'), "first", ""}, {"b", "y", "second", ""}}, "");
  const std::vector<std::string> cut = menu.Rows(Style(false));
  ASSERT_TRUE(cut.size() == 2);
  const int first = ColumnsOf(std::string_view(cut[0]).substr(0, cut[0].find("first")));
  const int second = ColumnsOf(std::string_view(cut[1]).substr(0, cut[1].find("second")));
  EXPECT_EQ(first, second);
  EXPECT_EQ(first, 4 + 32);
  // Without a description there is nothing to line up, and the label stays whole.
  menu.Open({{"a", std::string(50, 'x'), "", ""}}, "");
  EXPECT_EQ(menu.Rows(Style(false))[0], "  \xe2\x86\x92 " + std::string(50, 'x'));
}

MINISWE_TEST(Menu_SearchesAlso) {
  Menu menu;
  menu.Open({{"3f2a91c0", "12-13 18:40  fix the parser", "", "3f2a91c0"},
             {"77be0000", "12-12 09:15  add a test", "", "77be0000"}},
            "77b");
  ASSERT_TRUE(menu.open());
  EXPECT_EQ(SelectedValue(menu), std::string("77be0000"));
  // The id is not shown, the label is.
  EXPECT_TRUE(menu.Rows(Style(false))[0].find("77b") == std::string::npos);
  // Several words must all match, in any of the two texts.
  menu.SetFilter("parser 3f2");
  EXPECT_EQ(SelectedValue(menu), std::string("3f2a91c0"));
  menu.SetFilter("parser 77b");
  EXPECT_FALSE(menu.open());
}

MINISWE_TEST(Fuzzy_PrefersTheContiguousMatch) {
  const std::optional<double> opus = FuzzyScore("opus", "openrouter/anthropic/claude-opus");
  ASSERT_TRUE(opus.has_value());
  EXPECT_TRUE(*opus < -28.0 && *opus > -28.4);  // the run at the end, not o-p-u-s scattered
  EXPECT_TRUE(!FuzzyScore("opusx", "openrouter/anthropic/claude-opus").has_value());
  EXPECT_TRUE(!FuzzyScore("sp", "ps").has_value());  // in this order
  EXPECT_TRUE(!FuzzyScore("abc", "ab").has_value());
  EXPECT_EQ(FuzzyScore("", "anything"), std::optional<double>(0.0));
  // Case does not matter; the whole text beats a start; a start beats the middle.
  const std::optional<double> exact = FuzzyScore("Hello", "hello");
  const std::optional<double> start = FuzzyScore("hel", "hello");
  const std::optional<double> middle = FuzzyScore("ell", "hello");
  ASSERT_TRUE(exact && start && middle);
  EXPECT_TRUE(*exact < *start);
  EXPECT_TRUE(*start < *middle);
  // A word start beats the same letters inside a word.
  EXPECT_TRUE(*FuzzyScore("c", "x-c") < *FuzzyScore("c", "xxc"));
}

MINISWE_TEST(EditorCursorAtEndAndPasteMark) {
  Editor editor;
  EXPECT_TRUE(editor.cursor_at_end());
  EXPECT_FALSE(editor.has_paste());
  Type(editor, "ab");
  EXPECT_TRUE(editor.cursor_at_end());
  editor.Handle(Code(Key::Code::kLeft));
  EXPECT_FALSE(editor.cursor_at_end());
  editor.Handle(Code(Key::Code::kEnd));
  EXPECT_TRUE(editor.cursor_at_end());
  editor.Handle(Paste(std::string(1200, 'x')));
  EXPECT_TRUE(editor.has_paste());
  editor.Clear();
  EXPECT_FALSE(editor.has_paste());
  editor.Handle(Paste("short"));  // short pastes are plain text
  EXPECT_FALSE(editor.has_paste());
  editor.SetText("abc");
  EXPECT_TRUE(editor.cursor_at_end());
}

// ---------------------------------------------------------------------------------------
// A model of a terminal

using miniswe::testing::BlankRow;
using miniswe::testing::Cell;
using miniswe::testing::IsBlank;
using miniswe::testing::Model;
using miniswe::testing::Row;
using miniswe::testing::TextOf;

MINISWE_TEST(ModelWrapsPendsAndScrolls) {
  Model model(4, 3, true);
  model.Feed("abcd");
  EXPECT_EQ(model.column(), 4);  // the wrap is pending
  EXPECT_EQ(model.row(), 0);
  model.Feed("e");
  EXPECT_EQ(model.row(), 1);
  EXPECT_EQ(model.column(), 1);
  EXPECT_TRUE(model.All()[0].soft);
  model.Feed("\r\n\xe4\xb8\x96\xe7\x95\x8c" "x");  // 世界 fills the row, x wraps
  EXPECT_EQ(model.row(), 2);
  model.Feed("\r\n");  // scrolls
  EXPECT_EQ(model.All().size(), static_cast<size_t>(5));
  EXPECT_EQ(TextOf(model.All()[0]), std::string("abcd"));
  // A wide character that does not fit moves down, leaving the column empty.
  model.Feed("abc\xe4\xb8\x96");
  EXPECT_EQ(model.row(), 2);
  EXPECT_EQ(model.column(), 2);
  // Automatic wrapping off: the last column is overwritten.
  Model plain(3, 2, true);
  plain.Feed("\x1b[?7labcde");
  EXPECT_EQ(TextOf(plain.All()[0]), std::string("abe"));
  EXPECT_EQ(plain.row(), 0);
  plain.Feed("\x1b[?7h\r\x1b[J\x1b[31mx\x1b[0my");
  EXPECT_EQ(TextOf(plain.All()[0]), std::string("xy"));
  EXPECT_EQ(plain.All()[0].cells[0].color, std::string("\x1b[31m"));
  EXPECT_EQ(plain.All()[0].cells[1].color, std::string());
  EXPECT_TRUE(plain.errors().empty());
}

MINISWE_TEST(ModelRewrapsAndCuts) {
  Model model(4, 4, true);
  model.Feed("abcdefg\r\nxy");
  model.Resize(8, 4);  // the wrapped rows join, the line end stays
  std::vector<Row> all = model.All();
  EXPECT_EQ(TextOf(all[0]), std::string("abcdefg"));
  EXPECT_EQ(TextOf(all[1]), std::string("xy"));
  EXPECT_EQ(model.row(), 1);
  EXPECT_EQ(model.column(), 2);
  model.Resize(3, 2);  // 3 rows of text and the cursor on the last: one goes to the scrollback
  all = model.All();
  EXPECT_EQ(TextOf(all[0]), std::string("abc"));
  EXPECT_EQ(TextOf(all[1]), std::string("def"));
  EXPECT_EQ(TextOf(all[2]), std::string("g"));
  EXPECT_EQ(TextOf(all[3]), std::string("xy"));
  EXPECT_EQ(model.row(), 1);
  EXPECT_EQ(model.absolute_row(), 3);

  Model cut(5, 3, false);
  cut.Feed("abcde\r\nfg");
  cut.Resize(3, 3);
  EXPECT_EQ(TextOf(cut.All()[0]), std::string("abc"));
  EXPECT_EQ(cut.column(), 2);
  cut.Resize(3, 1);  // the empty rows go first, then the top
  EXPECT_EQ(cut.rows(), 1);
  EXPECT_EQ(TextOf(cut.All().back()), std::string("fg"));
  EXPECT_EQ(cut.row(), 0);
}

// ---------------------------------------------------------------------------------------
// The live screen against the model

/// The shown text: no colors; tabs as four spaces, or up to a tab stop in the conversation.
std::string Plain(std::string_view text, bool tab_stops = false) {
  std::string out;
  for (size_t i = 0; i < text.size();) {
    if (const size_t color = ColorSequenceLength(text, i)) {
      i += color;
    } else if (text[i] == '\t') {
      const int column = ColumnsOf(std::string_view(out).substr(out.rfind('\n') + 1));
      out.append(static_cast<size_t>(tab_stops ? 8 - column % 8 : 4), ' ');
      ++i;
    } else {
      out += text[i++];
    }
  }
  return out;
}

/// The start of |text| that fits |columns|, found without CutToColumns().
std::string Fit(const std::string& text, int columns) {
  std::string out;
  int used = 0;
  for (size_t i = 0; i < text.size();) {
    char32_t code = 0;
    const size_t length = static_cast<size_t>(std::max(DecodeUtf8(text, i, &code), 1));
    const int width = ColumnsOf(code);
    if (used + width > columns) break;
    used += width;
    out.append(text, i, length);
    i += length;
  }
  return out;
}

std::vector<std::string> SplitLines(const std::string& text, std::string* partial) {
  std::vector<std::string> lines;
  size_t start = 0;
  for (size_t at; (at = text.find('\n', start)) != std::string::npos; start = at + 1)
    lines.push_back(text.substr(start, at - start));
  *partial = text.substr(start);
  return lines;
}

/// A live screen, a terminal model, and what the text should look like.
class Harness {
 public:
  Harness(int columns, int rows, bool rewrap = true)
      : screen_(columns, rows), model_(columns, rows, rewrap), columns_(columns), rows_(rows) {
    // Something was there before: it must stay.
    model_.Feed("$ make\r\nbuilt it\r\n");
    shell_ = {"$ make", "built it"};
  }

  void Append(const std::string& text) {
    appended_ += text;
    screen_.Append(text);
  }
  /// Appends in pieces cut at |cuts| (byte offsets), to split sequences and characters.
  void AppendSplit(const std::string& text, std::vector<size_t> cuts) {
    std::sort(cuts.begin(), cuts.end());
    size_t from = 0;
    for (size_t cut : cuts) {
      if (cut <= from || cut >= text.size()) continue;
      Append(text.substr(from, cut - from));
      from = cut;
    }
    Append(text.substr(from));
  }
  std::string Draw(const LiveScreen::Block& block) {
    const std::string out = screen_.Draw(block);
    model_.Feed(out);
    block_ = block;
    drawn_ = true;
    output_ = out;
    return out;
  }
  void Resize(int columns, int rows) {
    screen_.Resize(columns, rows);
    model_.Resize(columns, rows);
    columns_ = columns;
    rows_ = rows;
  }
  /// Whether the next draw can still find the top of the block after a resize: the live
  /// screen is asked, on copies, how far up it will go. If that is above the top of the
  /// window, those rows are in the scrollback and nothing can put them right. If the
  /// start of the unfinished line is on the window all the same, the live screen counted
  /// wrong, and |problem| says so.
  bool Feasible(int columns, int rows, std::string* problem) const {
    if (!drawn_) return true;
    Model model = model_;
    LiveScreen screen = screen_;
    model.Resize(columns, rows);
    screen.Resize(columns, rows);
    const std::string out = screen.Draw(block_);
    const std::string prefix = "\x1b[?2026h\x1b[";
    int up = 0;
    if (out.compare(0, prefix.size(), prefix) == 0) up = std::atoi(out.c_str() + prefix.size());
    if (up <= model.row()) return true;
    if (model.MarkOnScreen())
      *problem = "goes up " + std::to_string(up) + " rows from row " + std::to_string(model.row()) +
                 " although the unfinished line starts on the screen";
    return false;
  }
  std::string Leave() {
    const std::string out = screen_.Leave();
    model_.Feed(out);
    drawn_ = false;
    return out;
  }

  Model& model() { return model_; }
  LiveScreen& screen() { return screen_; }
  const std::string& output() const { return output_; }
  int columns() const { return columns_; }
  int rows() const { return rows_; }

  /// Checks the screen after Draw(): every finished line once and in order above the
  /// block, the block whole below them with nothing after it, the cursor in its place.
  /// If |strict| is false only the block and the cursor are checked. Returns "" if fine.
  std::string Check(bool strict) {
    std::vector<std::string> expected_lines = shell_;
    std::string partial;
    for (const std::string& line : SplitLines(Plain(appended_, true), &partial)) expected_lines.push_back(line);
    std::string why;
    auto fail = [&](const std::string& message) {
      if (why.empty()) why = message;
    };
    for (const std::string& error : model_.errors()) fail("model: " + error);
    if (!model_.color().empty()) fail("a color is still on");
    if (!model_.autowrap()) fail("automatic wrapping is off");

    const long cursor = model_.absolute_row();
    const long top = cursor - block_.cursor_row;
    const int count = static_cast<int>(block_.rows.size());
    if (top < 0) fail("the block starts above everything");
    if (!why.empty()) return why;
    for (int i = 0; i < count; ++i) {
      const size_t at = static_cast<size_t>(top + i);
      const std::string want = Fit(Plain(block_.rows[static_cast<size_t>(i)]), columns_);
      if (at >= model_.TotalRows() || TextOf(model_.RowAt(at)) != want)
        fail("block row " + std::to_string(i) + " is '" +
             (at < model_.TotalRows() ? TextOf(model_.RowAt(at)) : "-") + "', wanted '" + want + "'");
    }
    for (size_t at = static_cast<size_t>(top + count); at < model_.TotalRows(); ++at) {
      if (!IsBlank(model_.RowAt(at))) fail("text below the block: '" + TextOf(model_.RowAt(at)) + "'");
    }
    const int want_column = std::min(block_.cursor_column, columns_ - 1);
    if (model_.column() != want_column) fail("cursor column " + std::to_string(model_.column()));
    if (!why.empty() || !strict) return why;

    std::vector<std::string> lines;
    std::vector<long> first_rows;
    bool joined = false;
    for (long at = 0; at < top; ++at) {
      const Row& row = model_.RowAt(static_cast<size_t>(at));
      if (joined) {
        lines.back() += TextOf(row);
      } else {
        lines.push_back(TextOf(row));
        first_rows.push_back(at);
      }
      joined = row.soft;
    }
    if (joined) fail("the row above the block is wrapped into it");
    std::vector<std::string> want_lines = expected_lines;
    if (!partial.empty()) want_lines.push_back(partial);
    // A line that gave up rows before it was finished is in pieces, one after the other.
    size_t at = 0;
    size_t partial_start = lines.size();
    for (size_t i = 0; i < want_lines.size(); ++i) {
      if (i + 1 == want_lines.size()) partial_start = at;
      std::string got = at < lines.size() ? lines[at++] : "-";
      while (got != want_lines[i] && !got.empty() && want_lines[i].starts_with(got) &&
             at < lines.size()) {
        got += lines[at++];
      }
      if (got == want_lines[i]) continue;
      fail("line " + std::to_string(i) + " is '" + got + "', wanted '" + want_lines[i] + "'");
      break;
    }
    if (at < lines.size()) fail("a line too many: '" + lines[at] + "'");
    // Remember where the unfinished line starts (or the block, if there is none): a
    // resize that pushes it into the scrollback cannot be put right afterwards.
    model_.SetMark(partial.empty() || partial_start >= lines.size() ? top : first_rows[partial_start], 0);
    return why;
  }

 private:
  LiveScreen screen_;
  Model model_;
  int columns_;
  int rows_;
  std::string appended_;
  std::vector<std::string> shell_;
  LiveScreen::Block block_;
  bool drawn_ = false;
  std::string output_;
};

LiveScreen::Block OneRow(const std::string& text, int cursor_column = 0) {
  LiveScreen::Block block;
  block.rows = {text};
  block.cursor_column = cursor_column;
  return block;
}

MINISWE_TEST(LiveScreenFirstDrawBytes) {
  LiveScreen screen(20, 5);
  LiveScreen::Block block;
  block.rows = {"> hi", "status"};
  block.cursor_row = 0;
  block.cursor_column = 4;
  // Clear from the start of the block, wrapping off for the rows, the cursor back up.
  EXPECT_EQ(screen.Draw(block),
            std::string("\x1b[?2026h\r\x1b[J\x1b[?7h\x1b[?7l> hi\r\nstatus\x1b[1A\x1b[5G"
                        "\x1b[?7h\x1b[?2026l"));
  EXPECT_EQ(screen.Draw(block), std::string());  // nothing changed
  block.cursor_column = 3;
  EXPECT_NE(screen.Draw(block), std::string());  // the cursor moved
  screen.Append("hello\nunfin");
  const std::string out = screen.Draw(block);
  // From the first row of the old block (the cursor is on it): finished text with
  // wrapping on, then the unfinished line and the block with wrapping off.
  EXPECT_EQ(out,
            std::string("\x1b[?2026h\r\x1b[J\x1b[?7hhello\r\n\x1b[?7lunfin\r\n> hi\r\nstatus"
                        "\x1b[1A\x1b[4G\x1b[?7h\x1b[?2026l"));
  EXPECT_EQ(screen.Draw(block), std::string());
}

MINISWE_TEST(LiveScreenTextAboveTheBlock) {
  Harness h(20, 8);
  h.Draw(OneRow("> ", 2));
  EXPECT_EQ(h.Check(true), std::string());
  h.Append("first\n\nsecond line\nthird");
  h.Draw(OneRow("> typing", 8));
  EXPECT_EQ(h.Check(true), std::string());
  h.Append(" part\n");
  h.Draw(OneRow("> typing", 8));
  EXPECT_EQ(h.Check(true), std::string());
  // Drawn again with nothing new: no output, nothing changes.
  EXPECT_EQ(h.Draw(OneRow("> typing", 8)), std::string());
  // Text arriving in many small pieces, then one long burst.
  for (char c : std::string("abcdefghijklmnopqrstuvwxyz0123456789")) {
    h.Append(std::string(1, c));
    h.Draw(OneRow("> typing", 3));
    EXPECT_EQ(h.Check(true), std::string());
  }
  std::string burst;
  for (int i = 0; i < 40; ++i) burst += "line " + std::to_string(i) + "\n";
  h.Append(burst);
  h.Draw(OneRow("> typing", 3));
  EXPECT_EQ(h.Check(true), std::string());
}

MINISWE_TEST(LiveScreenEmptyLinesTabsAndControls) {
  Harness h(12, 7);
  h.Draw(OneRow("> "));
  // Empty finished lines and a tab (to the next multiple of eight).
  h.Append("a\n\n\nb\tc\n");
  h.Draw(OneRow("> ", 2));
  EXPECT_EQ(h.Check(true), std::string());
  // What must not reach the terminal: controls, escape sequences that are no colors.
  h.Append("x\x01\x7f\ry\x1b[2Jz\x1b]0;t\x07\n");
  h.Draw(OneRow("> \tx\x01y\x1b[2Jz", 0));
  EXPECT_TRUE(h.model().errors().empty());
  std::vector<std::string> texts;
  for (const Row& row : h.model().All()) texts.push_back(TextOf(row));
  EXPECT_TRUE(std::find(texts.begin(), texts.end(), "xyz]0;t") != texts.end());
  EXPECT_TRUE(std::find(texts.begin(), texts.end(), ">     xyz") != texts.end());
  EXPECT_TRUE(std::find(texts.begin(), texts.end(), "b       c") != texts.end());
}

MINISWE_TEST(LiveScreenSplitSequencesAndCharacters) {
  Harness h(10, 6);
  h.Draw(OneRow("> "));
  const std::string text = "r\xc3\xa9sum\xc3\xa9 \x1b[1;31mred\x1b[0m \xe4\xb8\x96\xe7\x95\x8c ok\n";
  for (size_t cut = 1; cut < text.size(); ++cut) {
    h.AppendSplit(text, {cut});
    h.Draw(OneRow("> "));
    EXPECT_EQ(h.Check(true), std::string());
  }
}

MINISWE_TEST(LiveScreenColorsCarryAcrossLines) {
  Harness h(10, 6);
  h.Append("\x1b[31mred\nstill red\x1b[0m\nplain\x1b[32m");
  LiveScreen::Block block = OneRow("\x1b[1mbold\x1b[0m ok");
  h.Draw(block);
  EXPECT_EQ(h.Check(true), std::string());
  std::vector<Row> all = h.model().All();
  // The model remembers the color each character was written with.
  const auto color_of = [&](const std::string& text) {
    for (const Row& row : all) {
      if (TextOf(row) == text) return row.cells[0].color;
    }
    return std::string("missing");
  };
  EXPECT_EQ(color_of("red"), std::string("\x1b[31m"));
  EXPECT_EQ(color_of("still red"), std::string("\x1b[31m"));
  EXPECT_EQ(color_of("plain"), std::string());
  EXPECT_EQ(color_of("bold ok"), std::string("\x1b[1m"));
  // The unfinished line has an open color: it is closed, and on the next draw it is
  // restored for what arrives.
  h.Append("\nfresh\nnext");
  h.Draw(block);
  EXPECT_EQ(h.Check(true), std::string());
  all = h.model().All();
  EXPECT_EQ(color_of("plain"), std::string());
  EXPECT_EQ(color_of("fresh"), std::string("\x1b[32m"));
  EXPECT_EQ(color_of("next"), std::string("\x1b[32m"));
}

MINISWE_TEST(LiveScreenWideCharactersAtTheMargin) {
  Harness h(5, 8);
  h.Draw(OneRow("> "));
  h.Append("abcd\xe4\xb8\x96\xe4\xb8\x96\xe4\xb8\x96\n");  // a wide one does not fit at column 4
  h.Draw(OneRow("abcd\xe4\xb8\x96", 0));                    // cut to "abcd"
  EXPECT_EQ(h.Check(true), std::string());
  h.Append("abcd\xe4\xb8\x96");  // unfinished, ending at the margin
  h.Draw(OneRow("\xe4\xb8\x96\xe4\xb8\x96\xe4\xb8\x96", 4));
  EXPECT_EQ(h.Check(true), std::string());
  h.Resize(4, 8);
  h.Draw(OneRow("\xe4\xb8\x96\xe4\xb8\x96\xe4\xb8\x96", 4));
  EXPECT_EQ(h.Check(true), std::string());
  h.Resize(3, 8);
  h.Draw(OneRow("\xe4\xb8\x96\xe4\xb8\x96\xe4\xb8\x96", 2));
  EXPECT_EQ(h.Check(true), std::string());
}

MINISWE_TEST(LiveScreenBlockRowsAreCutAndColored) {
  Harness h(8, 6);
  LiveScreen::Block block;
  block.rows = {"\x1b[31mabcdefghijkl\x1b[0m", "short", "\t\t\tx"};
  block.cursor_row = 1;
  block.cursor_column = 99;  // beyond the row: kept inside the screen
  h.Draw(block);
  EXPECT_EQ(h.Check(true), std::string());
  EXPECT_EQ(h.model().column(), 7);
  // The first row is red, and what follows is not.
  std::vector<Row> all = h.model().All();
  bool ok = false;
  for (const Row& row : all) {
    if (TextOf(row) == "abcdefgh") ok = row.cells[7].color == "\x1b[31m";
  }
  EXPECT_TRUE(ok);
}

MINISWE_TEST(LiveScreenLongUnfinishedLine) {
  Harness h(10, 8);  // an unfinished line gives up its upper rows beyond half the screen
  h.Draw(OneRow("> ", 2));
  std::string text;
  for (int i = 0; i < 100; ++i) text += static_cast<char>('a' + i % 26);
  h.Append(text);
  h.Draw(OneRow("> ", 2));
  EXPECT_EQ(h.Check(true), std::string());
  // Rows were handed to the terminal: the block is no more than half the screen plus
  // what the block itself needs.
  const std::vector<Row> all = h.model().All();
  EXPECT_TRUE(all.size() >= 12);
  for (int i = 0; i < 30; ++i) {
    h.Append("0123456789");
    h.Draw(OneRow("> ", 2));
    EXPECT_EQ(h.Check(true), std::string());
  }
  h.Append("\nafter\n");
  h.Draw(OneRow("> ", 2));
  EXPECT_EQ(h.Check(true), std::string());
}

MINISWE_TEST(LiveScreenFinishedLineIsOnePiece) {
  Harness h(10, 12);
  h.Append("thirty columns take three rows");
  h.Draw(OneRow("> ", 2));  // three rows of the block
  h.Append("!\n");
  h.Draw(OneRow("> ", 2));  // one line that the terminal wrapped: it can be copied whole
  EXPECT_EQ(h.Check(true), std::string());
  const std::vector<Row> all = h.model().All();
  EXPECT_TRUE(all[2].soft && all[3].soft && all[4].soft && !all[5].soft);
}

// The terminal gives a character another width than we do: the conversation stays whole.
MINISWE_TEST(LiveScreenWrongWidthMovesNothing) {
  Harness h(10, 12);
  h.Append("above\n");
  h.Draw(OneRow("> ", 2));
  h.model().widen('w');
  for (int i = 0; i < 30; ++i) {
    h.Append(i % 3 ? "ab" : "w");
    h.Draw(OneRow("> wide w", 2));
    std::vector<std::string> rows;
    for (const Row& row : h.model().All()) rows.push_back(TextOf(row));
    EXPECT_EQ(std::count(rows.begin(), rows.end(), "above"), 1);
    EXPECT_EQ(std::count(rows.begin(), rows.end(), "> wide w"), 1);
    EXPECT_EQ(std::count(rows.begin(), rows.end(), "built it"), 1);
  }
}

MINISWE_TEST(LiveScreenBlockHigherThanTheScreen) {
  Harness h(10, 5);
  LiveScreen::Block block;
  for (int i = 0; i < 9; ++i) block.rows.push_back("row" + std::to_string(i));
  block.cursor_row = 8;
  block.cursor_column = 1;
  h.Draw(block);
  EXPECT_TRUE(h.model().errors().empty());
  // The upper rows were dropped, the one with the cursor is there, at most 4 rows.
  const std::vector<Row> all = h.model().All();
  const long cursor = h.model().absolute_row();
  EXPECT_EQ(TextOf(all[static_cast<size_t>(cursor)]), std::string("row8"));
  EXPECT_EQ(TextOf(all[static_cast<size_t>(cursor - 3)]), std::string("row5"));
  EXPECT_EQ(h.model().column(), 1);
  // A cursor in the first row keeps the top and loses the bottom.
  block.cursor_row = 0;
  h.Draw(block);
  const long at = h.model().absolute_row();
  EXPECT_EQ(TextOf(h.model().All()[static_cast<size_t>(at)]), std::string("row0"));
  EXPECT_EQ(TextOf(h.model().All()[static_cast<size_t>(at + 3)]), std::string("row3"));
  for (int i = 0; i < 4; ++i)
    EXPECT_EQ(TextOf(h.model().All()[static_cast<size_t>(at + i)]), "row" + std::to_string(i));
  EXPECT_TRUE(static_cast<size_t>(at + 4) >= h.model().All().size() ||
              IsBlank(h.model().All()[static_cast<size_t>(at + 4)]));
  // With the unfinished line the block gives way too, and the cursor is still there.
  h.Append("unfinished");
  h.Draw(block);
  EXPECT_TRUE(h.model().errors().empty());
  EXPECT_EQ(TextOf(h.model().All()[static_cast<size_t>(h.model().absolute_row())]), std::string("row0"));
}

MINISWE_TEST(LiveScreenTinyWindows) {
  // Not enough room for a block and a line: no crash, the cursor row is shown.
  for (int rows = 1; rows <= 2; ++rows) {
    for (int columns = 1; columns <= 3; ++columns) {
      Harness h(columns, rows);
      LiveScreen::Block block;
      block.rows = {"> ab", "status"};
      block.cursor_row = 0;
      block.cursor_column = 2;
      h.Append("text\nmore");
      h.Draw(block);
      h.Append(" and more\n");
      h.Draw(block);
      h.Resize(columns + 1, rows + 1);
      h.Draw(block);
      EXPECT_TRUE(h.model().errors().empty());
      EXPECT_TRUE(h.model().color().empty());
    }
  }
}

MINISWE_TEST(LiveScreenLeave) {
  Harness h(10, 6);
  h.Append("done\nunfin\x1b[1m");
  h.Draw(OneRow("> ", 2));
  const std::string out = h.Leave();
  EXPECT_NE(out, std::string());
  EXPECT_TRUE(h.model().errors().empty());
  EXPECT_TRUE(h.model().color().empty());
  EXPECT_EQ(h.model().column(), 0);
  std::vector<Row> all = h.model().All();
  const long cursor = h.model().absolute_row();
  // The block is gone, the unfinished line is finished, the cursor is on a fresh row.
  EXPECT_EQ(TextOf(all[static_cast<size_t>(cursor - 1)]), std::string("unfin"));
  EXPECT_EQ(TextOf(all[static_cast<size_t>(cursor - 2)]), std::string("done"));
  EXPECT_TRUE(IsBlank(all[static_cast<size_t>(cursor)]));
  EXPECT_EQ(h.Leave(), std::string());  // nothing more to do
  // Afresh: the next draw puts a block below, and old text is not written again.
  h.Append("new\n");
  h.Draw(OneRow("> ", 2));
  all = h.model().All();
  int count = 0;
  for (const Row& row : all) count += TextOf(row) == "unfin" || TextOf(row) == "done";
  EXPECT_EQ(count, 2);
  EXPECT_EQ(TextOf(all[static_cast<size_t>(h.model().absolute_row())]), std::string("> "));
  // Leaving with text that was never drawn writes it.
  Harness fresh(10, 6);
  fresh.Append("only text");
  fresh.Leave();
  EXPECT_EQ(TextOf(fresh.model().All()[2]), std::string("only text"));
  EXPECT_EQ(fresh.model().column(), 0);
}

MINISWE_TEST(LiveScreenResizeRewrapsTheBlock) {
  Harness h(20, 10);
  h.Append("a line of finished text that wraps\nsecond\nunfinished text goes on");
  LiveScreen::Block block;
  block.rows = {"> a message of the user", "status line here"};
  block.cursor_row = 0;
  block.cursor_column = 9;
  h.Draw(block);
  EXPECT_EQ(h.Check(true), std::string());
  for (const auto& size : std::vector<std::pair<int, int>>{{12, 10}, {7, 10}, {30, 10}, {9, 9},
                                                          {9, 12}, {40, 12}, {8, 12}}) {
    std::string problem;
    ASSERT_TRUE(h.Feasible(size.first, size.second, &problem));
    h.Resize(size.first, size.second);
    h.Draw(block);
    EXPECT_EQ(h.Check(true), std::string());
    h.Append("!");
    h.Draw(block);
    EXPECT_EQ(h.Check(true), std::string());
  }
}

// ---------------------------------------------------------------------------------------
// Random steps

class Random {
 public:
  explicit Random(unsigned seed) : engine_(seed) {}
  int Below(int n) { return static_cast<int>(engine_() % static_cast<unsigned>(n)); }
  int Between(int low, int high) { return low + Below(high - low + 1); }
  bool Chance(int percent) { return Below(100) < percent; }

 private:
  std::mt19937 engine_;
};

std::string RandomText(Random& random, bool wide, bool newlines) {
  static const char* const kWide[] = {"\xe4\xb8\x96", "\xe7\x95\x8c", "\xf0\x9f\x98\x80", "\xc3\xa9",
                                      "e\xcc\x81"};
  static const char* const kColors[] = {"\x1b[31m", "\x1b[1;32m", "\x1b[0m", "\x1b[m", "\x1b[38;5;196m"};
  std::string out;
  const int pieces = random.Chance(10) ? random.Between(30, 120) : random.Between(0, 6);
  for (int i = 0; i < pieces; ++i) {
    const int kind = random.Below(100);
    if (kind < 55) {
      const int length = random.Between(1, 9);
      for (int k = 0; k < length; ++k) out += static_cast<char>('a' + random.Below(26));
    } else if (kind < 65) {
      out += ' ';
    } else if (kind < 72) {
      out += '\t';
    } else if (kind < 82 && wide) {
      out += kWide[random.Below(5)];
    } else if (kind < 92) {
      out += kColors[random.Below(5)];
    } else if (newlines) {
      out += "\n";
    }
  }
  if (random.Chance(25)) out += std::string(static_cast<size_t>(random.Between(40, 160)), 'x');
  return out;
}

/// A color that is on at the end of |text| is the next text's business; for blocks the
/// rows are independent, and the model only needs the screen to end with a reset.
LiveScreen::Block RandomBlock(Random& random, int columns, int rows, bool wide) {
  LiveScreen::Block block;
  const int count = random.Between(1, std::max(1, std::min(6, rows - 2)));
  for (int i = 0; i < count; ++i) block.rows.push_back(RandomText(random, wide, false));
  block.cursor_row = random.Below(count);
  // The cursor stands between characters, or after the text.
  const std::string cut = Fit(Plain(block.rows[static_cast<size_t>(block.cursor_row)]), columns);
  std::vector<int> stops = {0};
  int used = 0;
  for (size_t i = 0; i < cut.size();) {
    char32_t code = 0;
    const size_t length = static_cast<size_t>(std::max(DecodeUtf8(cut, i, &code), 1));
    used += ColumnsOf(code);
    stops.push_back(used);
    i += length;
  }
  block.cursor_column = random.Chance(15) ? random.Between(used, columns + 3)
                                          : stops[static_cast<size_t>(random.Below(static_cast<int>(stops.size())))];
  return block;
}

struct RunResult {
  int steps = 0;
  int draws = 0;
  int resizes = 0;
  int skipped = 0;
  std::string failure;
};

/// |rewrap|: the terminal rewraps. |strict|: check every line (only possible when a
/// resize keeps the start of the unfinished line on the screen: otherwise those rows are
/// in the scrollback and drawn once more, and nothing can undo that).
RunResult RandomRun(unsigned seed, int steps, bool rewrap, bool strict, bool wide,
                    int min_columns, int max_columns) {
  Random random(seed);
  RunResult result;
  int columns = random.Between(min_columns, max_columns);
  int rows = random.Between(4, 12);
  Harness h(columns, rows, rewrap);
  LiveScreen::Block block = RandomBlock(random, columns, rows, wide);
  for (int step = 0; step < steps && result.failure.empty(); ++step) {
    ++result.steps;
    const int op = random.Below(100);
    if (op < 50) {
      const std::string text = RandomText(random, wide, true);
      std::vector<size_t> cuts;
      if (random.Chance(30)) {
        for (int i = random.Below(3); i >= 0; --i)
          cuts.push_back(static_cast<size_t>(random.Below(static_cast<int>(text.size()) + 1)));
      }
      h.AppendSplit(text, cuts);
    } else if (op < 85) {
      if (random.Chance(40)) block = RandomBlock(random, h.columns(), h.rows(), wide);
      h.Draw(block);
      ++result.draws;
      const std::string why = h.Check(strict);
      if (!why.empty()) {
        result.failure = "seed " + std::to_string(seed) + " step " + std::to_string(step) + ": " + why;
      }
      if (random.Chance(20) && h.Draw(block) != std::string()) {
        result.failure = "a second draw changed something";
      }
    } else {
      // One or two changes of size, then often a draw; text may arrive in between.
      for (int n = random.Between(1, 2); n > 0; --n) {
        const int new_columns = random.Chance(20) ? random.Between(min_columns, max_columns + 25)
                                                  : random.Between(min_columns, max_columns);
        const int new_rows = random.Between(4, 12);
        std::string problem;
        if (strict && !h.Feasible(new_columns, new_rows, &problem)) {
          if (!problem.empty()) {
            result.failure = "seed " + std::to_string(seed) + " step " + std::to_string(step) + ": " + problem;
          }
          ++result.skipped;
          continue;
        }
        h.Resize(new_columns, new_rows);
        ++result.resizes;
        if (random.Chance(25)) h.Append(RandomText(random, wide, true));
      }
      if (random.Chance(70) || static_cast<int>(block.rows.size()) > h.rows() - 2)
        block = RandomBlock(random, h.columns(), h.rows(), wide);
    }
  }
  // Always end with a draw and a look.
  if (result.failure.empty()) {
    block = RandomBlock(random, h.columns(), h.rows(), wide);
    h.Draw(block);
    const std::string why = h.Check(strict);
    if (!why.empty()) result.failure = "seed " + std::to_string(seed) + " at the end: " + why;
  }
  return result;
}

void Report(const char* name, const RunResult& result) {
  std::fprintf(stderr, "  %s: %d steps, %d draws, %d resizes, %d resizes skipped as impossible\n",
               name, result.steps, result.draws, result.resizes, result.skipped);
}

/// Many short runs: what a check costs grows with the length of the conversation.
void RandomRuns(const char* name, unsigned first_seed, bool rewrap, bool strict, bool wide,
                int min_columns, int max_columns) {
  constexpr int kRuns = 12;
  constexpr int kSteps = 200;
  RunResult total;
  for (unsigned seed = first_seed; seed < first_seed + kRuns; ++seed) {
    const RunResult result =
        RandomRun(seed, kSteps, rewrap, strict, wide, min_columns, max_columns);
    EXPECT_EQ(result.failure, std::string());
    total.steps += result.steps;
    total.draws += result.draws;
    total.resizes += result.resizes;
    total.skipped += result.skipped;
  }
  EXPECT_EQ(total.steps, kRuns * kSteps);
  Report(name, total);
}

// A rewrapping terminal, any size from one column, text without wide characters.
MINISWE_TEST(LiveScreenRandomRewrapStrictNarrow) {
  RandomRuns("rewrap strict, columns 1..8, narrow text", 100, true, true, false, 1, 8);
}

// Wide characters, emoji and combining marks need two columns at least.
MINISWE_TEST(LiveScreenRandomRewrapStrictWide) {
  RandomRuns("rewrap strict, columns 2..9, wide text", 200, true, true, true, 2, 9);
}

MINISWE_TEST(LiveScreenRandomRewrapStrictRoomy) {
  RandomRuns("rewrap strict, columns 10..60", 300, true, true, true, 10, 60);
}

// Resizes that put the top of the unfinished line into the scrollback are allowed here:
// only the block must be whole.
MINISWE_TEST(LiveScreenRandomRewrapBlockOnly) {
  RandomRuns("rewrap, block only", 400, true, false, true, 2, 12);
}

// A terminal that cuts instead of wrapping (xterm): lines can be lost, nothing may crash
// and the block must be whole.
MINISWE_TEST(LiveScreenRandomCuttingBlockOnly) {
  RandomRuns("cutting, block only", 500, false, false, true, 2, 12);
}

}  // namespace
