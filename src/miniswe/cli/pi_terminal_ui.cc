// Copyright 2026 MiniSWE++ contributors
// Use of this source code is governed by a BSD-style license.

#include "miniswe/cli/pi_terminal_ui.h"

#include <signal.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <utility>
#include <vector>

#include "base/functional/bind.h"
#include "base/strings/string_util.h"
#include "base/strings/stringprintf.h"
#include "base/task/single_thread_task_runner.h"
#include "base/time/time.h"
#include "miniswe/cli/view.h"
#include "miniswe/harness/common/sanitize.h"
#include "miniswe/harness/pi/commands.h"
#include "miniswe/harness/pi/skills.h"
#include "miniswe/harness/pi/tools/truncate.h"
#include "miniswe/terminal/width.h"

namespace miniswe::cli {
namespace {

using terminal::Key;
using Waiting = pi::Session::Waiting;

constexpr base::TimeDelta kEscapeSilence = base::Milliseconds(10);
constexpr base::TimeDelta kSequenceSilence = base::Milliseconds(50);
constexpr base::TimeDelta kDrawInterval = base::Milliseconds(30);
constexpr base::TimeDelta kWorkInterval = base::Seconds(1);
constexpr base::TimeDelta kResizeQuiet = base::Milliseconds(100);
/// A question opens the box only after this long without a key, so that an Enter that
/// was meant for a message cannot answer it.
constexpr base::TimeDelta kQuestionQuiet = base::Milliseconds(700);
constexpr base::TimeDelta kDoubleControlC = base::Milliseconds(500);
constexpr base::TimeDelta kResumeFallback = base::Milliseconds(200);
constexpr base::TimeDelta kRefusalNotice = base::Seconds(5);
constexpr size_t kHistoryFromSession = 100;
constexpr int kMinimumBoxRows = 5;

constexpr char kApprovalLabel[] =
    "Run it? Enter = yes, text = no and why, Esc = stop, /y = stop asking";
constexpr char kBoxPrompt[] = "> ";
constexpr char kAnswerPrompt[] = "? ";
constexpr char kContinuation[] = "  ";
constexpr int kPromptColumns = 2;
/// Rows of the window that the menu leaves free: the cursor's row of the box, the two status
/// lines, and one to spare.
constexpr int kRowsBesideMenu = 4;

/// Text of the session or the user for the block: no control characters, no line end.
std::string OneLine(const std::string& text) {
  std::string out = harness::SanitizeForTerminal(text);
  std::replace(out.begin(), out.end(), '\n', ' ');
  std::replace(out.begin(), out.end(), '\t', ' ');
  return out;
}

std::vector<terminal::Menu::Entry> CommandEntries(const pi::Session* session) {
  std::vector<terminal::Menu::Entry> entries;
  for (const pi::CommandInfo& command : pi::Commands())
    entries.push_back({command.name, command.name, command.description, ""});
  if (!session) return entries;
  for (const pi::Skill& skill : session->skills()) {
    const std::string name = "skill:" + skill.name;
    entries.push_back({name, name, skill.description, ""});
  }
  return entries;
}

winsize WindowSize(int fd) {
  winsize size = {};
  if (ioctl(fd, TIOCGWINSZ, &size) != 0 || size.ws_col == 0 || size.ws_row == 0) {
    size.ws_col = 80;
    size.ws_row = 24;
  }
  return size;
}

}  // namespace

PiTerminalUi::PiTerminalUi(int in, int out, terminal::Style style, Info info)
    : in_(in), out_(out), style_(style), info_(std::move(info)), mode_(in, out) {}

PiTerminalUi::~PiTerminalUi() {
  Leave();
}

bool PiTerminalUi::IsUsable(int in, int out) {
  if (!isatty(in) || !isatty(out)) return false;
  const char* term = std::getenv("TERM");
  if (!term || !*term || std::strcmp(term, "dumb") == 0) return false;
  winsize size = {};
  return ioctl(out, TIOCGWINSZ, &size) == 0 && size.ws_col >= 40 && size.ws_row >= 10;
}

harness::UserIO PiTerminalUi::io() {
  harness::UserIO io;
  io.ask = base::BindRepeating(&PiTerminalUi::Ask, weak_factory_.GetWeakPtr());
  io.print = base::BindRepeating(&PiTerminalUi::Print, weak_factory_.GetWeakPtr());
  return io;
}

bool PiTerminalUi::Enter(pi::Session* session) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  DCHECK(!active_);
  if (!mode_.Enter()) return false;
  const winsize size = WindowSize(out_);
  columns_ = size.ws_col;
  rows_ = size.ws_row;
  screen_ = std::make_unique<terminal::LiveScreen>(columns_, rows_);
  message_.SetColumns(std::max(columns_ - kPromptColumns, 1));
  answer_.SetColumns(std::max(columns_ - kPromptColumns, 1));
  session_ = session;
  active_ = true;
  store_seen_ = session->store() ? session->store()->id() : std::string();
  RememberUserMessages();
  session->SetChangeCallback(
      base::BindRepeating(&PiTerminalUi::OnSessionChanged, weak_factory_.GetWeakPtr()));
  WatchInput();
  ScheduleDraw();
  return true;
}

