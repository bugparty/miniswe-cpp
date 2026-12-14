// Copyright 2026 MiniSWE++ contributors
// Use of this source code is governed by a BSD-style license.

#include "miniswe/terminal/menu.h"

#include <algorithm>
#include <utility>

#include "miniswe/terminal/width.h"

namespace miniswe::terminal {
namespace {

constexpr int kMaxLabelColumns = 32;  ///< with the gap after it
constexpr int kLabelGap = 2;

std::string Lower(std::string_view text) {
  std::string out(text);
  for (char& c : out) {
    if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
  }
  return out;
}

bool IsSpace(char c) {
  return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v';
}

bool IsWordBreak(char c) {
  return IsSpace(c) || c == '-' || c == '_' || c == '.' || c == '/' || c == ':';
}

double ScorePositions(const std::string& text, const std::vector<size_t>& positions) {
  double score = 0;
  bool have_last = false;
  size_t last = 0;
  int consecutive = 0;
  for (const size_t i : positions) {
    if (have_last && last + 1 == i) {
      ++consecutive;
      score -= consecutive * 5;
    } else {
      consecutive = 0;
      if (have_last) score += static_cast<double>(i - last - 1) * 2;
    }
    if (i == 0 || IsWordBreak(text[i - 1])) score -= 10;
    score += static_cast<double>(i) * 0.1;
    last = i;
    have_last = true;
  }
  return score;
}

std::optional<double> MatchLower(const std::string& query, const std::string& text) {
  if (query.empty()) return 0.0;
  if (query.size() > text.size()) return std::nullopt;
  // Greedy: each letter at its first place after the previous one.
  std::vector<size_t> positions;
  size_t from = 0;
  for (const char c : query) {
    const size_t at = text.find(c, from);
    if (at == std::string::npos) return std::nullopt;
    positions.push_back(at);
    from = at + 1;
  }
  double score = ScorePositions(text, positions);
  // The greedy places may be scattered over an unrelated start of the text ("opus" in
  // "openrouter/claude-opus"), so every contiguous occurrence is tried as well.
  for (size_t start = text.find(query); start != std::string::npos;
       start = text.find(query, start + 1)) {
    for (size_t k = 0; k < positions.size(); ++k) positions[k] = start + k;
    score = std::min(score, ScorePositions(text, positions));
  }
  if (query == text) score -= 100;
  return score;
}

/// The words of |text| in lower case.
std::vector<std::string> Words(std::string_view text) {
  std::vector<std::string> words;
  size_t i = 0;
  while (i < text.size()) {
    while (i < text.size() && IsSpace(text[i])) ++i;
    const size_t start = i;
    while (i < text.size() && !IsSpace(text[i])) ++i;
    if (i > start) words.push_back(Lower(text.substr(start, i - start)));
  }
  return words;
}

/// The sum of the words' best scores over the fields, or nullopt if a word matches none.
std::optional<double> ScoreEntry(const std::vector<std::string>& words,
                                 const Menu::Entry& entry) {
  const std::string label = Lower(entry.label);
  const std::string also = Lower(entry.also);
  double total = 0;
  for (const std::string& word : words) {
    std::optional<double> best = MatchLower(word, label);
    if (!also.empty()) {
      const std::optional<double> other = MatchLower(word, also);
      if (other && (!best || *other < *best)) best = other;
    }
    if (!best) return std::nullopt;
    total += *best;
  }
  return total;
}

std::string OneLine(std::string_view text) {
  std::string out;
  for (const char c : text) out += c == '\n' || c == '\r' ? ' ' : c;
  return out;
}

}  // namespace

std::optional<double> FuzzyScore(std::string_view query, std::string_view text) {
  return MatchLower(Lower(query), Lower(text));
}

void Menu::Open(std::vector<Entry> entries, std::string_view filter) {
  entries_ = std::move(entries);
  SetFilter(filter);
}

void Menu::SetFilter(std::string_view filter) {
  const std::vector<std::string> words = Words(filter);
  std::vector<std::pair<double, size_t>> scored;
  for (size_t i = 0; i < entries_.size(); ++i) {
    if (const std::optional<double> score = ScoreEntry(words, entries_[i])) {
      scored.emplace_back(*score, i);
    }
  }
  // Equal scores keep the order of the entries.
  std::stable_sort(scored.begin(), scored.end(),
                   [](const auto& a, const auto& b) { return a.first < b.first; });
  matches_.clear();
  for (const auto& [score, index] : scored) matches_.push_back(index);
  selection_ = 0;
}

void Menu::Close() {
  entries_.clear();
  matches_.clear();
  selection_ = 0;
}

const Menu::Entry* Menu::selected() const {
  return matches_.empty() ? nullptr : &entries_[matches_[selection_]];
}

void Menu::Move(int direction) {
  if (matches_.empty()) return;
  const size_t count = matches_.size();
  selection_ = direction < 0 ? (selection_ + count - 1) % count : (selection_ + 1) % count;
}

std::vector<std::string> Menu::Rows(const Style& style, int max_rows) const {
  std::vector<std::string> rows;
  const size_t count = matches_.size();
  if (count == 0) return rows;
  size_t shown = static_cast<size_t>(kRows);
  // The count takes a row too, whenever not all entries are shown.
  const size_t room = static_cast<size_t>(std::max(max_rows, 1));
  if (std::min(shown, count) + (count > shown ? 1 : 0) > room) {
    shown = std::max<size_t>(room, 2) - 1;
  }
  // The window is centered on the selection, as in pi.
  size_t first = 0;
  if (count > shown) first = std::min(selection_ >= shown / 2 ? selection_ - shown / 2 : 0,
                                      count - shown);
  const size_t last = std::min(first + shown, count);

  int widest = 0;
  for (const size_t index : matches_) {
    widest = std::max(widest, ColumnsOf(OneLine(entries_[index].label)));
  }
  const int column = std::min(widest + kLabelGap, kMaxLabelColumns);

  for (size_t i = first; i < last; ++i) {
    const Entry& entry = entries_[matches_[i]];
    const std::string description = OneLine(entry.description);
    std::string label = OneLine(entry.label);
    // Only to line up the descriptions: a label alone may take the whole row.
    if (!description.empty()) label = CutToColumns(label, column - kLabelGap);
    std::string row = i == selection_ ? "  \xe2\x86\x92 " : "    ";
    row += label;
    if (!description.empty()) {
      row += std::string(static_cast<size_t>(std::max(column - ColumnsOf(label), 1)), ' ');
      row += style.Dim(description);
    }
    rows.push_back(std::move(row));
  }
  if (first > 0 || last < count) {
    rows.push_back(style.Dim("    (" + std::to_string(selection_ + 1) + "/" +
                             std::to_string(count) + ")"));
  }
  return rows;
}

}  // namespace miniswe::terminal
