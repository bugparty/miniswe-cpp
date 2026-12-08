// Copyright 2026 MiniSWE++ contributors
// Use of this source code is governed by a BSD-style license.

/// @file
/// chat_cli: a minimal command-line front end for ChatCompletionClient. It runs no
/// tools and no shell commands; it only sends prompts and prints replies.
///
/// Exit codes: 0 success, 1 request failed, 2 usage or configuration error,
/// 130 interrupted by Ctrl+C.

#include <fcntl.h>
#include <signal.h>
#include <unistd.h>

#include <cstdio>
#include <iostream>
#include <memory>
#include <string>
#include <vector>

#include "base/at_exit.h"
#include "base/command_line.h"
#include "base/feature_list.h"
#include "base/files/file_descriptor_watcher_posix.h"
#include "base/functional/bind.h"
#include "base/run_loop.h"
#include "base/strings/string_number_conversions.h"
#include "base/task/single_thread_task_executor.h"
#include "base/task/task_traits.h"
#include "base/task/thread_pool.h"
#include "base/task/thread_pool/thread_pool_instance.h"
#include "foundation/allocator/foundation_allocator.h"
#include "miniswe/model/openai/chat_completion_client.h"

namespace {

using miniswe::openai::ChatCompletionClient;
using miniswe::openai::ChatCompletionDelta;
using miniswe::openai::ChatCompletionRequest;
using miniswe::openai::ChatMessage;
using miniswe::openai::ClientConfig;
using miniswe::openai::CompletionResult;
using miniswe::openai::ErrorCategory;
using miniswe::openai::RequestHandle;

constexpr char kHelp[] =
    "Usage: chat_cli --base-url=URL --model=NAME [options]\n"
    "\n"
    "  --base-url=URL         e.g. https://openrouter.ai/api/v1 (\"/chat/completions\"\n"
    "                         is appended)\n"
    "  --model=NAME           model identifier\n"
    "  --api-key-env=NAME     environment variable holding the API key (the key is\n"
    "                         never taken from the command line)\n"
    "  --no-auth              send no API key (local servers); required if no key\n"
    "  --prompt=TEXT          one-shot prompt; without it, an interactive chat starts\n"
    "  --system-prompt=TEXT   system message\n"
    "  --stream               print the reply as it arrives\n"
    "  --timeout=SECONDS      overall request deadline (default 600)\n"
    "  --temperature=X        sampling temperature\n"
    "  --max-tokens=N         limit on generated tokens (max_completion_tokens)\n"
    "  --show-reasoning       print reasoning text (to stderr) when the provider sends it\n"
    "  --verbose              print request details and metrics (never the API key)\n"
    "  --help                 this text\n"
    "\n"
    "Interactive mode: type a message and press Enter; /reset clears the history,\n"
    "/exit or end-of-input quits. Ctrl+C cancels the running request.\n"
    "Exit codes: 0 ok, 1 request failed, 2 usage error, 130 interrupted.\n";

int g_signal_pipe[2] = {-1, -1};

void OnSigint(int) {
  const char byte = 1;
  ssize_t ignored = write(g_signal_pipe[1], &byte, 1);
  (void)ignored;
}

std::string ReadLine() {
  std::string line;
  if (!std::getline(std::cin, line)) return std::string("\x04");  // EOF marker
  return line;
}

class Cli {
 public:
  Cli(ChatCompletionClient* client, std::string model, bool stream, bool verbose,
      bool show_reasoning, std::optional<double> temperature,
      std::optional<int> max_tokens, std::string system_prompt)
      : client_(client),
        model_(std::move(model)),
        stream_(stream),
        verbose_(verbose),
        show_reasoning_(show_reasoning),
        temperature_(temperature),
        max_tokens_(max_tokens),
        system_prompt_(std::move(system_prompt)) {}

  int exit_code() const { return exit_code_; }

