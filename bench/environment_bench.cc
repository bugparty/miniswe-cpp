// Copyright 2026 MiniSWE++ contributors
// Use of this source code is governed by a BSD-style license.

/// @file
/// Measures LocalEnvironment overhead with small harmless workloads. Not part of the
/// library or the tests. Numbers describe process execution only, not agent performance.

#include <dirent.h>

#include <algorithm>
#include <cstdio>
#include <string>
#include <vector>

#include "base/at_exit.h"
#include "base/command_line.h"
#include "base/feature_list.h"
#include "base/files/file_descriptor_watcher_posix.h"
#include "base/files/file_util.h"
#include "base/functional/bind.h"
#include "base/run_loop.h"
#include "base/task/single_thread_task_executor.h"
#include "base/task/single_thread_task_runner.h"
#include "base/task/thread_pool/thread_pool_instance.h"
#include "base/timer/timer.h"
#include "foundation/allocator/foundation_allocator.h"
#include "miniswe/environment/local/local_environment.h"

using namespace miniswe::environment;

namespace {

CommandRequest Req(const std::string& command) {
  CommandRequest r;
  r.command = command;
  r.working_directory = base::FilePath("/tmp");
  return r;
}

struct Stats {
  std::vector<double> ms;
  void Add(double v) { ms.push_back(v); }
  double Pct(double p) {
    std::sort(ms.begin(), ms.end());
    return ms.empty() ? 0 : ms[std::min(ms.size() - 1, static_cast<size_t>(p * ms.size()))];
  }
};

/// Runs |total| commands keeping |parallel| in flight; returns wall time in seconds.
double RunBatch(LocalEnvironment& env, const std::string& command, int total, int parallel,
                Stats* latency) {
  base::RunLoop loop;
  int started = 0, finished = 0, failures = 0;
  std::vector<std::unique_ptr<ExecutionHandle>> handles;
  std::function<void()> launch = [&] {
    ++started;
    handles.push_back(env.Execute(
        Req(command), OutputCallback(),
        base::BindOnce(
            [](std::function<void()>* launch, int* started, int total, int* finished, int* failures,
               Stats* latency, base::OnceClosure* quit, CommandResult r) {
              if (!r.ok()) ++*failures;
              if (latency) latency->Add(r.duration.InMillisecondsF());
              ++*finished;
              if (*started < total) (*launch)();
              else if (*finished == total) std::move(*quit).Run();
            },
            &launch, &started, total, &finished, &failures, latency,
            base::Owned(new base::OnceClosure(loop.QuitClosure())))));
  };
  const base::TimeTicks begin = base::TimeTicks::Now();
  for (int i = 0; i < std::min(parallel, total); ++i) launch();
  loop.Run();
  if (failures) std::printf("  !! %d failures\n", failures);
  return (base::TimeTicks::Now() - begin).InSecondsF();
}

CommandResult RunOne(LocalEnvironment& env, CommandRequest request) {
  base::RunLoop loop;
  CommandResult out;
  auto handle = env.Execute(std::move(request), OutputCallback(),
                            base::BindOnce(
                                [](CommandResult* out, base::OnceClosure quit, CommandResult r) {
                                  *out = std::move(r);
                                  std::move(quit).Run();
                                },
                                &out, loop.QuitClosure()));
  loop.Run();
  return out;
}

long StatusKb(const char* key) {
  std::string text;
  base::ReadFileToString(base::FilePath("/proc/self/status"), &text);
  const size_t pos = text.find(key);
  return pos == std::string::npos ? -1 : std::atol(text.c_str() + pos + std::string(key).size());
}

int OpenFds() {
  int n = 0;
  if (DIR* d = opendir("/proc/self/fd")) {
    while (readdir(d)) ++n;
    closedir(d);
  }
  return n - 3;
}

}  // namespace

