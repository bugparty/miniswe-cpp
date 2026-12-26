// Copyright 2026 MiniSWE++ contributors
// Use of this source code is governed by a BSD-style license.

/// @file
/// miniswe: the coding agent. A minimal command line around InteractiveAgent and the
/// session of the pi port.
///
/// Commands run on this machine with your permissions. This is not a sandbox.

#include <fcntl.h>
#include <signal.h>
#include <termios.h>
#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <memory>
#include <algorithm>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "base/at_exit.h"
#include "base/command_line.h"
#include "base/feature_list.h"
#include "base/files/file_descriptor_watcher_posix.h"
#include "base/files/file_util.h"
#include "base/functional/bind.h"
#include "base/memory/raw_ptr.h"
#include "base/run_loop.h"
#include "base/strings/string_number_conversions.h"
#include "base/strings/string_util.h"
#include "base/strings/stringprintf.h"
#include "base/task/single_thread_task_executor.h"
#include "base/task/thread_pool.h"
#include "base/task/thread_pool/thread_pool_instance.h"
#include "foundation/allocator/foundation_allocator.h"
#include "miniswe/cli/dotenv.h"
#include "miniswe/cli/line_editor.h"
#include "miniswe/cli/pi_acp.h"
#include "miniswe/cli/pi_terminal_ui.h"
#include "miniswe/cli/view.h"
#include "miniswe/environment/local/local_environment.h"
#include "miniswe/harness/common/sanitize.h"
#include "miniswe/harness/common/user_io.h"
#include "miniswe/harness/mini/interactive_agent.h"
#include "miniswe/harness/pi/commands.h"
#include "miniswe/harness/pi/session.h"
#include "miniswe/harness/pi/session_store.h"
#include "miniswe/harness/pi/skills.h"
#include "miniswe/harness/pi/tools/truncate.h"