void PiTerminalUi::Leave() {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  if (!active_) return;
  // The session may be gone already (this is destroyed after it): it is not touched, and
  // its change callback stops by itself, as it holds a weak pointer.
  active_ = false;
  session_ = nullptr;
  CloseMenu();
  for (base::OneShotTimer* timer : {&flush_timer_, &draw_timer_, &resize_timer_,
                                    &question_timer_, &resume_timer_, &notice_timer_})
    timer->Stop();
  work_timer_.Stop();
  watcher_.reset();
  pending_answer_.Reset();
  if (suspended_) sigaction(SIGTSTP, &previous_tstp_, nullptr);
  suspended_ = false;
  WriteAll(out_, screen_->Leave());
  mode_.Leave();
}

void PiTerminalUi::WatchInput() {
  watcher_ = base::FileDescriptorWatcher::WatchReadable(
      in_, base::BindRepeating(&PiTerminalUi::OnReadable, base::Unretained(this)));
}

// ---------------------------------------------------------------------------------------
// Input

void PiTerminalUi::OnReadable() {
  char buffer[4096];
  // One read per readiness, and the descriptor stays blocking: the shell shares it.
  const ssize_t n = read(in_, buffer, sizeof(buffer));
  if (n < 0 && (errno == EINTR || errno == EAGAIN)) return;
  if (n <= 0) {
    OnInputClosed();
    return;
  }
  HandleKeys(decoder_.Feed(std::string_view(buffer, static_cast<size_t>(n))));
  ArmFlushTimer();
}

void PiTerminalUi::OnInputClosed() {
  // Nobody to answer: never consent. Stop reading, or the loop would spin on the end.
  watcher_.reset();
  quitting_ = true;
  session_->Cancel();
}

void PiTerminalUi::ArmFlushTimer() {
  if (!active_) return;
  switch (decoder_.pending()) {
    case terminal::KeyDecoder::Pending::kNone:
      flush_timer_.Stop();
      break;
    case terminal::KeyDecoder::Pending::kEscape:
      flush_timer_.Start(FROM_HERE, kEscapeSilence,
                         base::BindOnce(&PiTerminalUi::OnFlushTimer, base::Unretained(this)));
      break;
    case terminal::KeyDecoder::Pending::kSequence:
      flush_timer_.Start(FROM_HERE, kSequenceSilence,
                         base::BindOnce(&PiTerminalUi::OnFlushTimer, base::Unretained(this)));
      break;
  }
}

void PiTerminalUi::OnFlushTimer() {
  HandleKeys(decoder_.Flush());
  ArmFlushTimer();
}

void PiTerminalUi::HandleKeys(const std::vector<Key>& keys) {
  for (const Key& key : keys) {
    if (!active_ || quitting_ || suspended_) return;
    // A question about a message has taken the queue back before the next key does
    // anything: an Enter must not send what is only in the queue.
    ReclaimPendingQueue();
    HandleKey(key);
  }
}

void PiTerminalUi::HandleKey(const Key& key) {
  using Code = Key::Code;
  if (key.code == Code::kKittyReply) {
    kitty_reply_seen_ = true;
    return;
  }
  if (key.code == Code::kDeviceAttributes) {
    // The terminal answers in order: without a Kitty reply before this one it has none.
    if (!kitty_reply_seen_) mode_.UseModifyOtherKeys();
    mode_.SetRepliesComplete();
    return;
  }
  last_key_ = base::TimeTicks::Now();
  switch (key.code) {
    case Code::kEscape:  // also Alt+Esc: Esc pressed twice fast
      OnEscape();
      break;
    case Code::kTab:
      OnTab();
      break;
    case Code::kEnter:
      OnEnter(key);
      break;
    case Code::kUp:
    case Code::kDown:
      if (key.alt) {
        CloseMenu();
        if (key.code == Code::kUp) ReclaimQueue();
      } else if (!answering_ && MenuShowing() && menu_loaded_ && menu_.open()) {
        menu_.Move(key.code == Code::kUp ? -1 : 1);
      } else {
        EditBox(key);
      }
      break;
    case Code::kControl:
      if (key.text == "c") {
        OnControlC();
      } else if (key.text == "d" && box().empty()) {
        Quit();
      } else if (key.text == "z") {
        CloseMenu();
        Suspend();
      } else {
        EditBox(key);
      }
      break;
    default:
      EditBox(key);
      break;
  }
  if (!active_) return;
  // Any change of the text forgets that it was refused.
  if (!refused_text_.empty() && message_.text() != refused_text_) ForgetRefusal();
  RestartQuestionTimer();
  ScheduleDraw();
}

