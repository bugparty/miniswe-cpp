// Copyright 2026 MiniSWE++ contributors
// Use of this source code is governed by a BSD-style license.

#include <signal.h>

#include <string>

#include "base/environment.h"
#include "base/files/file_util.h"
#include "base/files/scoped_temp_dir.h"
#include "miniswe/environment/local/local_environment.h"
#include "miniswe/environment/local/output_collector.h"
#include "miniswe/environment/local/process_lifecycle.h"
#include "tests/test_util.h"

namespace miniswe::testing {
namespace {

using namespace miniswe::environment;

CommandRequest Valid() {
  CommandRequest r;
  r.command = "true";
  r.working_directory = base::FilePath("/tmp");
  return r;
}

std::optional<std::string> Resolve(const CommandRequest& r,
                                   const LocalEnvironmentConfig& c = LocalEnvironmentConfig(),
                                   ResolvedRequest* out = nullptr) {
  ResolvedRequest local;
  return ResolveRequest(r, c, base::FilePath("/"), out ? out : &local);
}

/// A fake parent environment, so no test depends on (or modifies) the real one.
class FakeEnv : public base::Environment {
 public:
  std::optional<std::string> GetVar(base::cstring_view name) override {
    auto it = vars.find(std::string(name));
    if (it == vars.end()) return std::nullopt;
    return it->second;
  }
  bool SetVar(base::cstring_view name, const std::string& value) override {
    vars[std::string(name)] = value;
    return true;
  }
  bool UnSetVar(base::cstring_view name) override { return vars.erase(std::string(name)) > 0; }
  std::map<std::string, std::string> vars;
};

}  // namespace

// ---- Request validation -----------------------------------------------------------

MINISWE_TEST(Request_ValidIsAccepted) {
  ResolvedRequest r;
  EXPECT_FALSE(Resolve(Valid(), LocalEnvironmentConfig(), &r).has_value());
  EXPECT_EQ(r.command, std::string("true"));
  EXPECT_EQ(r.working_directory.value(), std::string("/tmp"));
  EXPECT_EQ(r.max_stdout_bytes, size_t{1} << 20);
  EXPECT_TRUE(r.timeout.is_zero());
}

MINISWE_TEST(Request_EmptyCommandAndNul) {
  CommandRequest r = Valid();
  r.command = "";
  EXPECT_TRUE(Resolve(r).has_value());
  r.command = std::string("echo \0 x", 8);
  EXPECT_TRUE(Resolve(r).has_value());
  r.command = std::string(128 * 1024, 'a');
  EXPECT_TRUE(Resolve(r).has_value());
}

MINISWE_TEST(Request_WorkingDirectory) {
  CommandRequest r = Valid();
  r.working_directory = base::FilePath("/definitely/not/here");
  EXPECT_TRUE(Resolve(r).has_value());           // no silent fallback
  r.working_directory = base::FilePath("relative/dir");
  EXPECT_TRUE(Resolve(r).has_value());
  r.working_directory = base::FilePath("/tmp/../etc");
  EXPECT_TRUE(Resolve(r).has_value());
  r.working_directory = base::FilePath("/etc/passwd");  // a file, not a directory
  EXPECT_TRUE(Resolve(r).has_value());
  base::ScopedTempDir temp;
  ASSERT_TRUE(temp.CreateUniqueTempDir());
  const base::FilePath spaced = temp.GetPath().Append("dir with spaces");
  ASSERT_TRUE(base::CreateDirectory(spaced));
  r.working_directory = spaced;
  EXPECT_FALSE(Resolve(r).has_value());
  // No directory given anywhere: the recorded process directory is used.
  r.working_directory.reset();
  ResolvedRequest resolved;
  EXPECT_FALSE(ResolveRequest(r, LocalEnvironmentConfig(), base::FilePath("/tmp"), &resolved));
  EXPECT_EQ(resolved.working_directory.value(), std::string("/tmp"));
  // An environment default is used, and a request overrides it.
  LocalEnvironmentConfig config;
  config.default_working_directory = spaced;
  EXPECT_FALSE(ResolveRequest(r, config, base::FilePath("/"), &resolved));
  EXPECT_EQ(resolved.working_directory.value(), spaced.value());
  r.working_directory = base::FilePath("/tmp");
  EXPECT_FALSE(ResolveRequest(r, config, base::FilePath("/"), &resolved));
  EXPECT_EQ(resolved.working_directory.value(), std::string("/tmp"));
}

MINISWE_TEST(Request_EnvironmentNames) {
  EXPECT_TRUE(IsValidEnvironmentName("PATH"));
  EXPECT_TRUE(IsValidEnvironmentName("_x9"));
  EXPECT_FALSE(IsValidEnvironmentName(""));
  EXPECT_FALSE(IsValidEnvironmentName("9X"));
  EXPECT_FALSE(IsValidEnvironmentName("A=B"));
  EXPECT_FALSE(IsValidEnvironmentName("A B"));
  EXPECT_FALSE(IsValidEnvironmentName(std::string("A\0B", 3)));
  CommandRequest r = Valid();
  r.environment["BAD=NAME"] = "x";
  EXPECT_TRUE(Resolve(r).has_value());
  r.environment.clear();
  r.environment["OK"] = std::string("a\0b", 3);
  EXPECT_TRUE(Resolve(r).has_value());
  r.environment.clear();
  r.environment["OK"] = "fine value";
  EXPECT_FALSE(Resolve(r).has_value());
}

MINISWE_TEST(Request_Limits) {
  CommandRequest r = Valid();
  r.timeout = base::Seconds(0);
  EXPECT_TRUE(Resolve(r).has_value());
  r.timeout = base::Seconds(-1);
  EXPECT_TRUE(Resolve(r).has_value());
  r.timeout = base::Hours(25);
  EXPECT_TRUE(Resolve(r).has_value());
  r.timeout = base::Seconds(5);
  EXPECT_FALSE(Resolve(r).has_value());
  r.max_stdout_bytes = size_t{1} << 31;
  EXPECT_TRUE(Resolve(r).has_value());
  r.max_stdout_bytes = 0;  // capture nothing is legal
  EXPECT_FALSE(Resolve(r).has_value());
  r.termination_grace = base::Seconds(601);
  EXPECT_TRUE(Resolve(r).has_value());
}

MINISWE_TEST(Config_Validation) {
  EXPECT_FALSE(ValidateConfig(LocalEnvironmentConfig()).has_value());
  LocalEnvironmentConfig c;
  c.max_concurrent_executions = 0;
  EXPECT_TRUE(ValidateConfig(c).has_value());
  c = LocalEnvironmentConfig();
  c.bash_path = "";
  EXPECT_TRUE(ValidateConfig(c).has_value());
  c = LocalEnvironmentConfig();
  c.default_working_directory = base::FilePath("relative");
  EXPECT_TRUE(ValidateConfig(c).has_value());
  c = LocalEnvironmentConfig();
  c.inherited_environment_variables.push_back("not valid");
  EXPECT_TRUE(ValidateConfig(c).has_value());
}

// ---- Output collection ------------------------------------------------------------

MINISWE_TEST(Collector_EmptyAndChunks) {
  OutputCollector c(100);
  EXPECT_EQ(c.total_bytes(), uint64_t{0});
  EXPECT_FALSE(c.truncated());
  EXPECT_EQ(std::string(c.Append("abc")), std::string("abc"));
  EXPECT_EQ(std::string(c.Append("")), std::string(""));
  EXPECT_EQ(std::string(c.Append("def")), std::string("def"));
  EXPECT_EQ(c.data(), std::string("abcdef"));
  EXPECT_EQ(c.total_bytes(), uint64_t{6});
  EXPECT_FALSE(c.truncated());
}

MINISWE_TEST(Collector_ExactLimitIsNotTruncated) {
  OutputCollector c(4);
  EXPECT_EQ(std::string(c.Append("abcd")), std::string("abcd"));
  EXPECT_FALSE(c.truncated());
  EXPECT_EQ(std::string(c.Append("")), std::string(""));
  EXPECT_FALSE(c.truncated());
  EXPECT_EQ(std::string(c.Append("e")), std::string(""));
  EXPECT_TRUE(c.truncated());
  EXPECT_EQ(c.data(), std::string("abcd"));
  EXPECT_EQ(c.total_bytes(), uint64_t{5});
}

MINISWE_TEST(Collector_StraddlingChunkAndBoundedMemory) {
  OutputCollector c(5);
  EXPECT_EQ(std::string(c.Append("abc")), std::string("abc"));
  EXPECT_EQ(std::string(c.Append("defgh")), std::string("de"));  // only the prefix is kept
  EXPECT_TRUE(c.truncated());
  const std::string big(1 << 20, 'x');
  for (int i = 0; i < 64; ++i) c.Append(big);  // 64 MiB offered
  EXPECT_EQ(c.data().size(), size_t{5});
  EXPECT_EQ(c.total_bytes(), uint64_t{8} + (uint64_t{64} << 20));
}

MINISWE_TEST(Collector_ZeroLimitAndBinary) {
  OutputCollector zero(0);
  EXPECT_EQ(std::string(zero.Append("data")), std::string(""));
  EXPECT_TRUE(zero.truncated());
  EXPECT_EQ(zero.total_bytes(), uint64_t{4});
  OutputCollector c(100);
  const std::string binary("\x00\xff\xfe\x80\n\x00", 6);
  EXPECT_EQ(std::string(c.Append(binary)), binary);
  EXPECT_EQ(c.data().size(), size_t{6});
}

MINISWE_TEST(Collector_SplitUtf8StaysByteExact) {
  const std::string text = "h\xC3\xA9llo \xE2\x82\xAC";  // é and €
  OutputCollector c(100);
  for (char ch : text) c.Append(std::string_view(&ch, 1));  // every byte on its own
  EXPECT_EQ(c.data(), text);
}

MINISWE_TEST(Collector_StreamsAreIndependent) {
  OutputCollector out(3), err(10);
  out.Append("123456");
  err.Append("error");
  EXPECT_TRUE(out.truncated());
  EXPECT_FALSE(err.truncated());
  EXPECT_EQ(err.data(), std::string("error"));
}

// ---- Lifecycle --------------------------------------------------------------------

MINISWE_TEST(Lifecycle_ValidTransitions) {
  ExecutionLifecycle l;
  EXPECT_TRUE(l.Transition(LifecycleState::kStarting));
  EXPECT_TRUE(l.Transition(LifecycleState::kRunning));
  EXPECT_TRUE(l.Transition(LifecycleState::kTerminating));
  EXPECT_TRUE(l.Transition(LifecycleState::kDraining));
  EXPECT_TRUE(l.Transition(LifecycleState::kCompleted));
  EXPECT_TRUE(l.completed());
}

MINISWE_TEST(Lifecycle_InvalidTransitionsChangeNothing) {
  ExecutionLifecycle l;
  EXPECT_FALSE(l.Transition(LifecycleState::kRunning));  // must go through Starting
  EXPECT_EQ(l.state(), LifecycleState::kCreated);
  l.Transition(LifecycleState::kStarting);
  EXPECT_FALSE(l.Transition(LifecycleState::kDraining));
  l.Transition(LifecycleState::kRunning);
  l.Transition(LifecycleState::kDraining);
  EXPECT_FALSE(l.Transition(LifecycleState::kTerminating));  // no going back
  EXPECT_FALSE(l.Transition(LifecycleState::kRunning));
  EXPECT_TRUE(l.Transition(LifecycleState::kCompleted));
  EXPECT_FALSE(l.Transition(LifecycleState::kStarting));  // Completed is final
  EXPECT_FALSE(l.Transition(LifecycleState::kCompleted));
  EXPECT_EQ(l.state(), LifecycleState::kCompleted);
}

MINISWE_TEST(Lifecycle_FirstReasonWins) {
  // Timeout, cancellation and exit race: whichever is observed first is final.
  ExecutionLifecycle a;
  EXPECT_TRUE(a.CommitReason(ExecutionStatus::kTimedOut));
  EXPECT_FALSE(a.CommitReason(ExecutionStatus::kCancelled));
  EXPECT_FALSE(a.CommitReason(ExecutionStatus::kExited));
  EXPECT_EQ(*a.reason(), ExecutionStatus::kTimedOut);
  ExecutionLifecycle b;
  EXPECT_TRUE(b.CommitReason(ExecutionStatus::kExited));
  EXPECT_FALSE(b.CommitReason(ExecutionStatus::kCancelled));
  EXPECT_EQ(*b.reason(), ExecutionStatus::kExited);
}

MINISWE_TEST(Lifecycle_CompletionClaimedOnce) {
  ExecutionLifecycle l;
  EXPECT_TRUE(l.TryClaimCompletion());
  EXPECT_FALSE(l.TryClaimCompletion());
  EXPECT_FALSE(l.TryClaimCompletion());
}

// ---- Child environment ------------------------------------------------------------

MINISWE_TEST(ChildEnv_AllowlistAndCredentialExclusion) {
  FakeEnv parent;
  parent.vars = {{"PATH", "/bin:/usr/bin"}, {"HOME", "/home/u"}, {"LANG", "C"},
                 {"OPENROUTER_API_KEY", "secret"}, {"OPENAI_API_KEY", "secret"},
                 {"AWS_SECRET_ACCESS_KEY", "secret"}, {"SSH_AUTH_SOCK", "/run/agent"},
                 {"BASH_ENV", "/tmp/evil"}, {"ENV", "/tmp/evil"}};
  auto env = BuildChildEnvironment(LocalEnvironmentConfig(), {}, parent);
  EXPECT_EQ(env.at("PATH"), std::string("/bin:/usr/bin"));
  EXPECT_EQ(env.at("HOME"), std::string("/home/u"));
  EXPECT_EQ(env.at("LANG"), std::string("C"));
  EXPECT_EQ(env.size(), size_t{3});  // nothing else, in particular no credentials
  EXPECT_FALSE(env.count("OPENROUTER_API_KEY"));
  EXPECT_FALSE(env.count("SSH_AUTH_SOCK"));
  EXPECT_FALSE(env.count("BASH_ENV"));
}

MINISWE_TEST(ChildEnv_OverridesAndDefaults) {
  FakeEnv parent;  // no PATH at all
  auto env = BuildChildEnvironment(LocalEnvironmentConfig(), {{"FOO", "bar"}}, parent);
  EXPECT_TRUE(env.count("PATH"));  // a sane default, so `bash -c ls` still works
  EXPECT_EQ(env.at("FOO"), std::string("bar"));
  parent.vars["HOME"] = "/home/u";
  env = BuildChildEnvironment(LocalEnvironmentConfig(), {{"HOME", "/override"}}, parent);
  EXPECT_EQ(env.at("HOME"), std::string("/override"));  // explicit override wins
  LocalEnvironmentConfig custom;
  custom.inherited_environment_variables = {"HOME"};
  parent.vars["PATH"] = "/x";
  env = BuildChildEnvironment(custom, {}, parent);
  EXPECT_EQ(env.at("HOME"), std::string("/home/u"));
  EXPECT_EQ(env.at("PATH"), std::string("/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin"));
}

MINISWE_TEST(Signals_AllAreReset) {
  signal(SIGPIPE, SIG_IGN);
  signal(SIGUSR1, SIG_IGN);
  ResetSignalsToDefault();
  EXPECT_TRUE(signal(SIGPIPE, SIG_DFL) == SIG_DFL);
  EXPECT_TRUE(signal(SIGUSR1, SIG_DFL) == SIG_DFL);
}

MINISWE_TEST(Status_Names) {
  EXPECT_EQ(std::string(ExecutionStatusToString(ExecutionStatus::kTimedOut)), std::string("timed_out"));
  EXPECT_EQ(std::string(LifecycleStateToString(LifecycleState::kDraining)), std::string("draining"));
}

}  // namespace miniswe::testing