namespace {

using namespace miniswe;

int g_signal_pipe[2] = {-1, -1};
void OnSignal(int number) {
  const int saved = errno;
  const char byte = static_cast<char>(number);
  const ssize_t ignored = write(g_signal_pipe[1], &byte, 1);
  (void)ignored;
  errno = saved;
}

/// What `initialize` tells the client.
constexpr char kVersion[] = "0.1.1";

const char kUsage[] =
    "Usage: miniswe --model=NAME --base-url=URL [--task=TEXT] [options]\n"
    "  --harness=mini|pi       which agent (default mini: the mini-SWE-agent port)\n"
    "  --no-context-files      pi: do not read AGENTS.md and CLAUDE.md files\n"
    "  --skill=PATH            pi: also load this skill file or directory; may be repeated\n"
    "  --no-skills             pi: do not look for skills, except those named by --skill\n"
    "  --context-window=N      pi: the model's context window in tokens (default: what\n"
    "                          the server says, else 128000; or MINISWE_CONTEXT_WINDOW)\n"
    "  --no-compaction         pi: do not summarize old messages when the window fills up\n"
    "  --thinking=LEVEL        pi: how much the model thinks (or MINISWE_THINKING): default\n"
    "                          (send nothing; the server decides), off, minimal, low, medium,\n"
    "                          high, xhigh or max. Which of them a server takes is asked when\n"
    "                          /thinking is used\n"
    "  --continue              pi: continue the latest session of the working directory\n"
    "  --resume                pi: choose one of its latest sessions (needs a terminal)\n"
    "  --session=ID            pi: continue the session with this id or the start of it, in\n"
    "                          the directory it was held in (not with --cwd)\n"
    "  --acp                   pi: be an Agent Client Protocol (v2) agent on stdin and\n"
    "                          stdout: the client creates the sessions (not with --task,\n"
    "                          --plain, --continue, --resume or --session)\n"
    "  --plain                 pi: ask for each message line by line, even in a terminal\n"
    "                          (the default there is a block at the bottom where you can\n"
    "                          type while the agent works). Also for screen readers\n"
    "  --no-session            pi: do not save the conversation. Otherwise it is saved in\n"
    "                          ~/.config/miniswe/sessions, with the commands, their output\n"
    "                          and the files that were read; delete the files to forget it\n"
    "  --model=NAME            model name (or MINISWE_MODEL)\n"
    "  --base-url=URL          OpenAI-compatible endpoint (or MINISWE_BASE_URL)\n"
    "  --api-key-env=NAME      variable holding the key (default OPENROUTER_API_KEY)\n"
    "  --no-auth               endpoint needs no key\n"
    "  --env-file=FILE         read variables from FILE (~/.config/miniswe/.env is\n"
    "                          always read; ./.env is not)\n"
    "  --task=TEXT             the task; asked for if absent and stdin is a terminal\n"
    "  --mode=confirm|yolo|human   default confirm: you approve every command\n"
    "  --yolo                  same as --mode=yolo: run model commands unasked\n"
    "  --exit-immediately      do not ask before ending when the agent submits\n"
    "  --cwd=DIR               working directory (default: current)\n"
    "  --timeout=SECONDS       per command (default 30; pi: none)\n"
    "  --step-limit=N          model calls (default 0 = none)\n"
    "  --cost-limit=USD        provider-reported cost (default 3; 0 = none)\n"
    "  --wall-time-limit=SECONDS\n"
    "  --output=FILE           trajectory (default ~/.config/miniswe/last_run.traj.json)\n"
    "Commands run with your permissions: this is NOT a sandbox.\n"
    "Prompts: Enter confirms, text rejects with a comment, /h /y /c /u change modes.\n"
    "Ctrl+C interrupts the model or the command; at a prompt it quits.\n"
    "pi: the tools are read, bash, edit and write; only reading inside the working\n"
    "directory runs unasked. There is no human mode. With --plain, a pipe, TERM=dumb or\n"
    "--exit-immediately: after an answer, type the next message (Enter quits);\n"
    "/compact [focus] at the > prompt summarizes older messages; /new starts another\n"
    "conversation; /resume [id] continues another saved one (alone it lists them);\n"
    "/session shows where this one is saved and how large it is; /thinking [level] shows\n"
    "or sets how much the model thinks; /skill:name [text] sends that skill's instructions.\n"
    "pi in a terminal (needs 40 x 10): type at any time. Enter sends, and steers the agent\n"
    "while it works; Alt+Enter sends a follow-up; Alt+Up takes queued messages back;\n"
    "Shift+Enter or Ctrl+J: new line; Esc stops the agent; Ctrl+C clears the box, then\n"
    "stops the agent, twice quits; Ctrl+D or /quit quits; Ctrl+Z suspends. At a question\n"
    "Enter approves only when nothing is typed and after a short wait; text rejects.\n"
    "Typing / lists the commands in a menu that filters as you type: Up and Down select,\n"
    "Tab completes, Enter runs the command (for /resume and /thinking it goes on to the\n"
    "conversations or levels), Esc closes the menu. A /name that is no command is sent only\n"
    "when you press Enter again.\n"
    "/compact, /new and /resume work only when the agent is idle.\n"
    "Exit: 0 submitted (pi: finished), 3 limit reached, 4 format errors, 5 model error, 130 cancelled,\n"
    "      2 usage, 1 other.\n";

/// Paths of every `--skill`, in command-line order. CommandLine keeps only the last.
bool CollectSkillPaths(int argc,
                       char** argv,
                       const base::FilePath& current,
                       std::vector<base::FilePath>* paths,
                       std::string* error) {
  auto absolute = [&](const base::FilePath& p) { return p.IsAbsolute() ? p : current.Append(p); };
  for (int i = 1; i < argc; ++i) {
    const std::string_view arg(argv[i]);
    if (arg == "--") break;
    if (arg.starts_with("--skill=")) {
      const std::string_view value = arg.substr(8);
      if (value.empty()) {
        *error = "--skill needs a path";
        return false;
      }
      paths->push_back(absolute(base::FilePath(std::string(value))));
    } else if (arg == "--skill") {
      if (i + 1 >= argc || std::string_view(argv[i + 1]).starts_with("-")) {
        *error = "--skill needs a path";
        return false;
      }
      paths->push_back(absolute(base::FilePath(argv[++i])));
    }
  }
  return true;
}

int Usage(const std::string& message) {
  std::fprintf(stderr, "miniswe: %s\n\n%s", message.c_str(), kUsage);
  return 2;
}

void Print(const std::string& text) {
  std::fwrite(text.data(), 1, text.size(), stdout);
  std::fflush(stdout);
}

/// Colors for standard output; plain when it is not a terminal.
miniswe::terminal::Style OutputStyle() {
  return miniswe::terminal::Style(miniswe::terminal::UseColor(
      isatty(STDOUT_FILENO), std::getenv("NO_COLOR"), std::getenv("TERM")));
}

void Show(const miniswe::harness::Display& display) {
  Print(miniswe::cli::View(display, OutputStyle(), miniswe::terminal::Width(STDOUT_FILENO)));
}

/// The terminal as we found it. Restored after every line and again before exit, because
/// a run can be cancelled while the reader is still waiting.
termios g_terminal;
bool g_have_terminal = false;

void RestoreTerminal() {
  if (g_have_terminal) tcsetattr(STDIN_FILENO, TCSANOW, &g_terminal);
}

struct Prompt {
  bool edit = false;  ///< use LineEditor; otherwise the input is not a terminal
  int column = 0;
  int width = 80;
};

/// Shows |text| and prepares the terminal. Type-ahead is dropped as the mode changes, so
/// a stray Enter cannot approve a question that was not on screen yet.
Prompt ShowPrompt(const std::string& text, bool signals) {
  Prompt prompt;
  if (g_have_terminal && isatty(STDOUT_FILENO)) {
    termios raw = g_terminal;
    raw.c_lflag &= ~(ICANON | ECHO);
    if (!signals) raw.c_lflag &= ~ISIG;
    raw.c_cc[VMIN] = 1;
    raw.c_cc[VTIME] = 0;
    raw.c_cc[VSUSP] = _POSIX_VDISABLE;  // a suspended raw terminal would not come back
    prompt.edit = tcsetattr(STDIN_FILENO, TCSAFLUSH, &raw) == 0;
    prompt.width = miniswe::terminal::Width(STDOUT_FILENO);
    for (size_t i = text.rfind('\n') + 1; i < text.size(); ++i)
      ++prompt.column;  // the last line of every prompt is ASCII
  } else if (g_have_terminal) {
    tcflush(STDIN_FILENO, TCIFLUSH);
  }
  Print(miniswe::cli::ViewPrompt(text, OutputStyle()));
  return prompt;
}

/// Runs on a ThreadPool thread. Reads byte by byte so piped input is not over-consumed.
/// nullopt (end of input) is never an implicit "yes".
std::optional<std::string> BlockingReadLine(Prompt prompt) {
  miniswe::cli::LineEditor editor(prompt.column, prompt.width);
  std::string line;
  std::optional<std::string> result;
  unsigned char c;
  while (true) {
    const ssize_t n = read(STDIN_FILENO, &c, 1);
    if (n < 0 && errno == EINTR) continue;
    if (n != 1) break;
    if (!prompt.edit) {
      if (c == '\n') {
        result = line;
        break;
      }
      line += static_cast<char>(c);
      continue;
    }
    if (c == 0x03) break;  // Ctrl+C when it is not turned into a signal
    std::string echo;
    const auto state = editor.Feed(c, echo);
    if (!echo.empty()) {
      const ssize_t ignored = write(STDOUT_FILENO, echo.data(), echo.size());
      (void)ignored;
    }
    if (state == miniswe::cli::LineEditor::State::kDone) result = editor.line();
    if (state != miniswe::cli::LineEditor::State::kEditing) break;
  }
  if (prompt.edit) RestoreTerminal();
  return result;
}

void Ask(const std::string& text, harness::UserIO::Answer answer) {
  const Prompt prompt = ShowPrompt(text, /*signals=*/true);
  base::ThreadPool::PostTaskAndReplyWithResult(
      FROM_HERE, {base::MayBlock(), base::TaskShutdownBehavior::CONTINUE_ON_SHUTDOWN},
      base::BindOnce(&BlockingReadLine, prompt), std::move(answer));
}

/// Values from .env files. Kept here, not exported, so commands never inherit them.
std::map<std::string, std::string>& DotenvValues() {
  static std::map<std::string, std::string> values;
  return values;
}

/// The process environment wins over the files.
std::string EnvOr(const char* name, const std::string& fallback) {
  if (const char* value = std::getenv(name)) return value;
  const auto it = DotenvValues().find(name);
  return it != DotenvValues().end() ? it->second : fallback;
}

bool LoadDotenv(const base::FilePath& path) {
  std::string text;
  if (!base::ReadFileToStringWithMaxSize(path, &text, 1 << 20)) return false;
  miniswe::cli::ParseDotenv(text, DotenvValues());
  std::fprintf(stderr, "Loaded %s\n", path.value().c_str());
  return true;
}

/// Calls |handle| with the number of every signal that the handlers wrote into the pipe.
std::unique_ptr<base::FileDescriptorWatcher::Controller> WatchSignals(
    base::RepeatingCallback<void(int)> handle) {
  return base::FileDescriptorWatcher::WatchReadable(
      g_signal_pipe[0], base::BindRepeating(
                            [](base::RepeatingCallback<void(int)> handle) {
                              char number = 0;
                              while (read(g_signal_pipe[0], &number, 1) == 1)
                                handle.Run(number);
                            },
                            std::move(handle)));
}

/// Ctrl+C calls |interrupt|, the other signals |cancel|.
std::unique_ptr<base::FileDescriptorWatcher::Controller> WatchSignals(
    base::RepeatingClosure interrupt, base::RepeatingClosure cancel) {
  return WatchSignals(base::BindRepeating(
      [](base::RepeatingClosure interrupt, base::RepeatingClosure cancel, int number) {
        if (number == SIGINT) interrupt.Run();
        else cancel.Run();
      },
      std::move(interrupt), std::move(cancel)));
}

void PrintSummary(const std::string& status, int calls, bool cost_reported, double cost) {
  std::fprintf(stderr, "\n[%s, %d model calls, cost %s]\n", status.c_str(), calls,
               cost_reported ? ("$" + std::to_string(cost)).c_str()
                             : "not reported by the provider");
}

/// A message for the user, for a failure that is no usage error. Text from files is cleaned.
int Fail(const std::string& message, int code) {
  std::fprintf(stderr, "miniswe: %s\n", harness::SanitizeForTerminal(message).c_str());
  return code;
}

/// Lists |sessions| and asks for one, like the task: blocking. Returns its file, or
/// nullopt if the user ends the program (an empty line or the end of input).
std::optional<base::FilePath> AskForSession(const std::vector<pi::SessionInfo>& sessions) {
  const size_t width = static_cast<size_t>(std::max(miniswe::terminal::Width(STDOUT_FILENO), 40));
  for (size_t i = 0; i < sessions.size(); ++i) {
    base::Time::Exploded time;
    sessions[i].modified.LocalExplode(&time);
    const std::string prefix =
        base::StringPrintf("%3zu  %04d-%02d-%02d %02d:%02d  ", i + 1, time.year, time.month,
                           time.day_of_month, time.hour, time.minute);
    std::string title = harness::SanitizeForTerminal(sessions[i].title);
    if (prefix.size() + title.size() >= width)
      title.resize(pi::NextCharacterStart(title, width - prefix.size() - 1));
    Print(prefix + title + "\n");
  }
  while (true) {
    const std::optional<std::string> line =
        BlockingReadLine(ShowPrompt("Session: ", /*signals=*/false));
    if (!line) return std::nullopt;
    const std::string_view answer = base::TrimWhitespaceASCII(*line, base::TRIM_ALL);
    if (answer.empty()) return std::nullopt;
    size_t number = 0;
    if (base::StringToSizeT(answer, &number) && number >= 1 && number <= sessions.size())
      return sessions[number - 1].path;
    Print("Enter a number from 1 to " + std::to_string(sessions.size()) +
          ", or nothing to quit.\n");
  }
}

/// Opens the session that --continue, --resume or --session names, or makes a new one in
/// |root| (none if it is empty). The session decides the working directory, so this comes
/// before anything is read from it. Returns an exit code, or -1 to go on; |*opened| tells
/// whether the session came from a file.
int ChooseSession(const base::CommandLine& cl,
                  const base::FilePath& root,
                  environment::CommandRequest* command,
                  std::unique_ptr<pi::SessionStore>* store,
                  bool* opened) {
  base::FilePath path;
  if (cl.HasSwitch("session")) {
    const auto found = pi::FindSession(root, cl.GetSwitchValueASCII("session"));
    if (!found.has_value()) return Fail(found.error(), 2);
    path = *found;
  } else if (cl.HasSwitch("continue") || cl.HasSwitch("resume")) {
    const base::FilePath& cwd = *command->working_directory;
    const bool resume = cl.HasSwitch("resume");
    const std::vector<pi::SessionInfo> sessions = pi::ListSessions(root, cwd, resume ? 20 : 1);
    if (sessions.empty()) {
      std::fprintf(stderr, "miniswe: no earlier session in %s; starting a new one.\n",
                   harness::SanitizeForTerminal(cwd.value()).c_str());
    } else if (!resume) {
      path = sessions[0].path;
    } else if (const auto picked = AskForSession(sessions)) {
      path = *picked;
    } else {
      return 0;
    }
  }
  if (path.empty()) {
    if (!root.empty())
      *store = pi::SessionStore::Create(root, *command->working_directory);
    return -1;
  }
  auto session = pi::SessionStore::Open(path);
  if (!session.has_value()) return Fail(session.error(), 1);
  if (!base::DirectoryExists((*session)->cwd())) {
    return Fail("the directory of this session does not exist any more: " +
                    (*session)->cwd().value(),
                2);
  }
  command->working_directory = (*session)->cwd();
  *store = std::move(*session);
  *opened = true;
  return -1;
}

/// Runs a conversation with the pi port and returns the exit code. With |ui|, the user types
/// in its block; it gives the terminal back before anything else is printed.
int RunPi(miniswe::pi::Session& session,
          const std::string& task,
          cli::PiTerminalUi* ui,
          std::string* save_error) {
  using Status = miniswe::pi::RunResult::Status;
  int exit_code = 1;
  Status status = Status::kAborted;
  base::RunLoop run_loop;
  std::unique_ptr<base::FileDescriptorWatcher::Controller> controller;
  if (ui) {
    if (!ui->Enter(&session)) return Fail("cannot set up the terminal", 1);
    controller = WatchSignals(base::BindRepeating(&cli::PiTerminalUi::OnSignal,
                                                  base::Unretained(ui)));
  } else {
    controller = WatchSignals(
        base::BindRepeating(&miniswe::pi::Session::Interrupt, base::Unretained(&session)),
        base::BindRepeating(&miniswe::pi::Session::Cancel, base::Unretained(&session)));
  }
  session.Run(task, base::BindOnce(
                        [](int* exit_code, Status* status, base::OnceClosure quit,
                           miniswe::pi::RunResult result) {
                          *status = result.status;
                          *exit_code = result.status == Status::kStopped ? 0
                                       : result.status == Status::kLimitsExceeded ||
                                               result.status == Status::kTimeExceeded ? 3
                                       : result.status == Status::kModelError ? 5
                                       : 130;
                          std::move(quit).Run();
                        },
                        &exit_code, &status, run_loop.QuitClosure()));
  run_loop.Run();
  if (ui) {
    ui->Leave();
    // The terminal is normal again: Ctrl+Z and the window size are the shell's business.
    for (int number : {SIGWINCH, SIGCONT, SIGTSTP}) signal(number, SIG_DFL);
  }
  const miniswe::pi::Agent& agent = session.agent();
  PrintSummary(miniswe::pi::StatusName(status), agent.n_calls(), agent.cost_reported(),
               agent.cost());
  *save_error = agent.save_error();
  if (!save_error->empty()) std::fprintf(stderr, "miniswe: %s\n", save_error->c_str());
  return exit_code;
}

/// What the ACP agent needs to make a session for the directory that the client names.
class AcpSessions {
 public:
  AcpSessions(openai::ChatCompletionClient* client,
              environment::Environment* environment,
              const openai::ChatCompletionRequest& model,
              const environment::CommandRequest& command,
              const miniswe::pi::AgentConfig& config,
              const miniswe::pi::SessionOptions& options,
              std::string home,
              miniswe::pi::SkillLoadOptions skills)
      : client_(client),
        environment_(environment),
        model_(model.Clone()),
        command_(command),
        config_(config),
        options_(options),
        home_(std::move(home)),
        skills_(std::move(skills)) {}