void PiTerminalUi::OnEscape() {
  // Only the menu, when there is one: the agent is stopped by the next Esc.
  if (!answering_ && MenuShowing()) {
    CloseMenu();
    return;
  }
  if (session_->busy()) StopAgent();
}

void PiTerminalUi::OnTab() {
  // The menu has Tab while it is on the screen; it never puts the text aside for a question.
  if (!answering_ && MenuShowing()) {
    MenuTab();
    return;
  }
  if (!QuestionOpen() || question_ == Waiting::kMessage || answering_) return;
  CloseMenu();
  answering_ = true;
  tab_pressed_ = base::TimeTicks::Now();
  question_timer_.Stop();
}

void PiTerminalUi::OnControlC() {
  CloseMenu();
  const base::TimeTicks now = base::TimeTicks::Now();
  const bool twice = !last_control_c_.is_null() && now - last_control_c_ < kDoubleControlC;
  last_control_c_ = now;
  if (!box().empty()) {
    box().Clear();
  } else if (twice) {
    Quit();
  } else if (session_->busy()) {
    StopAgent();
  } else {
    ShowNotice("Press Ctrl+C again to quit", kDoubleControlC);
  }
}

void PiTerminalUi::ShowNotice(const std::string& text, base::TimeDelta duration) {
  // One timer: starting it again drops the one of the notice that this replaces.
  notice_ = text;
  notice_timer_.Start(FROM_HERE, duration,
                      base::BindOnce(
                          [](PiTerminalUi* self) {
                            self->notice_.clear();
                            self->ScheduleDraw();
                          },
                          base::Unretained(this)));
  ScheduleDraw();
}

void PiTerminalUi::ForgetRefusal() {
  if (!refusal_notice_.empty() && notice_ == refusal_notice_) {
    notice_.clear();
    notice_timer_.Stop();
  }
  refused_text_.clear();
  refusal_notice_.clear();
}

void PiTerminalUi::OnEnter(const Key& key) {
  if (key.shift) {
    EditBox(key);
    return;
  }
  if (!answering_) {
    const pi::Session::Delivery delivery =
        key.alt ? pi::Session::Delivery::kFollowUp : pi::Session::Delivery::kSteer;
    if (MenuShowing()) MenuEnter(delivery);
    else SubmitMessage(delivery);
    return;
  }
  // Nothing typed: this is the approval, if it came alone and plain. Not right after Tab:
  // who typed Tab to complete a word and then Enter has not seen the question.
  if (answer_.empty()) {
    const bool seen = tab_pressed_.is_null() ||
                      base::TimeTicks::Now() - tab_pressed_ >= kQuestionQuiet;
    if (key.alone && !key.alt && seen) Reply(std::string());
    return;
  }
  SubmitAnswer();
}

void PiTerminalUi::SubmitAnswer() {
  const std::string text = answer_.text();
  // Blank text must not turn into an empty answer, which approves.
  if (base::TrimWhitespaceASCII(text, base::TRIM_ALL).empty()) return;
  Reply(text);
}

void PiTerminalUi::SubmitMessage(pi::Session::Delivery delivery) {
  // The menu is of the text that is sent, or refused with the text staying: not of a new one.
  CloseMenu();
  const std::string text = message_.text();
  const std::string trimmed(base::TrimWhitespaceASCII(text, base::TRIM_ALL));
  if (trimmed.empty()) return;
  if (trimmed == "/quit") {
    Quit();
    return;
  }
  // A name that is no command may be a path or a typing mistake: say so once. A mark of a
  // paste is no sign of either.
  if (!message_.has_paste()) {
    const std::optional<pi::CommandLine> command = pi::ParseCommand(trimmed);
    if (command && !pi::FindCommand(command->name) && !pi::IsSkillCommand(command->name) &&
        text != refused_text_) {
      ForgetRefusal();
      refused_text_ = text;
      refusal_notice_ = "No command /" + command->name + ". Enter again sends it as a message.";
      ShowNotice(refusal_notice_, kRefusalNotice);
      return;
    }
  }
  ForgetRefusal();
  const Waiting waiting = session_->waiting();
  const bool answers = QuestionOpen() && (waiting == Waiting::kMessage ||
                                          (waiting == Waiting::kApproval &&
                                           (trimmed == "/y" || trimmed == "/c")));
  if (answers) {
    message_.AddHistory(text);
    message_.Clear();
    Reply(waiting == Waiting::kMessage ? text : trimmed);
    return;
  }
  // If the session has ended, or refuses the text, it stays in the box.
  if (!session_->busy() || !session_->Send(text, delivery)) return;
  message_.AddHistory(text);
  message_.Clear();
}

