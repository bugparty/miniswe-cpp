// Copyright 2026 MiniSWE++ contributors
// Use of this source code is governed by a BSD-style license.

/// @file
/// The interactive terminal of the pi harness: owns the terminal, reads the keys, and joins
/// the parts of `terminal/` with a `pi::Session`. The conversation scrolls in the terminal;
/// a small block at the bottom shows the queue, what the agent does, the box where the user
/// types and two status lines. Design: docs/superpowers/specs/2026-12-13-pi-terminal-ui-design.md.

#ifndef MINISWE_CLI_PI_TERMINAL_UI_H_
#define MINISWE_CLI_PI_TERMINAL_UI_H_

#include <signal.h>

#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "base/files/file_descriptor_watcher_posix.h"
#include "base/memory/raw_ptr.h"
#include "base/memory/weak_ptr.h"
#include "base/sequence_checker.h"
#include "base/time/time.h"
#include "base/timer/timer.h"
#include "miniswe/cli/terminal_mode.h"
#include "miniswe/harness/common/user_io.h"
#include "miniswe/harness/pi/session.h"
#include "miniswe/terminal/editor.h"
#include "miniswe/terminal/key_decoder.h"
#include "miniswe/terminal/live_screen.h"
#include "miniswe/terminal/menu.h"
#include "miniswe/terminal/style.h"

namespace miniswe::cli {

class PiTerminalUi {
 public:
  struct Info {
    std::string directory;  ///< as shown, safe for a terminal
    std::string model;
  };

  /// The descriptors must be the same terminal and outlive this. Lives on the sequence of
  /// the event loop that reads |in|; the session must too.
  PiTerminalUi(int in, int out, terminal::Style style, Info info);
  /// Leaves, if that was not done.
  ~PiTerminalUi();
  PiTerminalUi(const PiTerminalUi&) = delete;
  PiTerminalUi& operator=(const PiTerminalUi&) = delete;

  /// For the session. Valid while this lives.
  harness::UserIO io();
  /// Takes the terminal. |session| was made with io(), must outlive Leave() and must not
  /// have run yet. False, with nothing changed, if the terminal cannot be set.
  bool Enter(pi::Session* session);
  /// Gives the terminal back. Call before anything else is printed. Afterwards nothing
  /// uses the session.
  void Leave();
  /// A signal from the signal pipe, on the event loop: SIGWINCH, SIGCONT, SIGTSTP, SIGINT;
  /// every other one ends the conversation.
  void OnSignal(int number);

  /// Both descriptors are terminals, TERM is set and not dumb, and the window is at least
  /// 40 columns by 10 rows.
  static bool IsUsable(int in, int out);

 private:
  using Answer = harness::UserIO::Answer;

  /// What the menu under the box completes: a command's name, or the argument of one.
  enum class MenuContext { kNone, kName, kResume, kThinking };

  // Input.
  void OnReadable();
  void OnInputClosed();
  void HandleKeys(const std::vector<terminal::Key>& keys);
  void HandleKey(const terminal::Key& key);
  void ArmFlushTimer();
  void OnFlushTimer();
  void OnEnter(const terminal::Key& key);
  void OnEscape();
  void OnTab();
  void OnControlC();
  void SubmitMessage(pi::Session::Delivery delivery);
  /// Edits the box with |key|, and keeps the menu in step.
  void EditBox(const terminal::Key& key);
  void SubmitAnswer();
  terminal::Editor& box() { return answering_ ? answer_ : message_; }

  // The menu of commands. It belongs to the message box and never to a question.
  /// Opens, updates or closes the menu after the text of the message box changed.
  void UpdateMenu();
  void CloseMenu();
  /// Whether rows of the menu are on the screen: the keys of the menu are then its own.
  bool MenuShowing() const;
  /// The text that |text| asks the menu for: its context and what filters it.
  static MenuContext ContextOf(const std::string& text, std::string* filter);
  /// The text before the argument that the menu of |context| completes.
  static std::string ArgumentPrefix(MenuContext context);
  void StartListing(MenuContext context);
  void OnConversations(uint64_t generation, std::vector<pi::SessionInfo> sessions);
  void OnLevels(uint64_t generation, std::vector<std::string> levels);
  void LoadEntries(std::vector<terminal::Menu::Entry> entries);
  void MenuEnter(pi::Session::Delivery delivery);
  void MenuTab();
  std::vector<std::string> MenuRows() const;
  /// Shows |text| above the box for a few seconds; a later one replaces it.
  void ShowNotice(const std::string& text, base::TimeDelta duration);
  void ForgetRefusal();
  /// The history changed with the store: what depends on the old one is forgotten.
  void SyncStore();

