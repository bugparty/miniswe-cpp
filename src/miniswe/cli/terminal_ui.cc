// Copyright 2026 MiniSWE++ contributors
// Use of this source code is governed by a BSD-style license.

#include "miniswe/cli/terminal_ui.h"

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
#include "base/task/single_thread_task_runner.h"
#include "miniswe/cli/view.h"
#include "miniswe/pi/tools/truncate.h"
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
constexpr size_t kHistoryFromSession = 100;
constexpr int kMinimumBoxRows = 5;

constexpr char kApprovalLabel[] =
    "Run it? Enter = yes, text = no and why, Esc = stop, /y = stop asking";
constexpr char kBoxPrompt[] = "> ";
constexpr char kAnswerPrompt[] = "? ";
constexpr char kContinuation[] = "  ";
constexpr int kPromptColumns = 2;

/// Text of the session or the user for the block: no control characters, no line end.
std::string OneLine(const std::string& text) {
  std::string out = agent::SanitizeForTerminal(text);
  std::replace(out.begin(), out.end(), '\n', ' ');
  std::replace(out.begin(), out.end(), '\t', ' ');
  return out;
}

/// As pi prints token counts: 123, 1.2k, 12k, 1.2M, 12M.
std::string FormatTokens(int64_t count) {
  char text[32];
  if (count < 1000) {
    std::snprintf(text, sizeof(text), "%lld", static_cast<long long>(count));
  } else if (count < 10000) {
    std::snprintf(text, sizeof(text), "%.1fk", static_cast<double>(count) / 1000);
  } else if (count < 1000000) {
    std::snprintf(text, sizeof(text), "%lldk", static_cast<long long>((count + 500) / 1000));
  } else if (count < 10000000) {
    std::snprintf(text, sizeof(text), "%.1fM", static_cast<double>(count) / 1000000);
  } else {
    std::snprintf(text, sizeof(text), "%lldM", static_cast<long long>((count + 500000) / 1000000));
  }
  return text;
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

TerminalUi::TerminalUi(int in, int out, terminal::Style style, Info info)
    : in_(in), out_(out), style_(style), info_(std::move(info)), mode_(in, out) {}

TerminalUi::~TerminalUi() {
  Leave();
}

bool TerminalUi::IsUsable(int in, int out) {
  if (!isatty(in) || !isatty(out)) return false;
  const char* term = std::getenv("TERM");
  if (!term || !*term || std::strcmp(term, "dumb") == 0) return false;
  winsize size = {};
  return ioctl(out, TIOCGWINSZ, &size) == 0 && size.ws_col >= 40 && size.ws_row >= 10;
}

agent::UserIO TerminalUi::io() {
  agent::UserIO io;
  io.ask = base::BindRepeating(&TerminalUi::Ask, weak_factory_.GetWeakPtr());
  io.print = base::BindRepeating(&TerminalUi::Print, weak_factory_.GetWeakPtr());
  return io;
}

bool TerminalUi::Enter(pi::Session* session) {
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
  RememberUserMessages();
  session->SetChangeCallback(
      base::BindRepeating(&TerminalUi::OnSessionChanged, weak_factory_.GetWeakPtr()));
  WatchInput();
  ScheduleDraw();
  return true;
}

void TerminalUi::Leave() {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  if (!active_) return;
  // The session may be gone already (this is destroyed after it): it is not touched, and
  // its change callback stops by itself, as it holds a weak pointer.
  active_ = false;
  session_ = nullptr;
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

void TerminalUi::WatchInput() {
  watcher_ = base::FileDescriptorWatcher::WatchReadable(
      in_, base::BindRepeating(&TerminalUi::OnReadable, base::Unretained(this)));
}

// ---------------------------------------------------------------------------------------
// Input

void TerminalUi::OnReadable() {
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

void TerminalUi::OnInputClosed() {
  // Nobody to answer: never consent. Stop reading, or the loop would spin on the end.
  watcher_.reset();
  quitting_ = true;
  session_->Cancel();
}

void TerminalUi::ArmFlushTimer() {
  if (!active_) return;
  switch (decoder_.pending()) {
    case terminal::KeyDecoder::Pending::kNone:
      flush_timer_.Stop();
      break;
    case terminal::KeyDecoder::Pending::kEscape:
      flush_timer_.Start(FROM_HERE, kEscapeSilence,
                         base::BindOnce(&TerminalUi::OnFlushTimer, base::Unretained(this)));
      break;
    case terminal::KeyDecoder::Pending::kSequence:
      flush_timer_.Start(FROM_HERE, kSequenceSilence,
                         base::BindOnce(&TerminalUi::OnFlushTimer, base::Unretained(this)));
      break;
  }
}

void TerminalUi::OnFlushTimer() {
  HandleKeys(decoder_.Flush());
  ArmFlushTimer();
}

void TerminalUi::HandleKeys(const std::vector<Key>& keys) {
  for (const Key& key : keys) {
    if (!active_ || quitting_ || suspended_) return;
    // A question about a message has taken the queue back before the next key does
    // anything: an Enter must not send what is only in the queue.
    ReclaimPendingQueue();
    HandleKey(key);
  }
}

void TerminalUi::HandleKey(const Key& key) {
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
      if (key.alt) ReclaimQueue();
      else box().Handle(key);
      break;
    case Code::kControl:
      if (key.text == "c") OnControlC();
      else if (key.text == "d" && box().empty()) Quit();
      else if (key.text == "z") Suspend();
      else box().Handle(key);
      break;
    default:
      box().Handle(key);
      break;
  }
  if (!active_) return;
  RestartQuestionTimer();
  ScheduleDraw();
}

void TerminalUi::OnEscape() {
  if (session_->busy()) StopAgent();
}

void TerminalUi::OnTab() {
  if (!QuestionOpen() || question_ == Waiting::kMessage || answering_) return;
  answering_ = true;
  tab_pressed_ = base::TimeTicks::Now();
  question_timer_.Stop();
}

void TerminalUi::OnControlC() {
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
    notice_ = "Press Ctrl+C again to quit";
    notice_timer_.Start(FROM_HERE, kDoubleControlC,
                        base::BindOnce(
                            [](TerminalUi* self) {
                              self->notice_.clear();
                              self->ScheduleDraw();
                            },
                            base::Unretained(this)));
  }
}

void TerminalUi::OnEnter(const Key& key) {
  if (key.shift) {
    box().Handle(key);
    return;
  }
  if (!answering_) {
    SubmitMessage(key.alt ? pi::Session::Delivery::kFollowUp : pi::Session::Delivery::kSteer);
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

void TerminalUi::SubmitAnswer() {
  const std::string text = answer_.text();
  // Blank text must not turn into an empty answer, which approves.
  if (base::TrimWhitespaceASCII(text, base::TRIM_ALL).empty()) return;
  Reply(text);
}

void TerminalUi::SubmitMessage(pi::Session::Delivery delivery) {
  const std::string text = message_.text();
  const std::string trimmed(base::TrimWhitespaceASCII(text, base::TRIM_ALL));
  if (trimmed.empty()) return;
  if (trimmed == "/quit") {
    Quit();
    return;
  }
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

// ---------------------------------------------------------------------------------------
// Questions and the session

void TerminalUi::Ask(const std::string& prompt, Answer answer) {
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
        FROM_HERE, base::BindOnce(&TerminalUi::ReclaimPendingQueue, weak_factory_.GetWeakPtr()));
  } else {
    question_label_ = question_ == Waiting::kApproval
                          ? std::string(kApprovalLabel)
                          : OneLine(std::string(base::TrimWhitespaceASCII(prompt, base::TRIM_ALL)));
    question_since_ = base::TimeTicks::Now();
    question_timer_.Start(FROM_HERE, kQuestionQuiet,
                          base::BindOnce(&TerminalUi::OpenQuestionIfQuiet,
                                         base::Unretained(this)));
  }
  ScheduleDraw();
}

void TerminalUi::OnSessionChanged() {
  if (!active_) return;
  // The question was withdrawn (a stop, the end): its answer would be refused.
  if (QuestionOpen() && session_->waiting() == Waiting::kNothing) {
    pending_answer_.Reset();
    ForgetQuestion();
  }
  SyncWorkTimer();
  ScheduleDraw();
}

void TerminalUi::ForgetQuestion() {
  question_ = Waiting::kNothing;
  answering_ = false;
  tab_pressed_ = base::TimeTicks();
  answer_.Clear();
  question_timer_.Stop();
}

void TerminalUi::Reply(std::optional<std::string> line) {
  if (!QuestionOpen()) return;
  // The state is cleared first: the answer may make the session ask the next question.
  Answer answer = std::move(pending_answer_);
  ForgetQuestion();
  std::move(answer).Run(std::move(line));
}

void TerminalUi::RestartQuestionTimer() {
  if (!QuestionOpen() || question_ == Waiting::kMessage || answering_) return;
  question_timer_.Start(FROM_HERE, kQuestionQuiet,
                        base::BindOnce(&TerminalUi::OpenQuestionIfQuiet, base::Unretained(this)));
}

void TerminalUi::OpenQuestionIfQuiet() {
  if (!active_ || !QuestionOpen() || question_ == Waiting::kMessage || answering_) return;
  if (!message_.empty()) return;  // the user is writing; the next key starts the wait again
  const base::TimeTicks quiet_from = std::max(question_since_, last_key_) + kQuestionQuiet;
  const base::TimeTicks now = base::TimeTicks::Now();
  if (now < quiet_from) {
    question_timer_.Start(FROM_HERE, quiet_from - now,
                          base::BindOnce(&TerminalUi::OpenQuestionIfQuiet,
                                         base::Unretained(this)));
    return;
  }
  answering_ = true;
  ScheduleDraw();
}

void TerminalUi::Quit() {
  quitting_ = true;
  if (QuestionOpen()) Reply(std::nullopt);
  else session_->Cancel();
}

void TerminalUi::StopAgent() {
  session_->Stop();
  ReclaimQueue();
}

void TerminalUi::ReclaimQueue() {
  std::vector<std::string> queued = session_->TakeQueued();
  if (queued.empty()) return;
  std::string text = base::JoinString(queued, "\n\n");
  if (!message_.empty()) text += "\n\n" + message_.text();
  message_.SetText(text);
}

void TerminalUi::ReclaimPendingQueue() {
  if (!active_ || !std::exchange(reclaim_pending_, false)) return;
  ReclaimQueue();
}

void TerminalUi::RememberUserMessages() {
  std::vector<std::string> texts;
  for (const base::Value& message : session_->agent().messages()) {
    const base::DictValue& dict = message.GetDict();
    const std::string* role = dict.FindString("role");
    const std::string* content = dict.FindString("content");
    if (role && *role == "user" && content) texts.push_back(*content);
  }
  const size_t first = texts.size() > kHistoryFromSession ? texts.size() - kHistoryFromSession : 0;
  for (size_t i = first; i < texts.size(); ++i) message_.AddHistory(texts[i]);
}

void TerminalUi::SyncWorkTimer() {
  const bool busy = session_->busy();
  if (busy && !work_timer_.IsRunning()) {
    working_since_ = base::TimeTicks::Now();
    work_timer_.Start(FROM_HERE, kWorkInterval,
                      base::BindRepeating(&TerminalUi::ScheduleDraw, base::Unretained(this)));
  } else if (!busy && work_timer_.IsRunning()) {
    work_timer_.Stop();
  }
}

// ---------------------------------------------------------------------------------------
// Drawing

void TerminalUi::Print(const agent::Display& display) {
  const std::string text = View(display, style_, columns_);
  if (!active_) {
    WriteAll(out_, text);  // after Leave(): the terminal is in its normal state
    return;
  }
  screen_->Append(text);
  ScheduleDraw();
}

void TerminalUi::ScheduleDraw() {
  if (!active_ || suspended_ || draw_timer_.IsRunning()) return;
  base::TimeDelta wait;
  if (!last_draw_.is_null())
    wait = std::max(last_draw_ + kDrawInterval - base::TimeTicks::Now(), base::TimeDelta());
  draw_timer_.Start(FROM_HERE, wait, base::BindOnce(&TerminalUi::Draw, base::Unretained(this)));
}

void TerminalUi::Draw() {
  // While the window changes size the block's height is not known: wait for the end.
  if (!active_ || suspended_ || resize_timer_.IsRunning()) return;
  last_draw_ = base::TimeTicks::Now();
  const std::string bytes = screen_->Draw(BuildBlock());
  if (!bytes.empty()) WriteAll(out_, bytes);
}

int TerminalUi::BoxRows() const {
  return std::clamp(std::max(kMinimumBoxRows, rows_ * 3 / 10), 1, std::max(rows_ - 4, 1));
}

std::string TerminalUi::WorkingLine() const {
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

std::string TerminalUi::StatusLine() {
  const pi::SessionStore* store = session_->store();
  const std::string session =
      (store ? " | session " + OneLine(store->id().substr(0, 8)) : " | not saved") + " | ";
  const std::string mode = session_->yolo() ? "yolo" : "confirm";
  // A long directory loses its start: the mode must stay on the screen.
  std::string directory = OneLine(info_.directory);
  const int room = std::max(columns_ - static_cast<int>(session.size() + mode.size()), 0);
  if (terminal::ColumnsOf(directory) > room) {
    while (!directory.empty() && terminal::ColumnsOf(directory) > room - 3)
      directory.erase(0, pi::NextCharacterStart(directory, 1));
    directory = "..." + directory;
  }
  return style_.Dim(directory + session) +
         (session_->yolo() ? style_.Paint(mode, terminal::Color::kRed) : style_.Dim(mode));
}

std::string TerminalUi::UsageLine() {
  const pi::Agent& agent = session_->agent();
  std::string out = style_.Dim("in " + FormatTokens(agent.prompt_tokens()) + "  out " +
                               FormatTokens(agent.completion_tokens()) + "  ");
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
    out += style_.Dim(" of " + FormatTokens(window));
  }
  if (!info_.model.empty()) out += style_.Dim("  " + OneLine(info_.model));
  return out;
}

terminal::LiveScreen::Block TerminalUi::BuildBlock() {
  terminal::LiveScreen::Block block;
  const pi::Agent& agent = session_->agent();
  block.rows.emplace_back();  // apart from the conversation
  for (const std::string& text : agent.steering())
    block.rows.push_back(style_.Dim("Steering: " + OneLine(text.substr(0, text.find('\n')))));
  for (const std::string& text : agent.follow_up())
    block.rows.push_back(style_.Dim("Follow-up: " + OneLine(text.substr(0, text.find('\n')))));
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
  block.rows.push_back(StatusLine());
  block.rows.push_back(UsageLine());
  return block;
}

void TerminalUi::ScheduleResize() {
  if (!active_ || suspended_) return;
  resize_timer_.Start(FROM_HERE, kResizeQuiet,
                      base::BindOnce(&TerminalUi::ApplySize, base::Unretained(this)));
}

void TerminalUi::ApplySize() {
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

void TerminalUi::OnSignal(int number) {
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

void TerminalUi::Suspend() {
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
                      base::BindOnce(&TerminalUi::Resume, base::Unretained(this)));
  kill(0, SIGTSTP);
}

void TerminalUi::Resume() {
  if (!active_ || !suspended_) return;  // SIGCONT and the timer both come: the first wins
  resume_timer_.Stop();
  // Continued in the background (`bg`): changing the terminal now would stop us again.
  const pid_t foreground = tcgetpgrp(in_);
  if (foreground > 0 && foreground != getpgrp()) {
    resume_timer_.Start(FROM_HERE, kResumeFallback,
                        base::BindOnce(&TerminalUi::Resume, base::Unretained(this)));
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