void PiTerminalUi::EditBox(const Key& key) {
  using Code = Key::Code;
  if (answering_) {
    answer_.Handle(key);
    return;
  }
  const bool edits = key.code == Code::kText || key.code == Code::kBackspace ||
                     key.code == Code::kDelete ||
                     (key.code == Code::kControl &&
                      (key.text == "d" || key.text == "k" || key.text == "u" || key.text == "w"));
  if (!edits) {
    // Moving, history, a paste and a new line leave the menu.
    message_.Handle(key);
    CloseMenu();
    return;
  }
  const std::string before = message_.text();
  message_.Handle(key);
  if (message_.text() != before) UpdateMenu();
}

// ---------------------------------------------------------------------------------------
// The menu

PiTerminalUi::MenuContext PiTerminalUi::ContextOf(const std::string& text, std::string* filter) {
  if (text.empty() || text[0] != '/' || text.find('\n') != std::string::npos)
    return MenuContext::kNone;
  size_t end = 1;
  while (end < text.size() && !base::IsAsciiWhitespace(text[end])) ++end;
  if (end == text.size()) {
    *filter = text.substr(1);
    return MenuContext::kName;
  }
  const std::string name = text.substr(1, end - 1);
  const pi::CommandInfo* command = pi::FindCommand(name);
  if (!command || !command->argument_list) return MenuContext::kNone;
  *filter = std::string(base::TrimWhitespaceASCII(text.substr(end), base::TRIM_ALL));
  return name == "resume" ? MenuContext::kResume : MenuContext::kThinking;
}

std::string PiTerminalUi::ArgumentPrefix(MenuContext context) {
  return context == MenuContext::kResume ? "/resume " : "/thinking ";
}

void PiTerminalUi::UpdateMenu() {
  std::string filter;
  MenuContext context = MenuContext::kNone;
  if (active_ && !answering_ && message_.cursor_at_end() && !message_.has_paste())
    context = ContextOf(message_.text(), &filter);
  // A conversation cannot be chosen while the agent works: none is offered.
  if (context == MenuContext::kResume && session_->busy()) context = MenuContext::kNone;
  if (context == MenuContext::kNone) {
    CloseMenu();
    return;
  }
  if (context != menu_context_) {
    CloseMenu();
    menu_context_ = context;
    if (context == MenuContext::kName) LoadEntries(CommandEntries(session_));
    else StartListing(context);
  }
  if (menu_loaded_) menu_.SetFilter(filter);
}

void PiTerminalUi::CloseMenu() {
  // What was asked for the old context is not wanted any more.
  ++menu_generation_;
  menu_.Close();
  menu_context_ = MenuContext::kNone;
  menu_loaded_ = false;
  menu_list_empty_ = false;
}

bool PiTerminalUi::MenuShowing() const {
  return menu_context_ != MenuContext::kNone &&
         (!menu_loaded_ || menu_list_empty_ || menu_.open());
}

void PiTerminalUi::StartListing(MenuContext context) {
  // Once for each time the context is entered, not for each key in it.
  const uint64_t generation = menu_generation_;
  if (context == MenuContext::kResume) {
    session_->ListOthers(base::BindOnce(&PiTerminalUi::OnConversations,
                                        weak_factory_.GetWeakPtr(), generation));
  } else {
    session_->ThinkingLevels(
        base::BindOnce(&PiTerminalUi::OnLevels, weak_factory_.GetWeakPtr(), generation));
  }
}

void PiTerminalUi::LoadEntries(std::vector<terminal::Menu::Entry> entries) {
  std::string filter;
  const MenuContext context = ContextOf(message_.text(), &filter);
  menu_list_empty_ = entries.empty();
  menu_loaded_ = true;
  menu_.Open(std::move(entries), context == menu_context_ ? filter : std::string());
}

void PiTerminalUi::OnConversations(uint64_t generation, std::vector<pi::SessionInfo> sessions) {
  if (!active_ || generation != menu_generation_ || menu_context_ != MenuContext::kResume)
    return;
  std::vector<terminal::Menu::Entry> entries;
  for (const pi::SessionInfo& info : sessions) {
    base::Time::Exploded time;
    info.modified.LocalExplode(&time);
    terminal::Menu::Entry entry;
    entry.value = OneLine(info.id);
    entry.label = base::StringPrintf("%02d-%02d %02d:%02d  ", time.month, time.day_of_month,
                                     time.hour, time.minute) +
                  OneLine(info.title);
    entry.also = entry.value;
    entries.push_back(std::move(entry));
  }
  LoadEntries(std::move(entries));
  ScheduleDraw();
}