  // Questions and the session.
  void Ask(const std::string& prompt, Answer answer);
  void OnSessionChanged();
  /// Gives the answer to the open question; nullopt ends the conversation.
  void Reply(std::optional<std::string> line);
  /// Forgets the question that is open, and the text of its answer.
  void ForgetQuestion();
  /// Turns the box into the question if all three conditions hold.
  void OpenQuestionIfQuiet();
  void RestartQuestionTimer();
  void Quit();
  void StopAgent();
  /// Takes the queued messages back into the box, before its text.
  void ReclaimQueue();
  void ReclaimPendingQueue();
  void RememberUserMessages();
  bool QuestionOpen() const { return !pending_answer_.is_null(); }

  // Drawing.
  void Print(const harness::Display& display);
  void ScheduleDraw();
  void Draw();
  terminal::LiveScreen::Block BuildBlock();
  std::string WorkingLine() const;
  std::string StatusLine();
  std::string UsageLine();
  void SyncWorkTimer();
  void ScheduleResize();
  void ApplySize();
  int BoxRows() const;

  // The terminal.
  void Suspend();
  void Resume();
  void WatchInput();

  const int in_;
  const int out_;
  const terminal::Style style_;
  const Info info_;
  TerminalMode mode_;
  raw_ptr<pi::Session> session_ = nullptr;
  bool active_ = false;
  bool suspended_ = false;
  bool quitting_ = false;
  int columns_ = 80;
  int rows_ = 24;

  terminal::KeyDecoder decoder_;
  terminal::Editor message_;
  terminal::Editor answer_;
  std::unique_ptr<terminal::LiveScreen> screen_;
  std::unique_ptr<base::FileDescriptorWatcher::Controller> watcher_;
  bool kitty_reply_seen_ = false;

  Answer pending_answer_;       ///< of the question that is open
  pi::Session::Waiting question_ = pi::Session::Waiting::kNothing;
  std::string question_label_;  ///< what the box shows above itself when it is the question
  bool answering_ = false;      ///< the box is the question
  bool reclaim_pending_ = false;  ///< a message is asked for: the queue goes into the box
  base::TimeTicks question_since_;
  base::TimeTicks tab_pressed_;   ///< when Tab made the box the question
  base::TimeTicks last_key_;
  base::TimeTicks last_control_c_;

  base::TimeTicks last_draw_;
  base::TimeTicks working_since_;
  size_t context_messages_ = 0;  ///< the count of messages that |context_tokens_| is for
  int64_t context_tokens_ = 0;
  bool context_known_ = false;

  base::OneShotTimer flush_timer_;
  base::OneShotTimer draw_timer_;
  base::OneShotTimer resize_timer_;
  base::OneShotTimer question_timer_;
  base::OneShotTimer resume_timer_;
  base::OneShotTimer notice_timer_;
  base::RepeatingTimer work_timer_;
  std::string notice_;  ///< a short hint under the queue, until |notice_timer_| ends it
  std::string refused_text_;   ///< the text that a notice about a mistyped command was for
  std::string refusal_notice_;  ///< that notice, which Enter again ends

  terminal::Menu menu_;
  MenuContext menu_context_ = MenuContext::kNone;
  bool menu_loaded_ = false;     ///< the entries are there (always, for a name)
  bool menu_list_empty_ = false;  ///< the list that came had no entry
  uint64_t menu_generation_ = 0;  ///< changes with each context: older answers are dropped
  std::string store_seen_;        ///< the id of the conversation at the last look
  struct sigaction previous_tstp_ = {};

  SEQUENCE_CHECKER(sequence_checker_);
  base::WeakPtrFactory<PiTerminalUi> weak_factory_{this};
};

}  // namespace miniswe::cli

#endif  // MINISWE_CLI_PI_TERMINAL_UI_H_
