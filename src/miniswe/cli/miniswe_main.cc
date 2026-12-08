// Copyright 2026 MiniSWE++ contributors
// Use of this source code is governed by a BSD-style license.

/// @file
/// miniswe: the coding agent. A minimal command line around InteractiveAgent.
///
/// Commands run on this machine with your permissions. This is not a sandbox.

#include <fcntl.h>
#include <signal.h>
#include <termios.h>
#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <string>

#include "base/at_exit.h"
#include "base/command_line.h"
#include "base/feature_list.h"
#include "base/files/file_descriptor_watcher_posix.h"
#include "base/files/file_util.h"
#include "base/functional/bind.h"
#include "base/run_loop.h"
#include "base/strings/string_number_conversions.h"
#include "base/task/single_thread_task_executor.h"
#include "base/task/thread_pool.h"
#include "base/task/thread_pool/thread_pool_instance.h"
#include "foundation/allocator/foundation_allocator.h"
#include "miniswe/agent/interactive_agent.h"
#include "miniswe/cli/dotenv.h"
#include "miniswe/cli/line_editor.h"
#include "miniswe/cli/view.h"
#include "miniswe/environment/local/local_environment.h"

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

const char kUsage[] =
    "Usage: miniswe --model=NAME --base-url=URL [--task=TEXT] [options]\n"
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
    "  --timeout=SECONDS       per command (default 30)\n"
    "  --step-limit=N          model calls (default 0 = none)\n"
    "  --cost-limit=USD        provider-reported cost (default 3; 0 = none)\n"
    "  --wall-time-limit=SECONDS\n"
    "  --output=FILE           trajectory (default ~/.config/miniswe/last_run.traj.json)\n"
    "Commands run with your permissions: this is NOT a sandbox.\n"
    "Prompts: Enter confirms, text rejects with a comment, /h /y /c /u change modes.\n"
    "Ctrl+C interrupts the model or the command; at a prompt it quits.\n"
    "Exit: 0 submitted, 3 limit reached, 4 format errors, 5 model error, 130 cancelled,\n"
    "      2 usage, 1 other.\n";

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

void Show(const miniswe::agent::Display& display) {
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

void Ask(const std::string& text, agent::UserIO::Answer answer) {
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

  agent::AgentConfig config;
  agent::InteractiveOptions options;
  const std::string mode = cl.HasSwitch("mode") ? cl.GetSwitchValueASCII("mode") : "";
  if (cl.HasSwitch("yolo") || mode == "yolo") options.mode = agent::Mode::kYolo;
  else if (mode == "human") options.mode = agent::Mode::kHuman;
  else if (!mode.empty() && mode != "confirm") return Usage("unknown --mode");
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
  base::FilePath current;
  if (!base::GetCurrentDirectory(&current)) return Usage("cannot read the current directory");
  auto absolute = [&](const base::FilePath& p) { return p.IsAbsolute() ? p : current.Append(p); };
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
  command.timeout = base::Seconds(timeout);
  command.environment = {{"PAGER", "cat"}, {"MANPAGER", "cat"}, {"LESS", "-R"},
                         {"PIP_PROGRESS_BAR", "off"}, {"TQDM_DISABLE", "1"}};
  command.max_stdout_bytes = 16 << 20;

  g_have_terminal = isatty(STDIN_FILENO) && tcgetattr(STDIN_FILENO, &g_terminal) == 0;

  std::string task = cl.GetSwitchValueNative("task");
  if (task.empty()) {
    if (!isatty(STDIN_FILENO)) return Usage("--task is required when stdin is not a terminal");
    // No signal handlers yet, so Ctrl+C is read as a key and ends the input.
    task = BlockingReadLine(ShowPrompt("What do you want to do?\n> ", /*signals=*/false))
               .value_or("");
    if (task.empty()) return Usage("no task");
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

  if (options.mode == agent::Mode::kYolo) {
    Print(OutputStyle().Bold("WARNING: yolo mode runs the model's commands with your "
                             "permissions, unasked. This is not a sandbox.",
                             miniswe::terminal::Color::kRed) + "\n");
  }

  int exit_code = 1;
  {
    base::FileDescriptorWatcher watcher(executor.task_runner());
    openai::ChatCompletionClient client(client_config);
    environment::LocalEnvironment environment;
    agent::UserIO io;
    io.ask = base::BindRepeating(&Ask);
    io.print = base::BindRepeating(&Show);
    agent::InteractiveAgent agent(&client, &environment, std::move(model), std::move(command),
                                  config, options, io);
    base::RunLoop run_loop;
    auto controller = base::FileDescriptorWatcher::WatchReadable(
        g_signal_pipe[0], base::BindRepeating(
                              [](agent::InteractiveAgent* agent) {
                                char number = 0;
                                while (read(g_signal_pipe[0], &number, 1) == 1) {
                                  if (number == SIGINT) agent->Interrupt();
                                  else agent->Cancel();
                                }
                              },
                              base::Unretained(&agent)));
    agent.Run(task, base::BindOnce(
                        [](int* exit_code, agent::InteractiveAgent* agent,
                           base::OnceClosure quit, base::DictValue extra) {
                          const std::string* status = extra.FindString("exit_status");
                          const std::string s = status ? *status : "";
                          *exit_code = s == "Submitted" ? 0
                                       : s == "LimitsExceeded" || s == "TimeExceeded" ? 3
                                       : s == "RepeatedFormatError" ? 4
                                       : s == "ModelError" ? 5
                                       : s == "Cancelled" ? 130 : 1;
                          std::fprintf(stderr, "\n[%s, %d model calls, cost %s]\n", s.c_str(),
                                       agent->n_calls(),
                                       agent->cost_reported()
                                           ? ("$" + std::to_string(agent->cost())).c_str()
                                           : "not reported by the provider");
                          if (const std::string* e = extra.FindString("exception_str"))
                            std::fprintf(stderr, "miniswe: %s\n", e->c_str());
                          if (!agent->save_error().empty())
                            std::fprintf(stderr, "miniswe: %s\n", agent->save_error().c_str());
                          std::move(quit).Run();
                        },
                        &exit_code, &agent, run_loop.QuitClosure()));
    run_loop.Run();
    if (agent.save_error().empty())
      std::fprintf(stderr, "Saved trajectory to '%s'\n", config.output_path.value().c_str());
  }
  base::ThreadPoolInstance::Get()->Shutdown();
  RestoreTerminal();
  return exit_code;
}