void PiTerminalUi::OnLevels(uint64_t generation, std::vector<std::string> levels) {
  if (!active_ || generation != menu_generation_ || menu_context_ != MenuContext::kThinking)
    return;
  std::vector<terminal::Menu::Entry> entries;
  for (const std::string& level : levels) {
    terminal::Menu::Entry entry;
    entry.value = OneLine(level);
    entry.label = entry.value;
    if (level == session_->thinking()) entry.description = "(now)";
    entries.push_back(std::move(entry));
  }
  LoadEntries(std::move(entries));
  ScheduleDraw();
}

void PiTerminalUi::MenuEnter(pi::Session::Delivery delivery) {
  if (!menu_loaded_) {
    // The list has not come: nothing typed yet is nothing to send; a word is sent as it is.
    std::string filter;
    ContextOf(message_.text(), &filter);
    if (filter.empty()) return;
    SubmitMessage(delivery);
    return;
  }
  if (const terminal::Menu::Entry* entry = menu_.selected()) {
    if (menu_context_ == MenuContext::kName) {
      const pi::CommandInfo* command = pi::FindCommand(entry->value);
      // A command that needs an idle agent is sent as it is while the agent works, so that
      // the user is told, and the text stays.
      if (command && command->argument_list && !(command->idle_only && session_->busy())) {
        message_.SetText("/" + entry->value + " ");
        UpdateMenu();
        return;
      }
      message_.SetText("/" + entry->value);
    } else {
      message_.SetText(ArgumentPrefix(menu_context_) + entry->value);
    }
  }
  SubmitMessage(delivery);
}

void PiTerminalUi::MenuTab() {
  const terminal::Menu::Entry* entry = menu_loaded_ ? menu_.selected() : nullptr;
  if (!entry) return;
  if (menu_context_ == MenuContext::kName) {
    const pi::CommandInfo* command = pi::FindCommand(entry->value);
    const bool takes_argument = (command && *command->hint) || pi::IsSkillCommand(entry->value);
    message_.SetText("/" + entry->value + (takes_argument ? " " : ""));
  } else {
    message_.SetText(ArgumentPrefix(menu_context_) + entry->value);
  }
  UpdateMenu();
}

std::vector<std::string> PiTerminalUi::MenuRows() const {
  if (!MenuShowing()) return {};
  if (!menu_loaded_) {
    return {style_.Dim(menu_context_ == MenuContext::kResume ? "    Looking for conversations..."
                                                             : "    Asking the server...")};
  }
  if (menu_list_empty_) return {style_.Dim("    No other conversation here.")};
  // What the window leaves after the box and the status lines.
  return menu_.Rows(style_, std::max(rows_ - kRowsBesideMenu, 2));
}

void PiTerminalUi::SyncStore() {
  const std::string store = session_->store() ? session_->store()->id() : std::string();
  if (store == store_seen_) return;
  // Another conversation: the size of the context is known by the count of messages only.
  store_seen_ = store;
  context_known_ = false;
  RememberUserMessages();
}

// ---------------------------------------------------------------------------------------
// Questions and the session

void PiTerminalUi::Ask(const std::string& prompt, Answer answer) {
  if (!active_) {
    // Nobody to ask: no answer, which is never consent.
    base::SingleThreadTaskRunner::GetCurrentDefault()->PostTask(
        FROM_HERE, base::BindOnce(std::move(answer), std::nullopt));
    return;
  }
  ForgetQuestion();
  pending_answer_ = std::move(answer);
  question_ = session_->waiting();
  if (question_ == Waiting::kNothing) question_ = Waiting::kMessage;
  if (question_ == Waiting::kMessage) {
    reclaim_pending_ = true;
    // Not from here: the session is in the middle of asking.
    base::SingleThreadTaskRunner::GetCurrentDefault()->PostTask(
        FROM_HERE, base::BindOnce(&PiTerminalUi::ReclaimPendingQueue, weak_factory_.GetWeakPtr()));
  } else {
    question_label_ = question_ == Waiting::kApproval
                          ? std::string(kApprovalLabel)
                          : OneLine(std::string(base::TrimWhitespaceASCII(prompt, base::TRIM_ALL)));
    question_since_ = base::TimeTicks::Now();
    question_timer_.Start(FROM_HERE, kQuestionQuiet,
                          base::BindOnce(&PiTerminalUi::OpenQuestionIfQuiet,
                                         base::Unretained(this)));
  }
  ScheduleDraw();
}