int main(int argc, char** argv) {
  foundation::InitializeAllocator();
  base::AtExitManager at_exit;
  base::CommandLine::Init(argc, argv);
  base::FeatureList::InitInstance("", "");
  base::SingleThreadTaskExecutor executor(base::MessagePumpType::IO);
  base::ThreadPoolInstance::CreateAndStartWithDefaultParams("bench");
  {
    base::FileDescriptorWatcher watcher(executor.task_runner());
    LocalEnvironmentConfig config;
    config.max_concurrent_executions = 128;
    LocalEnvironment env(config);
    RunBatch(env, ":", 20, 1, nullptr);  // warm up
    const int fds_before = OpenFds();

    for (const char* command : {":", "echo hello", "ls / >/dev/null"}) {
      Stats latency;
      const double wall = RunBatch(env, command, 500, 1, &latency);
      std::printf("sequential %-18s n=500  p50 %.2f ms  p95 %.2f ms  %.0f cmd/s\n", command,
                  latency.Pct(0.5), latency.Pct(0.95), 500 / wall);
    }
    for (int parallel : {1, 8, 32, 64}) {
      Stats latency;
      const double wall = RunBatch(env, ":", 1000, parallel, &latency);
      std::printf("concurrency %-3d n=1000  p50 %.2f ms  p95 %.2f ms  %.0f cmd/s\n", parallel,
                  latency.Pct(0.5), latency.Pct(0.95), 1000 / wall);
    }

    // Capture throughput and memory under large output.
    {
      const long rss_before = StatusKb("VmRSS:");
      CommandRequest request = Req("head -c 1000000000 /dev/zero");
      request.max_stdout_bytes = 1 << 20;
      CommandResult r = RunOne(env, request);
      std::printf("drain 1 GB, 1 MiB captured: %.2f s (%.0f MB/s), peak RSS %ld -> %ld kB\n",
                  r.duration.InSecondsF(), r.stdout_bytes_received / 1e6 / r.duration.InSecondsF(),
                  rss_before, StatusKb("VmHWM:"));
      request = Req("head -c 200000000 /dev/zero");
      request.max_stdout_bytes = 256 << 20;
      r = RunOne(env, request);
      std::printf("capture 200 MB completely: %.2f s (%.0f MB/s)\n", r.duration.InSecondsF(),
                  r.stdout_data.size() / 1e6 / r.duration.InSecondsF());
    }

    // Event loop responsiveness: lateness of a 2 ms timer while 8 commands print.
    {
      Stats lateness;
      base::TimeTicks expected = base::TimeTicks::Now() + base::Milliseconds(2);
      base::RepeatingTimer timer;
      timer.Start(FROM_HERE, base::Milliseconds(2), base::BindRepeating(
          [](Stats* s, base::TimeTicks* expected) {
            const base::TimeTicks now = base::TimeTicks::Now();
            s->Add(std::max(0.0, (now - *expected).InMillisecondsF()));
            *expected = now + base::Milliseconds(2);
          },
          &lateness, &expected));
      RunBatch(env, "head -c 100000000 /dev/zero", 8, 8, nullptr);
      std::printf("2 ms timer lateness while 8 x 100 MB streams: p50 %.2f ms  p99 %.2f ms  max %.2f ms (n=%zu)\n",
                  lateness.Pct(0.5), lateness.Pct(0.99), lateness.Pct(1.0), lateness.ms.size());
    }

    // Cancellation and cleanup latency.
    for (const char* command : {"sleep 60", "trap '' TERM; sleep 60"}) {
      Stats latency;
      for (int i = 0; i < 20; ++i) {
        base::RunLoop loop;
        base::TimeTicks cancelled_at;
        CommandRequest request = Req(command);
        request.termination_grace = base::Milliseconds(200);
        std::unique_ptr<ExecutionHandle> handle;
        base::OneShotTimer cancel_timer;
        handle = env.Execute(
            request, OutputCallback(),
            base::BindOnce(
                [](Stats* s, base::TimeTicks* at, base::OneShotTimer* timer,
                   base::OnceClosure quit, CommandResult r) {
                  timer->Stop();
                  if (!at->is_null()) {
                    s->Add((base::TimeTicks::Now() - *at).InMillisecondsF());
                  }
                  std::move(quit).Run();
                },
                &latency, &cancelled_at, &cancel_timer, loop.QuitClosure()));
        cancel_timer.Start(
            FROM_HERE, base::Milliseconds(20),
            base::BindOnce(
                [](ExecutionHandle* h, base::TimeTicks* at) {
                  *at = base::TimeTicks::Now();
                  h->Cancel();
                },
                handle.get(), &cancelled_at));
        loop.Run();
      }
      std::printf("cancel -> completion, %-24s p50 %.2f ms  max %.2f ms (grace 200 ms)\n", command,
                  latency.Pct(0.5), latency.Pct(1.0));
    }
    std::printf("open descriptors before %d, after %d\n", fds_before, OpenFds());
  }
  base::ThreadPoolInstance::Get()->Shutdown();
  return 0;
}