  void RunOneShot(const std::string& prompt, base::OnceClosure quit) {
    quit_ = std::move(quit);
    interactive_ = false;
    Send(prompt);
  }

  void RunInteractive(base::OnceClosure quit) {
    quit_ = std::move(quit);
    interactive_ = true;
    Prompt();
  }

  /// Ctrl+C.
  void Interrupt() {
    if (handle_) {
      handle_->Cancel();
      return;
    }
    // Idle (waiting for input): leave.
    exit_code_ = 130;
    std::fputc('\n', stderr);
    Quit();
  }

 private:
  void Prompt() {
    std::fputs("> ", stderr);
    std::fflush(stderr);
    base::ThreadPool::PostTaskAndReplyWithResult(
        FROM_HERE,
        {base::MayBlock(), base::TaskShutdownBehavior::CONTINUE_ON_SHUTDOWN},
        base::BindOnce(&ReadLine),
        base::BindOnce(&Cli::OnLine, base::Unretained(this)));
  }

  void OnLine(std::string line) {
    if (line == "\x04" || line == "/exit" || line == "/quit") {
      Quit();
      return;
    }
    if (line == "/reset") {
      history_.clear();
      Prompt();
      return;
    }
    if (line.empty()) {
      Prompt();
      return;
    }
    Send(line);
  }

  void Send(const std::string& text) {
    ChatCompletionRequest request;
    request.model = model_;
    if (!system_prompt_.empty()) {
      request.messages.push_back(ChatMessage::System(system_prompt_));
    }
    for (const ChatMessage& m : history_) request.messages.push_back(m.Clone());
    request.messages.push_back(ChatMessage::User(text));
    request.temperature = temperature_;
    request.max_completion_tokens = max_tokens_;
    pending_user_ = text;
    streamed_any_ = false;
    in_reasoning_ = false;

    if (stream_) {
      request.stream_include_usage = true;
      handle_ = client_->StreamCompletion(
          std::move(request),
          base::BindRepeating(&Cli::OnDelta, base::Unretained(this)),
          base::BindOnce(&Cli::OnComplete, base::Unretained(this)));
    } else {
      handle_ = client_->CreateCompletion(
          std::move(request),
          base::BindOnce(&Cli::OnComplete, base::Unretained(this)));
    }
  }

  void OnDelta(ChatCompletionDelta delta) {
    if (delta.choice_index > 0) return;  // show the first choice only
    if (!delta.reasoning_content.empty() && show_reasoning_) {
      std::fputs(delta.reasoning_content.c_str(), stderr);
      std::fflush(stderr);
      in_reasoning_ = true;
    }
    if (!delta.content.empty()) {
      if (in_reasoning_) {
        std::fputc('\n', stderr);
        in_reasoning_ = false;
      }
      std::fputs(delta.content.c_str(), stdout);
      std::fflush(stdout);
      streamed_any_ = true;
    }
  }

  void OnComplete(CompletionResult result) {
    handle_.reset();
    const auto& m = result.metrics;
    if (result.ok()) {
      const miniswe::openai::Choice* choice = result.completion->FirstChoice();
      std::string text = choice ? choice->message.Text() : std::string();
      if (!stream_ || !streamed_any_) {
        if (!stream_ && show_reasoning_ && choice &&
            choice->message.reasoning_content) {
          std::fprintf(stderr, "%s\n", choice->message.reasoning_content->c_str());
        }
        std::fputs(text.c_str(), stdout);
      }
      std::fputc('\n', stdout);
      std::fflush(stdout);
      history_.push_back(ChatMessage::User(pending_user_));
      history_.push_back(ChatMessage::Assistant(text));
      if (choice && choice->finish_reason == miniswe::openai::FinishReason::kLength) {
        std::fputs("[note: the reply was cut off by the token limit]\n", stderr);
      }
    } else {
      const auto& e = *result.error;
      if (streamed_any_) std::fputc('\n', stdout);
      std::fprintf(stderr, "error [%s]: %s\n",
                   miniswe::openai::ErrorCategoryToString(e.category), e.message.c_str());
      if (!e.provider_code.empty()) {
        std::fprintf(stderr, "  provider code: %s\n", e.provider_code.c_str());
      }
      if (e.retry_after) {
        std::fprintf(stderr, "  retry after: %lld s\n",
                     static_cast<long long>(e.retry_after->InSeconds()));
      }
      if (result.partial) std::fputs("  (the reply above is incomplete)\n", stderr);
      exit_code_ = e.category == ErrorCategory::kCancelled ? 130 : 1;
    }
    PrintSummary(result);
    if (!interactive_ || exit_code_ == 2) {
      Quit();
      return;
    }
    exit_code_ = 0;  // an interactive session continues after an error
    Prompt();
  }

