#!/usr/bin/env python3
"""Agent overhead: miniswe against mini-SWE-agent (Python) and pi (Node).

Every agent talks to the same scripted model on localhost, which asks for `echo hello`
N times and then ends the run. No real model, network access or API key is involved.
The only commands run are the ones this script scripts. Linux only; see README.md here.
"""

import argparse
import json
import os
import shutil
import statistics
import subprocess
import sys
import tempfile
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

COMMAND = "echo hello"
SUBMIT = "echo COMPLETE_TASK_AND_SUBMIT_FINAL_OUTPUT"
USAGE = {"prompt_tokens": 1, "completion_tokens": 1, "total_tokens": 2}

# mini-SWE-agent's own DefaultAgent, environment and model classes with mini.yaml.
PYTHON_AGENT = '''
import sys
from pathlib import Path
import yaml
import minisweagent
from minisweagent.agents.default import DefaultAgent
from minisweagent.environments.local import LocalEnvironment

kind, base, output = sys.argv[1:]
cfg = yaml.safe_load((Path(minisweagent.__file__).parent / "config" / "mini.yaml").read_text())
templates = {k: cfg["model"][k] for k in ("observation_template", "format_error_template")}
if kind == "litellm":
    from minisweagent.models.litellm_model import LitellmModel
    model = LitellmModel(model_name="openai/mock", model_kwargs={"api_base": base, "api_key": "dummy"},
                         cost_tracking="ignore_errors", **templates)
else:  # sends HTTP itself, no adapter library; pointed at the local server
    from minisweagent.models.openrouter_model import OpenRouterModel
    model = OpenRouterModel(model_name="mock", cost_tracking="ignore_errors", **templates)
    model._api_url = base + "/chat/completions"
agent = DefaultAgent(model, LocalEnvironment(env=cfg["environment"]["env"]), step_limit=0, cost_limit=0,
                     output_path=Path(output),
                     **{k: cfg["agent"][k] for k in ("system_template", "instance_template")})
assert agent.run("bench")["exit_status"] == "Submitted"
'''


class Run:
    """What the server saw during one agent process."""

    def __init__(self, steps):
        self.steps, self.requests, self.results, self.sent, self.turns = steps, 0, 0, None, []