void PiTerminalUi::OnSessionChanged() {
  if (!active_) return;
  SyncStore();
  if (menu_context_ == MenuContext::kResume && session_->busy()) CloseMenu();
  // The question was withdrawn (a stop, the end): its answer would be refused.
  if (QuestionOpen() && session_->waiting() == Waiting::kNothing) {
    pending_answer_.Reset();
    ForgetQuestion();
  }
  SyncWorkTimer();
  ScheduleDraw();
}

void PiTerminalUi::ForgetQuestion() {
  question_ = Waiting::kNothing;
  answering_ = false;
  tab_pressed_ = base::TimeTicks();
  answer_.Clear();
  question_timer_.Stop();
}

void PiTerminalUi::Reply(std::optional<std::string> line) {
  if (!QuestionOpen()) return;
  // The state is cleared first: the answer may make the session ask the next question.
  Answer answer = std::move(pending_answer_);
  ForgetQuestion();
  std::move(answer).Run(std::move(line));
}

void PiTerminalUi::RestartQuestionTimer() {
  if (!QuestionOpen() || question_ == Waiting::kMessage || answering_) return;
  question_timer_.Start(FROM_HERE, kQuestionQuiet,
                        base::BindOnce(&PiTerminalUi::OpenQuestionIfQuiet, base::Unretained(this)));
}

void PiTerminalUi::OpenQuestionIfQuiet() {
  if (!active_ || !QuestionOpen() || question_ == Waiting::kMessage || answering_) return;
  if (!message_.empty()) return;  // the user is writing; the next key starts the wait again
  const base::TimeTicks quiet_from = std::max(question_since_, last_key_) + kQuestionQuiet;
  const base::TimeTicks now = base::TimeTicks::Now();
  if (now < quiet_from) {
    question_timer_.Start(FROM_HERE, quiet_from - now,
                          base::BindOnce(&PiTerminalUi::OpenQuestionIfQuiet,
                                         base::Unretained(this)));
    return;
  }
  answering_ = true;
  CloseMenu();
  ScheduleDraw();
}

void PiTerminalUi::Quit() {
  quitting_ = true;
  if (QuestionOpen()) Reply(std::nullopt);
  else session_->Cancel();
}

void PiTerminalUi::StopAgent() {
  session_->Stop();
  ReclaimQueue();
}

void PiTerminalUi::ReclaimQueue() {
  std::vector<std::string> queued = session_->TakeQueued();
  if (queued.empty()) return;
  std::string text = base::JoinString(queued, "\n\n");
  // The command, if it would send the same again: the skill of a message that is not the
  // first stays written out.
  std::string command = pi::CollapseSkillBlock(text);
  if (pi::ExpandSkillCommand(command, session_->skills()) == text) text = std::move(command);
  if (!message_.empty()) text += "\n\n" + message_.text();
  CloseMenu();
  message_.SetText(text);
}

void PiTerminalUi::ReclaimPendingQueue() {
  if (!active_ || !std::exchange(reclaim_pending_, false)) return;
  ReclaimQueue();
}

void PiTerminalUi::RememberUserMessages() {
  std::vector<std::string> texts;
  for (const base::Value& message : session_->agent().messages()) {
    const base::DictValue& dict = message.GetDict();
    const std::string* role = dict.FindString("role");
    const std::string* content = dict.FindString("content");
    if (role && *role == "user" && content) texts.push_back(pi::CollapseSkillBlock(*content));
  }
  const size_t first = texts.size() > kHistoryFromSession ? texts.size() - kHistoryFromSession : 0;
  for (size_t i = first; i < texts.size(); ++i) message_.AddHistory(texts[i]);
}

void PiTerminalUi::SyncWorkTimer() {
  const bool busy = session_->busy();
  if (busy && !work_timer_.IsRunning()) {
    working_since_ = base::TimeTicks::Now();
    work_timer_.Start(FROM_HERE, kWorkInterval,
                      base::BindRepeating(&PiTerminalUi::ScheduleDraw, base::Unretained(this)));
  } else if (!busy && work_timer_.IsRunning()) {
    work_timer_.Stop();
  }
}

// ---------------------------------------------------------------------------------------
// Drawing

void PiTerminalUi::Print(const harness::Display& display) {
  const std::string text = View(display, style_, columns_);
  if (!active_) {
    WriteAll(out_, text);  // after Leave(): the terminal is in its normal state
    return;
  }
  screen_->Append(text);
  ScheduleDraw();
}