  /// Reads the context files of |cwd|; on a thread that may block.
  static miniswe::pi::ContextFiles LoadContext(std::string home, const base::FilePath& cwd) {
    miniswe::pi::ContextFiles context = miniswe::pi::LoadContextFiles(
        cwd, home.empty() ? base::FilePath() : base::FilePath(home).Append(".config/miniswe"));
    for (const std::string& warning : context.warnings)
      std::fprintf(stderr, "miniswe: %s\n", harness::SanitizeForTerminal(warning).c_str());
    for (const auto& file : context.files)
      std::fprintf(stderr, "Context: %s\n",
                   harness::SanitizeForTerminal(file.path.value()).c_str());
    return context;
  }

  /// Reads the skills of |cwd|; on a thread that may block.
  static miniswe::pi::Skills LoadSkills(miniswe::pi::SkillLoadOptions options,
                                       const base::FilePath& cwd) {
    options.cwd = cwd;
    miniswe::pi::Skills skills = miniswe::pi::LoadSkills(options);
    for (const std::string& warning : skills.warnings)
      std::fprintf(stderr, "miniswe: %s\n", harness::SanitizeForTerminal(warning).c_str());
    for (const auto& skill : skills.skills)
      std::fprintf(stderr, "Skill: %s\n",
                   harness::SanitizeForTerminal(skill.file_path.value()).c_str());
    return skills;
  }

