// Copyright 2026 MiniSWE++ contributors
// Use of this source code is governed by a BSD-style license.

#include "miniswe/harness/pi/skill_frontmatter.h"

#include <cstdint>
#include <utility>
#include <vector>

#include "base/containers/span.h"
#include "base/strings/string_number_conversions.h"
#include "base/strings/string_split.h"
#include "base/strings/string_util.h"
#include "base/strings/utf_string_conversion_utils.h"

namespace miniswe::pi {
namespace {

bool IsBlank(char c) { return c == ' ' || c == '\t'; }

std::string_view Trim(std::string_view text) {
  return base::TrimWhitespaceASCII(text, base::TRIM_ALL);
}

std::string NormalizeNewlines(std::string_view text) {
  if (text.starts_with("\xEF\xBB\xBF")) text.remove_prefix(3);
  std::string out;
  out.reserve(text.size());
  for (size_t i = 0; i < text.size(); ++i) {
    if (text[i] != '\r') out.push_back(text[i]);
    else if (i + 1 == text.size() || text[i + 1] != '\n') out.push_back('\n');
  }
  return out;
}

struct KeyLine {
  std::string_view key;
  std::string_view rest;  ///< after the colon, trimmed
};

/// Splits `key: rest`. nullopt if |line|, which is not indented, is not that.
std::optional<KeyLine> ParseKey(std::string_view line) {
  size_t from = 0;
  std::string_view key;
  if (!line.empty() && (line[0] == '"' || line[0] == '\'')) {
    const size_t close = line.find(line[0], 1);
    if (close == std::string_view::npos) return std::nullopt;
    key = line.substr(1, close - 1);
    from = close + 1;
  }
  for (size_t i = from; i < line.size(); ++i) {
    if (line[i] != ':' || (i + 1 < line.size() && !IsBlank(line[i + 1]))) continue;
    if (from == 0) key = Trim(line.substr(0, i));
    else if (!Trim(line.substr(from, i - from)).empty()) return std::nullopt;
    return KeyLine{key, Trim(line.substr(i + 1))};
  }
  return std::nullopt;
}

bool IsListItem(std::string_view line) {
  return line == "-" || (line.size() > 1 && line[0] == '-' && IsBlank(line[1]));
}

/// Joins the lines of a plain or quoted scalar: a line break is a space, and each empty
/// line a line break.
std::string FoldLines(base::span<const std::string_view> lines) {
  std::string out;
  size_t empty = 0;
  for (std::string_view line : lines) {
    line = Trim(line);
    if (line.empty()) {
      ++empty;
      continue;
    }
    if (!out.empty()) out += empty ? std::string(empty, '\n') : " ";
    out += line;
    empty = 0;
  }
  return out;
}

/// The value of `\` and what follows it at |*at|, which is moved past it. False if there is
/// no such escape.
bool AppendEscape(std::string_view text, size_t* at, std::string& out) {
  const char c = text[(*at)++];
  size_t digits = 0;
  switch (c) {
    case 'n': out += '\n'; return true;
    case 't': out += '\t'; return true;
    case 'r': out += '\r'; return true;
    case 'e': out += '\x1b'; return true;
    case '0': out += '\0'; return true;
    case '"':
    case '\\':
    case '/':
    case ' ': out += c; return true;
    case 'x': digits = 2; break;
    case 'u': digits = 4; break;
    case 'U': digits = 8; break;
    default: return false;
  }
  uint32_t code = 0;
  if (text.size() - *at < digits || !base::HexStringToUInt(text.substr(*at, digits), &code))
    return false;
  *at += digits;
  const bool valid = code <= 0x10FFFF && base::IsValidCodepoint(static_cast<int32_t>(code));
  base::WriteUnicodeCharacter(valid ? static_cast<int32_t>(code) : 0xFFFD, &out);
  return true;
}

/// |text| starts with a quote. nullopt if the string does not end, or more than a comment
/// follows it.
std::optional<std::string> ParseQuoted(std::string_view text) {
  const char quote = text[0];
  std::string out;
  for (size_t i = 1; i < text.size();) {
    const char c = text[i++];
    if (c == '\\' && quote == '"') {
      if (i == text.size() || !AppendEscape(text, &i, out)) return std::nullopt;
    } else if (c != quote) {
      out += c;
    } else if (quote == '\'' && i < text.size() && text[i] == quote) {
      out += text[i++];
    } else {
      const std::string_view rest = Trim(text.substr(i));
      if (rest.empty() || (rest[0] == '#' && IsBlank(text[i]))) return out;
      return std::nullopt;
    }
  }
  return std::nullopt;
}

/// A `|` or `>` block, trimmed. |header| is what stands after the colon. nullopt if the
/// header or the indentation is wrong.
std::optional<std::string> ParseBlock(std::string_view header,
                                      base::span<const std::string_view> lines) {
  const bool folded = header[0] == '>';
  size_t indent = 0;
  size_t i = 1;
  for (; i < header.size() && !IsBlank(header[i]); ++i) {
    // How the block ends ("-", "+") does not matter: the text is trimmed.
    if (header[i] >= '1' && header[i] <= '9') indent = header[i] - '0';
    else if (header[i] != '-' && header[i] != '+') return std::nullopt;
  }
  const std::string_view comment = Trim(header.substr(i));
  if (!comment.empty() && comment[0] != '#') return std::nullopt;

  std::string out;
  size_t empty = 0;
  bool after_indented = false;
  for (std::string_view line : lines) {
    if (Trim(line).empty()) {
      ++empty;
      continue;
    }
    const size_t spaces = line.find_first_not_of(' ');
    if (indent == 0) indent = spaces;
    if (indent == 0 || spaces < indent) return std::nullopt;
    line.remove_prefix(indent);
    // Lines that are indented more keep their line breaks.
    const bool indented = IsBlank(line[0]);
    if (!out.empty()) {
      if (!folded || indented || after_indented) out.append(empty + 1, '\n');
      else if (empty) out.append(empty, '\n');
      else out += ' ';
    }
    out += line;
    empty = 0;
    after_indented = indented;
  }
  return std::string(Trim(out));
}

struct Value {
  enum class Kind {
    kText,
    kTrue,
    kOther,  ///< nothing, a list, a number...
  };
  Kind kind = Kind::kOther;
  std::string text;  ///< kText
};

Value PlainValue(std::string text) {
  if (text == "true" || text == "True" || text == "TRUE") return {Value::Kind::kTrue, ""};
  double number = 0;
  for (const char* other : {"", "~", "null", "Null", "NULL", "false", "False", "FALSE"}) {
    if (text == other) return {};
  }
  if (base::StringToDouble(text, &number)) return {};
  return {Value::Kind::kText, std::move(text)};
}

/// |first| is what stands after the colon, |more| the lines that belong to it. nullopt if
/// it cannot be read.
std::optional<Value> ParseValue(std::string_view first, base::span<const std::string_view> more) {
  if (first.starts_with("|") || first.starts_with(">")) {
    std::optional<std::string> text = ParseBlock(first, more);
    if (!text) return std::nullopt;
    return Value{Value::Kind::kText, std::move(*text)};
  }
  while (first.empty() || first[0] == '#') {
    if (more.empty()) return Value();
    first = Trim(more[0]);
    more = more.subspan(size_t{1});
    if (IsListItem(first) || (!first.empty() && first[0] != '#' && ParseKey(first)))
      return Value();
  }
  if (first[0] == '[' || first[0] == '{') return Value();

  std::vector<std::string_view> lines = {first};
  lines.insert(lines.end(), more.begin(), more.end());
  if (first[0] == '"' || first[0] == '\'') {
    std::optional<std::string> text = ParseQuoted(FoldLines(lines));
    if (!text) return std::nullopt;
    return Value{Value::Kind::kText, std::move(*text)};
  }
  // A comment ends the text.
  for (size_t i = 0; i < lines.size(); ++i) {
    size_t hash = lines[i].find('#');
    while (hash != std::string_view::npos && hash > 0 && !IsBlank(lines[i][hash - 1]))
      hash = lines[i].find('#', hash + 1);
    if (hash == std::string_view::npos) continue;
    lines[i] = lines[i].substr(0, hash);
    lines.resize(i + 1);
  }
  return PlainValue(FoldLines(lines));
}

}  // namespace

std::optional<SkillFile> ParseSkillFile(std::string_view raw) {
  SkillFile file;
  const std::string normalized = NormalizeNewlines(raw);
  const std::string_view text = normalized;
  if (!text.starts_with("---")) {
    file.body = std::string(Trim(text));
    return file;
  }
  const size_t end = text.find("\n---", 3);
  if (end == std::string_view::npos) return std::nullopt;
  file.body = std::string(Trim(text.substr(end + 4)));

  const std::vector<std::string_view> lines = base::SplitStringPiece(
      text.substr(3, end - 3), "\n", base::KEEP_WHITESPACE, base::SPLIT_WANT_ALL);
  for (size_t i = 0; i < lines.size();) {
    const std::string_view line = lines[i++];
    if (Trim(line).empty() || line[0] == '#') continue;
    const std::optional<KeyLine> key = IsBlank(line[0]) ? std::nullopt : ParseKey(line);
    if (!key) return std::nullopt;
    // A list may start in the column of its key.
    const size_t from = i;
    while (i < lines.size() && (Trim(lines[i]).empty() || IsBlank(lines[i][0]) ||
                                lines[i][0] == '#' || IsListItem(lines[i])))
      ++i;
    const bool name = key->key == "name";
    const bool description = key->key == "description";
    if (!name && !description && key->key != "disable-model-invocation") continue;
    const std::optional<Value> value =
        ParseValue(key->rest, base::span(lines).subspan(from, i - from));
    if (!value) return std::nullopt;
    if (!name && !description) file.disable_model_invocation = value->kind == Value::Kind::kTrue;
    else if (value->kind == Value::Kind::kText) (name ? file.name : file.description) = value->text;
  }
  return file;
}

}  // namespace miniswe::pi