void PiTerminalUi::ScheduleDraw() {
  if (!active_ || suspended_ || draw_timer_.IsRunning()) return;
  base::TimeDelta wait;
  if (!last_draw_.is_null())
    wait = std::max(last_draw_ + kDrawInterval - base::TimeTicks::Now(), base::TimeDelta());
  draw_timer_.Start(FROM_HERE, wait, base::BindOnce(&PiTerminalUi::Draw, base::Unretained(this)));
}

void PiTerminalUi::Draw() {
  // While the window changes size the block's height is not known: wait for the end.
  if (!active_ || suspended_ || resize_timer_.IsRunning()) return;
  last_draw_ = base::TimeTicks::Now();
  const std::string bytes = screen_->Draw(BuildBlock());
  if (!bytes.empty()) WriteAll(out_, bytes);
}

int PiTerminalUi::BoxRows() const {
  return std::clamp(std::max(kMinimumBoxRows, rows_ * 3 / 10), 1, std::max(rows_ - 4, 1));
}

std::string PiTerminalUi::WorkingLine() const {
  if (!session_->busy()) return std::string();
  const Waiting waiting = session_->waiting();
  if (waiting == Waiting::kApproval || waiting == Waiting::kLimit) {
    const bool approval = waiting == Waiting::kApproval;
    if (!answering_ && !message_.empty()) {
      return std::string(approval ? "Approval" : "An answer") +
             " needed: send or clear your text, or press Tab to answer now";
    }
    return approval ? "Waiting for your approval" : "Waiting for your answer";
  }
  const int64_t seconds = (base::TimeTicks::Now() - working_since_).InSeconds();
  return std::string(session_->compacting() ? "Compacting " : "Working ") +
         std::to_string(seconds) + " s (Esc to stop)";
}

std::string PiTerminalUi::StatusLine() {
  const pi::SessionStore* store = session_->store();
  const std::string session =
      (store ? " | session " + OneLine(store->id().substr(0, 8)) : " | not saved") + " | ";
  const std::string mode = session_->yolo() ? "yolo" : "confirm";
  const std::string thinking =
      session_->thinking() == "default" ? "" : " | thinking " + OneLine(session_->thinking());
  // A long directory loses its start: the mode must stay on the screen.
  std::string directory = OneLine(info_.directory);
  const int room =
      std::max(columns_ - static_cast<int>(session.size() + mode.size() + thinking.size()), 0);
  if (terminal::ColumnsOf(directory) > room) {
    while (!directory.empty() && terminal::ColumnsOf(directory) > room - 3)
      directory.erase(0, pi::NextCharacterStart(directory, 1));
    directory = "..." + directory;
  }
  return style_.Dim(directory + session) +
         (session_->yolo() ? style_.Paint(mode, terminal::Color::kRed) : style_.Dim(mode)) +
         style_.Dim(thinking);
}

std::string PiTerminalUi::UsageLine() {
  const pi::Agent& agent = session_->agent();
  std::string out = style_.Dim("in " + pi::FormatTokens(agent.prompt_tokens()) + "  out " +
                               pi::FormatTokens(agent.completion_tokens()) + "  ");
  if (agent.cost_reported()) {
    char cost[32];
    std::snprintf(cost, sizeof(cost), "$%.3f", agent.cost());
    out += style_.Dim(std::string(cost) + "  ");
  }
  const int64_t window = agent.config().compaction.context_window;
  if (window > 0) {
    // Counting the history is not cheap: only when it has grown or shrunk.
    const size_t messages = agent.messages().size();
    if (!context_known_ || messages != context_messages_) {
      context_tokens_ = session_->ContextTokens();
      context_messages_ = messages;
      context_known_ = true;
    }
    const double share = 100.0 * static_cast<double>(context_tokens_) / static_cast<double>(window);
    char percent[32];
    std::snprintf(percent, sizeof(percent), "%.1f%%", share);
    out += style_.Dim("context ");
    out += share > 90 ? style_.Paint(percent, terminal::Color::kRed)
           : share > 70 ? style_.Paint(percent, terminal::Color::kYellow)
                        : style_.Dim(percent);
    out += style_.Dim(" of " + pi::FormatTokens(window));
  }
  if (!info_.model.empty()) out += style_.Dim("  " + OneLine(info_.model));
  return out;
}