  std::unique_ptr<miniswe::pi::Session> Make(const base::FilePath& cwd,
                                             std::unique_ptr<miniswe::pi::SessionStore> store,
                                             std::vector<miniswe::pi::ContextFile> context_files,
                                             std::vector<miniswe::pi::Skill> skills,
                                             std::unique_ptr<miniswe::pi::SessionView> view) {
    environment::CommandRequest command = command_;
    command.working_directory = cwd;
    auto session = std::make_unique<miniswe::pi::Session>(
        client_, environment_, model_.Clone(), std::move(command), config_, options_,
        context_files, home_, std::move(view), std::move(skills));
    if (store) session->SetStore(std::move(store));
    return session;
  }

 private:
  const raw_ptr<openai::ChatCompletionClient> client_;
  const raw_ptr<environment::Environment> environment_;
  const openai::ChatCompletionRequest model_;
  const environment::CommandRequest command_;
  const miniswe::pi::AgentConfig config_;
  const miniswe::pi::SessionOptions options_;
  const std::string home_;
  const miniswe::pi::SkillLoadOptions skills_;
};

/// Speaks ACP on standard input and output until the client is gone or a signal comes, and
/// returns the exit code. A running command is stopped first.
int RunAcp(cli::PiAcp& acp) {
  int exit_code = 1;
  base::RunLoop run_loop;
  auto controller = WatchSignals(base::BindRepeating(
      [](cli::PiAcp* acp, int) { acp->Shutdown(); }, base::Unretained(&acp)));
  acp.Run(base::BindOnce(
      [](int* exit_code, base::OnceClosure quit, int code) {
        *exit_code = code;
        std::move(quit).Run();
      },
      &exit_code, run_loop.QuitClosure()));
  run_loop.Run();
  return exit_code;
}

/// The window of |model| in tokens as the server says it, nullopt if it does not tell within
/// the time the client waits (3 s). The loop runs meanwhile.
std::optional<int64_t> ServerContextWindow(openai::ChatCompletionClient& client,
                                           const std::string& model) {
  base::RunLoop loop;
  std::optional<int64_t> window;
  client.FetchModelInfo(
      model, base::BindOnce(
                 [](std::optional<int64_t>* out, base::OnceClosure quit,
                    std::optional<openai::ModelInfo> info) {
                   if (info) *out = info->context_window;
                   std::move(quit).Run();
                 },
                 &window, loop.QuitClosure()));
  loop.Run();
  return window;
}

}  // namespace