  void PrintSummary(const CompletionResult& result) {
    const auto& m = result.metrics;
    std::string line = "[";
    line += base::NumberToString(m.total_duration.InMillisecondsF() / 1000.0).substr(0, 5) + " s";
    if (m.time_to_first_content) {
      line += ", first content " +
              base::NumberToString(
                  static_cast<int64_t>(m.time_to_first_content->InMilliseconds())) +
              " ms";
    }
    if (result.ok() && result.completion->usage) {
      const auto& u = *result.completion->usage;
      auto show = [&](const char* name, const std::optional<int64_t>& v) {
        if (v) line += std::string(", ") + name + " " + base::NumberToString(*v);
      };
      show("prompt tokens", u.prompt_tokens);
      show("completion tokens", u.completion_tokens);
      show("reasoning tokens", u.reasoning_tokens);
    } else if (result.ok()) {
      line += ", usage not reported";
    }
    line += "]";
    if (verbose_) {
      line += " status " + base::NumberToString(m.http_status);
      if (!m.request_id.empty()) line += " request-id " + m.request_id;
      line += " bytes " + base::NumberToString(m.response_bytes);
      if (m.time_to_headers) {
        line += " headers " +
                base::NumberToString(
                    static_cast<int64_t>(m.time_to_headers->InMilliseconds())) + " ms";
      }
      if (m.time_to_first_byte) {
        line += " first-byte " +
                base::NumberToString(
                    static_cast<int64_t>(m.time_to_first_byte->InMilliseconds())) + " ms";
      }
    }
    std::fprintf(stderr, "%s\n", line.c_str());
  }

  void Quit() {
    if (quit_) std::move(quit_).Run();
  }

  raw_ptr<ChatCompletionClient> client_;
  std::string model_;
  bool stream_;
  bool verbose_;
  bool show_reasoning_;
  std::optional<double> temperature_;
  std::optional<int> max_tokens_;
  std::string system_prompt_;
  std::vector<ChatMessage> history_;
  std::string pending_user_;
  std::unique_ptr<RequestHandle> handle_;
  base::OnceClosure quit_;
  bool interactive_ = false;
  bool streamed_any_ = false;
  bool in_reasoning_ = false;
  int exit_code_ = 0;
};

}  // namespace