terminal::LiveScreen::Block PiTerminalUi::BuildBlock() {
  terminal::LiveScreen::Block block;
  const pi::Agent& agent = session_->agent();
  block.rows.emplace_back();  // apart from the conversation
  const auto add_queued = [this, &block](const char* label, const std::string& message) {
    const std::string text = pi::CollapseSkillBlock(message);
    block.rows.push_back(style_.Dim(label + OneLine(text.substr(0, text.find('\n')))));
  };
  for (const std::string& text : agent.steering()) add_queued("Steering: ", text);
  for (const std::string& text : agent.follow_up()) add_queued("Follow-up: ", text);
  if (!agent.steering().empty() || !agent.follow_up().empty())
    block.rows.push_back(style_.Dim("Alt+Up to edit the queued messages"));
  if (!notice_.empty()) block.rows.push_back(style_.Dim(notice_));
  if (const std::string working = WorkingLine(); !working.empty())
    block.rows.push_back(working);
  if (answering_) {
    block.rows.push_back(style_.Paint(question_label_, terminal::Color::kYellow));
  }

  terminal::Editor& editor = box();
  const terminal::Editor::Rows rows = editor.Layout(BoxRows());
  const int first = static_cast<int>(block.rows.size());
  for (size_t i = 0; i < rows.rows.size(); ++i) {
    const char* prompt = i > 0 ? kContinuation : answering_ ? kAnswerPrompt : kBoxPrompt;
    block.rows.push_back(prompt + rows.rows[i]);
  }
  block.cursor_row = first + rows.cursor_row;
  block.cursor_column = kPromptColumns + rows.cursor_column;
  for (std::string& row : MenuRows()) block.rows.push_back(std::move(row));
  block.rows.push_back(StatusLine());
  block.rows.push_back(UsageLine());
  return block;
}

void PiTerminalUi::ScheduleResize() {
  if (!active_ || suspended_) return;
  resize_timer_.Start(FROM_HERE, kResizeQuiet,
                      base::BindOnce(&PiTerminalUi::ApplySize, base::Unretained(this)));
}

void PiTerminalUi::ApplySize() {
  if (!active_ || suspended_) return;
  const winsize size = WindowSize(out_);
  columns_ = size.ws_col;
  rows_ = size.ws_row;
  screen_->Resize(columns_, rows_);
  message_.SetColumns(std::max(columns_ - kPromptColumns, 1));
  answer_.SetColumns(std::max(columns_ - kPromptColumns, 1));
  ScheduleDraw();
}

// ---------------------------------------------------------------------------------------
// Signals, suspending

void PiTerminalUi::OnSignal(int number) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  if (!active_) return;
  switch (number) {
    case SIGWINCH:
      ScheduleResize();
      break;
    case SIGCONT:
      if (suspended_) {
        Resume();
      } else {
        // Stopped and continued by someone else: the terminal may have been changed.
        mode_.Refresh();
        kitty_reply_seen_ = false;
        ScheduleResize();
      }
      break;
    case SIGTSTP:
      Suspend();
      break;
    case SIGINT:  // from outside: like Ctrl+C in an empty box
      if (quitting_) break;
      if (session_->busy()) StopAgent();
      else Quit();
      break;
    default:
      quitting_ = true;
      session_->Cancel();
      break;
  }
}

void PiTerminalUi::Suspend() {
  if (!active_ || suspended_) return;
  suspended_ = true;
  for (base::OneShotTimer* timer : {&flush_timer_, &draw_timer_, &resize_timer_})
    timer->Stop();
  watcher_.reset();
  WriteAll(out_, screen_->Leave());
  mode_.Leave();
  // Stopped for real: the default action, until the shell brings the program back. If the
  // process is not stopped (no job control), the timer takes the terminal again.
  struct sigaction stop = {};
  stop.sa_handler = SIG_DFL;
  sigemptyset(&stop.sa_mask);
  sigaction(SIGTSTP, &stop, &previous_tstp_);
  resume_timer_.Start(FROM_HERE, kResumeFallback,
                      base::BindOnce(&PiTerminalUi::Resume, base::Unretained(this)));
  kill(0, SIGTSTP);
}

void PiTerminalUi::Resume() {
  if (!active_ || !suspended_) return;  // SIGCONT and the timer both come: the first wins
  resume_timer_.Stop();
  // Continued in the background (`bg`): changing the terminal now would stop us again.
  const pid_t foreground = tcgetpgrp(in_);
  if (foreground > 0 && foreground != getpgrp()) {
    resume_timer_.Start(FROM_HERE, kResumeFallback,
                        base::BindOnce(&PiTerminalUi::Resume, base::Unretained(this)));
    return;
  }
  suspended_ = false;
  sigaction(SIGTSTP, &previous_tstp_, nullptr);
  if (!mode_.Enter()) {
    quitting_ = true;
    session_->Cancel();
    return;
  }
  kitty_reply_seen_ = false;
  decoder_ = terminal::KeyDecoder();
  WatchInput();
  ApplySize();  // the window may have changed meanwhile; also draws
}

}  // namespace miniswe::cli