class Handler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"
    disable_nagle_algorithm = True
    run = None

    def log_message(self, *args):
        pass

    def do_POST(self):
        received = time.perf_counter()
        request = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
        run = Handler.run
        # A turn: from the end of our reply to the agent's next request.
        if run.sent is not None:
            run.turns.append(received - run.sent)
        index, run.requests = run.requests, run.requests + 1
        run.results = sum(1 for m in request["messages"]
                          if m.get("role") == "tool" and "hello" in json.dumps(m.get("content")))
        more = index < run.steps
        call = {"id": f"c{index}", "type": "function", "function": {
            "name": "bash", "arguments": json.dumps({"command": COMMAND if more else SUBMIT})}}
        if request.get("stream"):  # pi streams, and ends on a reply without tool calls
            def event(delta, finish=None, usage=None):
                chunk = {"id": "x", "object": "chat.completion.chunk", "created": 0, "model": "mock",
                         "choices": [{"index": 0, "delta": delta, "finish_reason": finish}]}
                if usage:
                    chunk["usage"] = usage
                return f"data: {json.dumps(chunk)}\n\n"
            if more:
                text = (event({"role": "assistant", "content": "next"})
                        + event({"tool_calls": [{"index": 0, **call}]}) + event({}, "tool_calls", USAGE))
            else:
                text = event({"role": "assistant", "content": "done"}) + event({}, "stop", USAGE)
            data = (text + "data: [DONE]\n\n").encode()
            head = b"Content-Type: text/event-stream\r\nTransfer-Encoding: chunked\r\n"
            data = b"%x\r\n%s\r\n0\r\n\r\n" % (len(data), data)
        else:
            data = json.dumps({"id": "x", "object": "chat.completion", "created": 0, "model": "mock",
                               "choices": [{"index": 0, "finish_reason": "tool_calls", "message": {
                                   "role": "assistant", "content": "next", "tool_calls": [call]}}],
                               "usage": USAGE}).encode()
            head = b"Content-Type: application/json\r\nContent-Length: %d\r\n" % len(data)
        self.wfile.write(b"HTTP/1.1 200 OK\r\n" + head + b"\r\n" + data)
        run.sent = time.perf_counter()


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--miniswe", default="build/miniswe", help="Release build of miniswe")
    parser.add_argument("--python", help="interpreter that has mini-swe-agent installed")
    parser.add_argument("--pi", help="pi's dist entry, e.g. node_modules/.bin/pi")
    parser.add_argument("--steps", type=int, default=200)
    parser.add_argument("--rounds", type=int, default=5)
    parser.add_argument("--workdir", help="where agents write their logs (default: a temporary directory)")
    args = parser.parse_args()

    server = ThreadingHTTPServer(("127.0.0.1", 0), Handler)
    threading.Thread(target=server.serve_forever, daemon=True).start()
    base = f"http://127.0.0.1:{server.server_port}/v1"
    work = os.path.abspath(args.workdir) if args.workdir else tempfile.mkdtemp(prefix="agent-bench-")
    os.makedirs(f"{work}/pi", exist_ok=True)
    # Nothing of the caller's environment (keys, proxies, agent settings) is passed on.
    env = {"PATH": "/usr/bin:/bin", "HOME": work, "LANG": "C.UTF-8"}

    agents = {}
    agents["MiniSWE++"] = ([os.path.abspath(args.miniswe), "--model=mock", f"--base-url={base}", "--no-auth",
                            "--task=bench", "--yolo", "--exit-immediately", "--cost-limit=0",
                            f"--output={work}/miniswe.traj.json"], env)
    if args.python:
        script = f"{work}/python_agent.py"
        with open(script, "w") as f:
            f.write(PYTHON_AGENT)
        python_env = dict(env, MSWEA_SILENT_STARTUP="1", MSWEA_GLOBAL_CONFIG_DIR=f"{work}/mswea",
                          LITELLM_LOCAL_MODEL_COST_MAP="True", OPENROUTER_API_KEY="dummy",
                          PYTHONDONTWRITEBYTECODE="1")
        for name, kind in (("mini-SWE-agent, direct HTTP", "openrouter"),
                           ("mini-SWE-agent, default (LiteLLM)", "litellm")):
            # abspath keeps a virtualenv's interpreter symlink as it is.
            agents[name] = ([os.path.abspath(args.python), script, kind, base, f"{work}/{kind}.traj.json"], python_env)
    if args.pi:
        node = shutil.which("node") or sys.exit("node not found")
        with open(f"{work}/pi/models.json", "w") as f:
            json.dump({"providers": {"mock": {"baseUrl": base, "api": "openai-completions", "apiKey": "dummy",
                      "models": [{"id": "mock", "contextWindow": 10000000, "maxTokens": 4096}]}}}, f)
        agents["pi (Node)"] = (
            [node, os.path.abspath(args.pi), "-p", "--offline", "--no-extensions", "--no-mcp", "--no-skills",
             "--no-prompt-templates", "--no-themes", "--no-context-files", "--tools", "bash", "--provider", "mock",
             "--model", "mock", "--thinking", "off", "--session-dir", f"{work}/pi/sessions", "bench"],
            dict(env, PATH=f"{os.path.dirname(node)}:/usr/bin:/bin", PI_CODING_AGENT_DIR=f"{work}/pi",
                 PI_OFFLINE="1"))

    def measure(name, steps):
        command, command_env = agents[name]
        Handler.run = run = Run(steps)
        with open(f"{work}/stderr.log", "w") as errors:
            started = time.perf_counter()
            process = subprocess.Popen(command, env=command_env, cwd=work, stdin=subprocess.DEVNULL,
                                       stdout=subprocess.DEVNULL, stderr=errors)
            _, status, usage = os.wait4(process.pid, 0)
            wall = time.perf_counter() - started
        process.returncode = os.waitstatus_to_exitcode(status)
        # An agent that skipped work must not look fast.
        if status != 0 or run.requests != steps + 1 or run.results != steps:
            with open(f"{work}/stderr.log") as errors:
                sys.exit(f"{name} failed: exit {process.returncode}, {run.requests} requests, "
                         f"{run.results} command results\n{errors.read()[-2000:]}")
        return wall, usage.ru_utime + usage.ru_stime, usage.ru_maxrss / 1024, run.turns

    for name in agents:
        measure(name, 1)  # warm the file cache
    short = {name: [] for name in agents}
    long = {name: [] for name in agents}
    for _ in range(args.rounds):
        for name in agents:  # interleaved, so load changes hit everyone
            short[name].append(measure(name, 1))
            long[name].append(measure(name, args.steps))
    server.shutdown()

    median = statistics.median
    rows = [
        ("Start and finish one step", lambda n: f"{1000 * median(r[0] for r in short[n]):.0f} ms"),
        (f"Total, {args.steps} steps", lambda n: f"{median(r[0] for r in long[n]):.2f} s"),
        ("Turn, median", lambda n: f"{1000 * median(t for r in long[n] for t in r[3]):.1f} ms"),
        ("Turn, first 20", lambda n: f"{1000 * median(t for r in long[n] for t in r[3][:20]):.1f} ms"),
        ("Turn, last 20", lambda n: f"{1000 * median(t for r in long[n] for t in r[3][-20:]):.1f} ms"),
        ("CPU time", lambda n: f"{median(r[1] for r in long[n]):.2f} s"),
        ("Peak memory", lambda n: f"{median(r[2] for r in long[n]):.0f} MB"),
    ]
    print(f"{args.rounds} rounds, load average {os.getloadavg()[0]:.1f}, logs in {work}\n")
    print("| | " + " | ".join(agents) + " |")
    print("| --- " * (len(agents) + 1) + "|")
    for label, value in rows:
        print(f"| {label} | " + " | ".join(value(n) for n in agents) + " |")


if __name__ == "__main__":
    main()
