// Copyright 2026 MiniSWE++ contributors
// Use of this source code is governed by a BSD-style license.

#include "miniswe/harness/pi/tools/edit_diff.h"

#include <algorithm>
#include <limits>
#include <utility>

#include "base/strings/string_util.h"
#include "base/strings/utf_string_conversion_utils.h"
#include "third_party/icu/source/common/unicode/bytestream.h"
#include "third_party/icu/source/common/unicode/normalizer2.h"

namespace miniswe::pi {
namespace {

constexpr std::string_view kByteOrderMark = "\xEF\xBB\xBF";
constexpr size_t kNotFound = std::string_view::npos;

struct Span {
  size_t start = 0;
  size_t end = 0;
};

struct Match {
  size_t edit = 0;
  Replacement replacement;
};

/// The ASCII character that |c| is compared as, or |c|.
base_icu::UChar32 Fold(base_icu::UChar32 c) {
  if (c >= 0x2018 && c <= 0x201B) return '\'';
  if (c >= 0x201C && c <= 0x201F) return '"';
  if ((c >= 0x2010 && c <= 0x2015) || c == 0x2212) return '-';
  if (c == 0xA0 || (c >= 0x2002 && c <= 0x200A) || c == 0x202F || c == 0x205F || c == 0x3000)
    return ' ';
  return c;
}

/// |text| in Unicode NFKC. Bytes that are not UTF-8 stay as they are, and nothing is joined
/// across them.
std::string ToNfkc(std::string_view text) {
  if (base::IsStringASCII(text)) return std::string(text);
  UErrorCode status = U_ZERO_ERROR;
  const icu::Normalizer2* nfkc = icu::Normalizer2::getNFKCInstance(status);
  if (U_FAILURE(status)) return std::string(text);
  std::string out;
  out.reserve(text.size());
  auto append = [&](std::string_view valid) {
    if (valid.empty()) return;
    const size_t before = out.size();
    UErrorCode error = U_ZERO_ERROR;
    if (valid.size() <= static_cast<size_t>(std::numeric_limits<int32_t>::max())) {
      icu::StringByteSink<std::string> sink(&out);
      nfkc->normalizeUTF8(0, icu::StringPiece(valid.data(), static_cast<int32_t>(valid.size())),
                          sink, nullptr, error);
      if (U_SUCCESS(error)) return;
      out.resize(before);
    }
    out += valid;
  };
  size_t start = 0;  // of the valid text that has not been appended yet
  for (size_t i = 0; i < text.size(); ++i) {
    const size_t at = i;
    base_icu::UChar32 c = 0;
    if (base::ReadUnicodeCharacter(text, &i, &c)) continue;
    append(text.substr(start, at - start));
    out += text.substr(at, i - at + 1);
    start = i + 1;
  }
  append(text.substr(start));
  return out;
}

std::vector<Span> LineSpans(std::string_view text) {
  std::vector<Span> spans;
  size_t start = 0;
  while (start < text.size()) {
    const size_t newline = text.find('\n', start);
    const size_t end = newline == kNotFound ? text.size() : newline + 1;
    spans.push_back({start, end});
    start = end;
  }
  return spans;
}

size_t CountOccurrences(std::string_view text, std::string_view needle) {
  size_t count = 0;
  for (size_t at = text.find(needle); at != kNotFound; at = text.find(needle, at + needle.size()))
    ++count;
  return count;
}

/// |replacements| are sorted and disjoint; their offsets count from |base| in |text|.
std::string ApplyReplacements(std::string_view text, const std::vector<Replacement>& replacements,
                              size_t base = 0) {
  std::string out;
  size_t position = 0;
  for (const Replacement& r : replacements) {
    out += text.substr(position, r.offset - base - position);
    out += r.text;
    position = r.offset - base + r.length;
  }
  out += text.substr(position);
  return out;
}

/// Turns replacements of |normalized| into replacements of whole lines of |original|, which
/// has the same number of lines. Lines that no replacement touches are left out.
std::vector<Replacement> WidenToLines(std::string_view original, std::string_view normalized,
                                      const std::vector<Match>& matches) {
  const std::vector<Span> original_lines = LineSpans(original);
  const std::vector<Span> lines = LineSpans(normalized);
  struct Group {
    size_t first = 0;
    size_t last = 0;
    std::vector<Replacement> replacements;
  };
  std::vector<Group> groups;
  size_t line = 0;
  for (const Match& match : matches) {
    const Replacement& r = match.replacement;
    while (lines[line].end <= r.offset) ++line;
    const size_t first = line;
    size_t last = first;
    while (lines[last].end < r.offset + r.length) ++last;
    if (!groups.empty() && first <= groups.back().last) {
      groups.back().last = std::max(groups.back().last, last);
      groups.back().replacements.push_back(r);
    } else {
      groups.push_back({first, last, {r}});
    }
  }
  std::vector<Replacement> out;
  for (const Group& group : groups) {
    const size_t start = lines[group.first].start;
    const size_t original_start = original_lines[group.first].start;
    out.push_back({original_start, original_lines[group.last].end - original_start,
                   ApplyReplacements(normalized.substr(start, lines[group.last].end - start),
                                     group.replacements, start)});
  }
  return out;
}

/// The line end used at |offset|: of its line or, in an unterminated last line, of the line
/// before. A lone CR counts only in a file without any LF.
std::string_view LineEndAt(std::string_view text, size_t offset) {
  size_t newline = text.find('\n', offset);
  if (newline == kNotFound) newline = text.rfind('\n', offset);
  if (newline == kNotFound) return text.find('\r') != kNotFound ? "\r" : "\n";
  return newline > 0 && text[newline - 1] == '\r' ? "\r\n" : "\n";
}

}  // namespace

std::string NormalizeToLF(std::string_view text) {
  std::string out;
  out.reserve(text.size());
  for (size_t i = 0; i < text.size(); ++i) {
    if (text[i] != '\r') {
      out += text[i];
    } else if (i + 1 == text.size() || text[i + 1] != '\n') {
      out += '\n';
    }
  }
  return out;
}

std::string NormalizeForFuzzyMatch(std::string_view original) {
  const std::string normalized = ToNfkc(original);
  const std::string_view text = normalized;
  std::string out;
  out.reserve(text.size());
  size_t line_start = 0;
  auto trim = [&] {
    while (out.size() > line_start && base::IsAsciiWhitespace(out.back())) out.pop_back();
  };
  for (size_t i = 0; i < text.size(); ++i) {
    if (text[i] == '\n') {
      trim();
      out += '\n';
      line_start = out.size();
      continue;
    }
    const size_t start = i;
    base_icu::UChar32 c = 0;
    const bool valid = base::ReadUnicodeCharacter(text, &i, &c);
    const base_icu::UChar32 folded = valid ? Fold(c) : c;
    if (valid && folded != c) {
      out += static_cast<char>(folded);
    } else {
      out += text.substr(start, i - start + 1);  // including bytes that are not UTF-8
    }
  }
  trim();
  return out;
}

base::expected<AppliedEdits, std::string> ApplyEditsToNormalizedContent(
    const std::string& content, const std::vector<Edit>& edits, const std::string& path) {
  const bool single = edits.size() == 1;
  auto name = [](size_t i) { return "edits[" + std::to_string(i) + "]"; };

  std::vector<Edit> normalized;
  for (const Edit& edit : edits) {
    if (edit.old_text.empty()) {
      return base::unexpected(
          (single ? "oldText" : name(normalized.size()) + ".oldText") + " must not be empty in " +
          path + ".");
    }
    normalized.push_back({NormalizeToLF(edit.old_text), NormalizeToLF(edit.new_text)});
  }

  const std::string fuzzy_content = NormalizeForFuzzyMatch(content);
  // If one edit needs loose matching, all are applied to the normalized text.
  bool fuzzy = false;
  for (const Edit& edit : normalized) {
    if (content.find(edit.old_text) != std::string::npos) continue;
    const std::string old_text = NormalizeForFuzzyMatch(edit.old_text);
    if (!old_text.empty() && fuzzy_content.find(old_text) != std::string::npos) fuzzy = true;
  }
  const std::string& base_content = fuzzy ? fuzzy_content : content;

  std::vector<Match> matches;
  for (size_t i = 0; i < normalized.size(); ++i) {
    const std::string& exact = normalized[i].old_text;
    const std::string loose = NormalizeForFuzzyMatch(exact);
    size_t length = exact.size();
    size_t offset = base_content.find(exact);
    if (offset == std::string::npos && fuzzy && !loose.empty()) {
      length = loose.size();
      offset = base_content.find(loose);
    }
    if (offset == std::string::npos) {
      return base::unexpected(
          single ? "Could not find the exact text in " + path +
                       ". The old text must match exactly including all whitespace and newlines."
                 : "Could not find " + name(i) + " in " + path +
                       ". The oldText must match exactly including all whitespace and newlines.");
    }
    // Text that only differs loosely is a duplicate too: the model may mean either place.
    const size_t occurrences = loose.empty() ? CountOccurrences(base_content, exact)
                                             : CountOccurrences(fuzzy_content, loose);
    if (occurrences > 1) {
      return base::unexpected(
          "Found " + std::to_string(occurrences) + " occurrences of " +
          (single ? "the text in " + path + ". The text must be unique."
                  : name(i) + " in " + path + ". Each oldText must be unique.") +
          " Please provide more context to make it unique.");
    }
    matches.push_back({i, {offset, length, normalized[i].new_text}});
  }

  std::ranges::sort(matches, {}, [](const Match& m) { return m.replacement.offset; });
  for (size_t i = 1; i < matches.size(); ++i) {
    const Replacement& previous = matches[i - 1].replacement;
    if (previous.offset + previous.length > matches[i].replacement.offset) {
      return base::unexpected(name(matches[i - 1].edit) + " and " + name(matches[i].edit) +
                              " overlap in " + path +
                              ". Merge them into one edit or target disjoint regions.");
    }
  }

  AppliedEdits out;
  if (fuzzy) {
    out.replacements = WidenToLines(content, fuzzy_content, matches);
  } else {
    for (Match& match : matches) out.replacements.push_back(std::move(match.replacement));
  }
  out.content = ApplyReplacements(content, out.replacements);
  if (out.content == content) {
    return base::unexpected(
        "No changes made to " + path +
        (single ? ". The replacement produced identical content. This might indicate an issue "
                  "with special characters or the text not existing as expected."
                : ". The replacements produced identical content."));
  }
  return out;
}

std::string ApplyReplacementsToOriginal(std::string_view original,
                                        const std::vector<Replacement>& replacements) {
  // Only CRLF changes the length when normalizing: an offset in the normalized text plus
  // the number of CRLFs before it is the offset in the original.
  size_t crlf_before = 0;
  size_t next_crlf = original.find("\r\n");
  auto to_original = [&](size_t offset) {
    while (next_crlf != kNotFound && next_crlf - crlf_before < offset) {
      ++crlf_before;
      next_crlf = original.find("\r\n", next_crlf + 2);
    }
    return offset + crlf_before;
  };

  std::string out;
  auto push = [&out](std::string_view part) {
    if (part.empty()) return;
    // A CR before the seam and an LF after it would become one line break instead of two.
    if (!out.empty() && out.back() == '\r' && part.front() == '\n') out += '\n';
    out += part;
  };
  size_t position = 0;
  for (const Replacement& r : replacements) {
    const size_t start = to_original(r.offset);
    push(original.substr(position, start - position));
    const std::string_view line_end = LineEndAt(original, start);
    std::string text = r.text;
    if (line_end != "\n") base::ReplaceSubstringsAfterOffset(&text, 0, "\n", line_end);
    push(text);
    position = to_original(r.offset + r.length);
  }
  push(original.substr(position));
  return out;
}

base::expected<std::string, std::string> ApplyEdits(std::string_view original,
                                                    const std::vector<Edit>& edits,
                                                    const std::string& path) {
  std::string_view mark;
  if (original.starts_with(kByteOrderMark)) {
    mark = original.substr(0, kByteOrderMark.size());
    original.remove_prefix(kByteOrderMark.size());
  }
  auto applied = ApplyEditsToNormalizedContent(NormalizeToLF(original), edits, path);
  if (!applied.has_value()) return base::unexpected(std::move(applied.error()));
  return base::ok(std::string(mark) +
                  ApplyReplacementsToOriginal(original, applied->replacements));
}

}  // namespace miniswe::pi