int main(int argc, char** argv) {
  foundation::InitializeAllocator();
  base::AtExitManager at_exit;
  base::CommandLine::Init(argc, argv);
  const base::CommandLine& cl = *base::CommandLine::ForCurrentProcess();

  if (cl.HasSwitch("help")) {
    std::fputs(kHelp, stdout);
    return 0;
  }
  auto usage_error = [](const std::string& message) {
    std::fprintf(stderr, "chat_cli: %s\n(see --help)\n", message.c_str());
    return 2;
  };
  if (!cl.HasSwitch("base-url")) return usage_error("--base-url is required");
  if (!cl.HasSwitch("model")) return usage_error("--model is required");

  ClientConfig config;
  config.base_url = cl.GetSwitchValueASCII("base-url");
  const std::string key_env = cl.GetSwitchValueASCII("api-key-env");
  if (!key_env.empty()) {
    config.api_key = miniswe::openai::ApiKeyFromEnvironment(key_env);
    if (config.api_key.empty()) {
      return usage_error("environment variable " + key_env + " is not set or empty");
    }
  }
  config.allow_unauthenticated = cl.HasSwitch("no-auth");
  if (cl.HasSwitch("timeout")) {
    double seconds = 0;
    if (!base::StringToDouble(cl.GetSwitchValueASCII("timeout"), &seconds) ||
        seconds <= 0) {
      return usage_error("--timeout must be a positive number of seconds");
    }
    config.request_timeout = base::Seconds(seconds);
    config.header_timeout = base::Seconds(seconds);
  }
  std::optional<double> temperature;
  if (cl.HasSwitch("temperature")) {
    double t = 0;
    if (!base::StringToDouble(cl.GetSwitchValueASCII("temperature"), &t)) {
      return usage_error("--temperature must be a number");
    }
    temperature = t;
  }
  std::optional<int> max_tokens;
  if (cl.HasSwitch("max-tokens")) {
    int n = 0;
    if (!base::StringToInt(cl.GetSwitchValueASCII("max-tokens"), &n) || n <= 0) {
      return usage_error("--max-tokens must be a positive integer");
    }
    max_tokens = n;
  }
  if (config.api_key.empty() && !config.allow_unauthenticated) {
    return usage_error(
        "no API key: pass --api-key-env=NAME, or --no-auth for a server that needs none");
  }
  if (auto error = miniswe::openai::ValidateClientConfig(config)) {
    return usage_error(error->message);
  }
  const bool verbose = cl.HasSwitch("verbose");

  base::FeatureList::InitInstance("", "");
  base::SingleThreadTaskExecutor executor(base::MessagePumpType::IO);
  base::ThreadPoolInstance::CreateAndStartWithDefaultParams("chat_cli");

  // Ctrl+C is turned into a pipe write and handled on the event loop.
  if (pipe(g_signal_pipe) != 0) return usage_error("pipe() failed");
  fcntl(g_signal_pipe[0], F_SETFL, O_NONBLOCK);
  fcntl(g_signal_pipe[1], F_SETFL, O_NONBLOCK);
  struct sigaction action = {};
  action.sa_handler = OnSigint;
  sigemptyset(&action.sa_mask);
  sigaction(SIGINT, &action, nullptr);

  int exit_code = 0;
  {
    base::FileDescriptorWatcher watcher(executor.task_runner());
    ChatCompletionClient client(config);
    if (verbose) {
      std::fprintf(stderr, "chat_cli: endpoint %s, model %s, %s\n",
                   config.base_url.c_str(), cl.GetSwitchValueASCII("model").c_str(),
                   cl.HasSwitch("stream") ? "streaming" : "non-streaming");
    }
    Cli cli(&client, cl.GetSwitchValueASCII("model"), cl.HasSwitch("stream"), verbose,
            cl.HasSwitch("show-reasoning"), temperature, max_tokens,
            cl.GetSwitchValueASCII("system-prompt"));
    base::RunLoop run_loop;
    auto controller = base::FileDescriptorWatcher::WatchReadable(
        g_signal_pipe[0], base::BindRepeating(
                              [](Cli* cli) {
                                char buffer[16];
                                while (read(g_signal_pipe[0], buffer, sizeof(buffer)) > 0) {
                                }
                                cli->Interrupt();
                              },
                              base::Unretained(&cli)));
    if (cl.HasSwitch("prompt")) {
      cli.RunOneShot(cl.GetSwitchValueASCII("prompt"), run_loop.QuitClosure());
    } else {
      cli.RunInteractive(run_loop.QuitClosure());
    }
    run_loop.Run();
    exit_code = cli.exit_code();
  }
  base::ThreadPoolInstance::Get()->Shutdown();
  return exit_code;
}