int main(int argc, char** argv) {
  foundation::InitializeAllocator();
  base::AtExitManager at_exit;
  base::CommandLine::Init(argc, argv);
  const base::CommandLine& cl = *base::CommandLine::ForCurrentProcess();
  if (cl.HasSwitch("help")) {
    std::fputs(kUsage, stdout);
    return 0;
  }

  // --env-file first, so it wins over the user's own file. A .env in the current
  // directory is deliberately not read: an untrusted repository could redirect the
  // endpoint and receive your key.
  if (cl.HasSwitch("env-file") && !LoadDotenv(cl.GetSwitchValuePath("env-file")))
    return Usage("cannot read --env-file");
  if (const char* home = std::getenv("HOME")) {
    const base::FilePath user_file = base::FilePath(home).Append(".config/miniswe/.env");
    if (base::PathExists(user_file) && !LoadDotenv(user_file))
      return Usage("cannot read " + user_file.value());
  }

  openai::ClientConfig client_config;
  client_config.base_url = cl.HasSwitch("base-url") ? cl.GetSwitchValueASCII("base-url")
                                                    : EnvOr("MINISWE_BASE_URL", "");
  openai::ChatCompletionRequest model;
  model.model = cl.HasSwitch("model") ? cl.GetSwitchValueASCII("model") : EnvOr("MINISWE_MODEL", "");
  if (model.model.empty()) return Usage("--model is required");
  if (client_config.base_url.empty()) return Usage("--base-url is required");
  const std::string key_env = cl.HasSwitch("api-key-env") ? cl.GetSwitchValueASCII("api-key-env")
                                                          : "OPENROUTER_API_KEY";
  if (cl.HasSwitch("no-auth")) {
    client_config.allow_unauthenticated = true;
  } else {
    client_config.api_key = EnvOr(key_env.c_str(), "");
    if (client_config.api_key.empty())
      return Usage("no API key in " + key_env + " (use --api-key-env or --no-auth)");
  }
  if (auto error = openai::ValidateClientConfig(client_config)) return Usage(error->message);
  // OpenRouter reports the cost of a call only when asked.
  if (client_config.base_url.find("openrouter.ai") != std::string::npos)
    model.extra_body.Set("usage", base::DictValue().Set("include", true));

  const std::string harness =
      cl.HasSwitch("harness") ? cl.GetSwitchValueASCII("harness") : "mini";
  if (harness != "mini" && harness != "pi") return Usage("unknown --harness");
  const bool pi_harness = harness == "pi";
  const bool acp_mode = cl.HasSwitch("acp");
  if (acp_mode && !pi_harness) return Usage("--acp needs --harness=pi");
  for (const char* name : {"task", "plain", "continue", "resume", "session"}) {
    if (acp_mode && cl.HasSwitch(name))
      return Usage(std::string("--acp does not go with --") + name);
  }
  // The block at the bottom, where the user types at any time: in a terminal, unless the
  // user or the options ask for the questions one by one.
  const bool use_ui = pi_harness && !acp_mode && !cl.HasSwitch("plain") &&
                      !cl.HasSwitch("exit-immediately") &&
                      cli::PiTerminalUi::IsUsable(STDIN_FILENO, STDOUT_FILENO);

  mini::AgentConfig config;
  mini::InteractiveOptions options;
  const std::string mode = cl.HasSwitch("mode") ? cl.GetSwitchValueASCII("mode") : "";
  if (cl.HasSwitch("yolo") || mode == "yolo") options.mode = mini::Mode::kYolo;
  else if (mode == "human") options.mode = mini::Mode::kHuman;
  else if (!mode.empty() && mode != "confirm") return Usage("unknown --mode");
  if (pi_harness && options.mode == mini::Mode::kHuman)
    return Usage("--harness=pi has no human mode");
  if (!pi_harness && (cl.HasSwitch("skill") || cl.HasSwitch("no-skills")))
    return Usage("--skill and --no-skills need --harness=pi");
  options.confirm_exit = !cl.HasSwitch("exit-immediately");
  options.prompt_for_new_limits = isatty(STDIN_FILENO);

  if (cl.HasSwitch("step-limit") &&
      !base::StringToInt(cl.GetSwitchValueASCII("step-limit"), &config.step_limit))
    return Usage("--step-limit needs an integer");
  if (cl.HasSwitch("cost-limit") &&
      !base::StringToDouble(cl.GetSwitchValueASCII("cost-limit"), &config.cost_limit))
    return Usage("--cost-limit needs a number");
  if (cl.HasSwitch("wall-time-limit") &&
      !base::StringToInt(cl.GetSwitchValueASCII("wall-time-limit"), &config.wall_time_limit_seconds))
    return Usage("--wall-time-limit needs an integer");
  // Only the pi harness compacts.
  miniswe::pi::CompactionSettings compaction;
  compaction.enabled = !cl.HasSwitch("no-compaction");
  const std::string window = cl.HasSwitch("context-window")
                                 ? cl.GetSwitchValueASCII("context-window")
                                 : EnvOr("MINISWE_CONTEXT_WINDOW", "");
  const bool window_given = cl.HasSwitch("context-window") || !window.empty();
  if (pi_harness && window_given &&
      (!base::StringToInt64(window, &compaction.context_window) || compaction.context_window <= 0))
    return Usage("--context-window (or MINISWE_CONTEXT_WINDOW) needs a positive integer");
  // The variable alone means nothing to the other harness; the option is an error there.
  std::optional<std::string> thinking;
  if (cl.HasSwitch("thinking") && !pi_harness) return Usage("--thinking needs --harness=pi");
  const std::string thinking_value = cl.HasSwitch("thinking")
                                         ? cl.GetSwitchValueASCII("thinking")
                                         : EnvOr("MINISWE_THINKING", "");
  if (pi_harness && (cl.HasSwitch("thinking") || !thinking_value.empty())) {
    if (!pi::IsThinkingLevel(thinking_value)) {
      std::string names;
      for (const std::string_view name : pi::ThinkingLevelNames())
        names += (names.empty() ? "" : ", ") + std::string(name);
      return Usage("--thinking (or MINISWE_THINKING) needs one of: " + names);
    }
    thinking = thinking_value;
  }
  base::FilePath current;
  if (!base::GetCurrentDirectory(&current)) return Usage("cannot read the current directory");
  auto absolute = [&](const base::FilePath& p) { return p.IsAbsolute() ? p : current.Append(p); };
  std::vector<base::FilePath> skill_paths;
  std::string skill_error;
  if (!CollectSkillPaths(argc, argv, current, &skill_paths, &skill_error))
    return Usage(skill_error);
  config.output_path =
      cl.HasSwitch("output")
          ? absolute(cl.GetSwitchValuePath("output"))
          : base::FilePath(EnvOr("HOME", "/tmp")).Append(".config/miniswe/last_run.traj.json");

  // Execution settings of upstream's mini.yaml.
  environment::CommandRequest command;
  command.working_directory = cl.HasSwitch("cwd") ? absolute(cl.GetSwitchValuePath("cwd")) : current;
  double timeout = 30;
  if (cl.HasSwitch("timeout") &&
      (!base::StringToDouble(cl.GetSwitchValueASCII("timeout"), &timeout) || timeout <= 0))
    return Usage("--timeout needs a positive number");
  // pi's bash tool has no time limit unless the model asks for one.
  if (!pi_harness || cl.HasSwitch("timeout")) command.timeout = base::Seconds(timeout);
  command.environment = {{"PAGER", "cat"}, {"MANPAGER", "cat"}, {"LESS", "-R"},
                         {"PIP_PROGRESS_BAR", "off"}, {"TQDM_DISABLE", "1"}};
  command.max_stdout_bytes = 16 << 20;

  const std::string home = EnvOr("HOME", "");

  // Which conversation, if any, goes on. Only the pi port saves its conversations.
  const int session_options = cl.HasSwitch("continue") + cl.HasSwitch("resume") +
                              cl.HasSwitch("session") + cl.HasSwitch("no-session");
  if (session_options > 1)
    return Usage("--continue, --resume, --session and --no-session exclude each other");
  if (session_options > 0 && !pi_harness)
    return Usage("--continue, --resume, --session and --no-session need --harness=pi");
  if (cl.HasSwitch("session") && cl.GetSwitchValueASCII("session").empty())
    return Usage("--session needs the id of a session");
  if (cl.HasSwitch("session") && cl.HasSwitch("cwd"))
    return Usage("--session runs in the directory of the session: not with --cwd");
  if (cl.HasSwitch("resume") && !isatty(STDIN_FILENO)) return Usage("--resume needs a terminal");
  if (session_options > 0 && !cl.HasSwitch("no-session") && home.empty())
    return Usage("--continue, --resume and --session need HOME, where the sessions are");
  // Needed from here on for the list of sessions.
  g_have_terminal = isatty(STDIN_FILENO) && tcgetattr(STDIN_FILENO, &g_terminal) == 0;
  std::unique_ptr<miniswe::pi::SessionStore> store;
  base::FilePath sessions_root;
  bool resumed = false;
  if (pi_harness && !cl.HasSwitch("no-session")) {
    if (home.empty())
      std::fprintf(stderr, "miniswe: HOME is not set: this conversation is not saved.\n");
    else
      sessions_root = base::FilePath(home).Append(".config/miniswe/sessions");
    // With ACP the client creates the sessions, each in its own directory.
    if (!acp_mode) {
      const int code = ChooseSession(cl, sessions_root, &command, &store, &resumed);
      if (code >= 0) return code;
    }
  }

  // Read before the message loop runs: this blocks.
  miniswe::pi::ContextFiles context;
  if (pi_harness && !acp_mode && !cl.HasSwitch("no-context-files")) {
    context = miniswe::pi::LoadContextFiles(
        *command.working_directory,
        home.empty() ? base::FilePath() : base::FilePath(home).Append(".config/miniswe"));
    for (const std::string& warning : context.warnings)
      std::fprintf(stderr, "miniswe: %s\n", harness::SanitizeForTerminal(warning).c_str());
    for (const auto& file : context.files)
      std::fprintf(stderr, "Context: %s\n",
                   harness::SanitizeForTerminal(file.path.value()).c_str());
  }
  miniswe::pi::SkillLoadOptions skill_options;
  skill_options.cwd = *command.working_directory;
  skill_options.home = home.empty() ? base::FilePath() : base::FilePath(home);
  skill_options.extra_paths = skill_paths;
  skill_options.include_defaults = !cl.HasSwitch("no-skills");
  miniswe::pi::Skills skills;
  if (pi_harness && !acp_mode) skills = AcpSessions::LoadSkills(skill_options, skill_options.cwd);

  std::string task = cl.GetSwitchValueNative("task");
  if (task.empty() && !acp_mode) {
    if (!isatty(STDIN_FILENO)) return Usage("--task is required when stdin is not a terminal");
    // A session that goes on needs no task: the > prompt comes first.
    if (!resumed && !use_ui) {
      // No signal handlers yet, so Ctrl+C is read as a key and ends the input.
      task = BlockingReadLine(ShowPrompt("What do you want to do?\n> ", /*signals=*/false))
                 .value_or("");
      if (task.empty()) return Usage("no task");
    }
  }

  base::FeatureList::InitInstance("", "");
  base::SingleThreadTaskExecutor executor(base::MessagePumpType::IO);
  base::ThreadPoolInstance::CreateAndStartWithDefaultParams("miniswe");

  if (pipe2(g_signal_pipe, O_CLOEXEC | O_NONBLOCK) != 0) return Usage("pipe() failed");
  struct sigaction action = {};
  action.sa_handler = OnSignal;
  sigemptyset(&action.sa_mask);
  action.sa_flags = SA_RESTART;
  for (int number : {SIGINT, SIGTERM, SIGHUP, SIGQUIT}) sigaction(number, &action, nullptr);
  if (use_ui) {
    for (int number : {SIGWINCH, SIGCONT, SIGTSTP}) sigaction(number, &action, nullptr);
  }

  if (acp_mode) {
    // The protocol owns standard output; a pipe that the client closes must not kill us.
    signal(SIGPIPE, SIG_IGN);
  }
  if (options.mode == mini::Mode::kYolo) {
    const std::string warning =
        OutputStyle().Bold("WARNING: yolo mode runs the model's commands with your "
                           "permissions, unasked. This is not a sandbox.",
                           miniswe::terminal::Color::kRed) + "\n";
    if (acp_mode) std::fputs(warning.c_str(), stderr);
    else Print(warning);
  }

  int exit_code = 1;
  {
    base::FileDescriptorWatcher watcher(executor.task_runner());
    openai::ChatCompletionClient client(client_config);
    environment::LocalEnvironment environment;
    // Without --context-window the server says how large its window is. Compaction must not
    // wait for the 128000 of the default on a server that has less, nor start there on one
    // that has more. A window that is small leaves room for the reply by its quarter at most.
    if (pi_harness && !window_given) {
      if (const std::optional<int64_t> detected = ServerContextWindow(client, model.model)) {
        compaction.context_window = *detected;
        compaction.reserve = std::min(compaction.reserve, *detected / 4);
      }
    }
    // Declared before the session, which it must outlive.
    std::optional<cli::PiTerminalUi> ui;
    if (use_ui) {
      cli::PiTerminalUi::Info info;
      info.directory = harness::SanitizeForTerminal(command.working_directory->value());
      info.model = model.model;
      ui.emplace(STDIN_FILENO, STDOUT_FILENO, OutputStyle(), std::move(info));
    }
    harness::UserIO io;
    io.ask = base::BindRepeating(&Ask);
    io.print = base::BindRepeating(&Show);
    if (ui) io = ui->io();
    std::string save_error;
    bool ran = true;  // a resumed session can be left at once
    if (acp_mode) {
      miniswe::pi::AgentConfig pi_config;
      pi_config.step_limit = config.step_limit;
      pi_config.cost_limit = config.cost_limit;
      pi_config.wall_time_limit = base::Seconds(config.wall_time_limit_seconds);
      pi_config.output_path = config.output_path;
      pi_config.compaction = compaction;
      miniswe::pi::SessionOptions pi_options;
      pi_options.yolo = options.mode == mini::Mode::kYolo;
      pi_options.follow_up = true;
      pi_options.prompt_for_new_limits = false;
      pi_options.stay_after_limits = true;
      pi_options.sessions = sessions_root;
      pi_options.live_input = true;
      pi_options.thinking = thinking;
      AcpSessions sessions(&client, &environment, model, command, pi_config, pi_options, home,
                           skill_options);
      cli::PiAcp acp(STDIN_FILENO, STDOUT_FILENO,
                     base::BindRepeating(&AcpSessions::Make, base::Unretained(&sessions)),
                     cl.HasSwitch("no-context-files")
                         ? cli::PiAcp::ContextLoader()
                         : base::BindRepeating(&AcpSessions::LoadContext, home),
                     base::BindRepeating(&AcpSessions::LoadSkills, skill_options), sessions_root,
                     kVersion);
      exit_code = RunAcp(acp);
      ran = false;  // the sessions saved their own trajectories
    } else if (pi_harness) {
      miniswe::pi::AgentConfig pi_config;
      pi_config.step_limit = config.step_limit;
      pi_config.cost_limit = config.cost_limit;
      pi_config.wall_time_limit = base::Seconds(config.wall_time_limit_seconds);
      pi_config.output_path = config.output_path;
      pi_config.compaction = compaction;
      miniswe::pi::SessionOptions pi_options;
      pi_options.yolo = options.mode == mini::Mode::kYolo;
      pi_options.follow_up = options.confirm_exit && isatty(STDIN_FILENO);
      pi_options.prompt_for_new_limits = options.prompt_for_new_limits;
      pi_options.sessions = sessions_root;
      pi_options.live_input = use_ui;
      pi_options.thinking = thinking;
      miniswe::pi::Session session(&client, &environment, std::move(model), std::move(command),
                                   std::move(pi_config), pi_options, context.files, home, io,
                                   std::move(skills.skills));
      if (store) session.SetStore(std::move(store));
      exit_code = RunPi(session, task, ui ? &*ui : nullptr, &save_error);
      ran = session.agent().n_calls() > 0;
      if (const miniswe::pi::SessionStore* saved = session.store(); saved && saved->saved()) {
        const std::string id = saved->id().substr(0, 8);
        std::fprintf(stderr, "Session %s: continue with --continue or --session=%s\n", id.c_str(),
                     id.c_str());
      }
    } else {
      mini::InteractiveAgent agent(&client, &environment, std::move(model), std::move(command),
                                    config, options, io);
      base::RunLoop run_loop;
      auto controller = WatchSignals(
          base::BindRepeating(&mini::InteractiveAgent::Interrupt, base::Unretained(&agent)),
          base::BindRepeating(&mini::InteractiveAgent::Cancel, base::Unretained(&agent)));
      agent.Run(task, base::BindOnce(
                          [](int* exit_code, mini::InteractiveAgent* agent,
                             base::OnceClosure quit, base::DictValue extra) {
                            const std::string* status = extra.FindString("exit_status");
                            const std::string s = status ? *status : "";
                            *exit_code = s == "Submitted" ? 0
                                         : s == "LimitsExceeded" || s == "TimeExceeded" ? 3
                                         : s == "RepeatedFormatError" ? 4
                                         : s == "ModelError" ? 5
                                         : s == "Cancelled" ? 130 : 1;
                            PrintSummary(s, agent->n_calls(), agent->cost_reported(),
                                         agent->cost());
                            if (const std::string* e = extra.FindString("exception_str"))
                              std::fprintf(stderr, "miniswe: %s\n", e->c_str());
                            if (!agent->save_error().empty())
                              std::fprintf(stderr, "miniswe: %s\n", agent->save_error().c_str());
                            std::move(quit).Run();
                          },
                          &exit_code, &agent, run_loop.QuitClosure()));
      run_loop.Run();
      save_error = agent.save_error();
    }
    if (ran && save_error.empty())
      std::fprintf(stderr, "Saved trajectory to '%s'\n", config.output_path.value().c_str());
  }
  base::ThreadPoolInstance::Get()->Shutdown();
  RestoreTerminal();
  return exit_code;
}
