# MiniSWE++ Chat Completions client: C++ API

Target: CMake `chat_completion_client` (a static library over the Chromium Foundation release package; it does not pull in the CLI. An executable that links it must call `foundation::InitializeAllocator()` first, like every Foundation program). Headers live under `src/miniswe`; the namespaces are `miniswe` (transport) and `miniswe::openai`.

```cmake
add_executable(my_agent main.cc)
target_link_libraries(my_agent PRIVATE chat_completion_client)
```

## Runtime requirements

Create the client on a thread that runs an IO message pump and keep that loop running while requests are active:

```cpp
foundation::InitializeAllocator();
base::AtExitManager at_exit;
base::CommandLine::Init(argc, argv);
base::FeatureList::InitInstance("", "");
base::SingleThreadTaskExecutor executor(base::MessagePumpType::IO);
base::ThreadPoolInstance::CreateAndStartWithDefaultParams("my_agent");
{
  miniswe::openai::ChatCompletionClient client(config);   // one per process is enough
  ...                                                     // RunLoop
}                                                          // client first, ...
base::ThreadPoolInstance::Get()->Shutdown();               // ... then the thread pool
```

Do this once per process, not per request. One client holds one long-lived `net::URLRequestContext`, so requests reuse connections and TLS sessions. Pass `ClientConfig::url_request_context` to share a context you own (it must outlive the client).

## Usage

```cpp
using namespace miniswe::openai;

ClientConfig config;
config.base_url = "https://openrouter.ai/api/v1";
config.api_key = ApiKeyFromEnvironment("OPENROUTER_API_KEY");
ChatCompletionClient client(config);

ChatCompletionRequest request;
request.model = "some/model";
request.messages.push_back(ChatMessage::System("You are a helpful assistant."));
request.messages.push_back(ChatMessage::User("Hello"));
request.stream_include_usage = true;

std::unique_ptr<RequestHandle> handle = client.StreamCompletion(
    std::move(request),
    base::BindRepeating([](ChatCompletionDelta d) { fputs(d.content.c_str(), stdout); }),
    base::BindOnce([](CompletionResult r) {
      if (!r.ok()) { /* r.error->category, message, http_status, ... */ return; }
      const ChatMessage& reply = r.completion->choices[0].message;  // reply.Text()
    }));
```

`CreateCompletion(request, on_complete)` is the non-streaming call. Both always return a handle and always invoke `on_complete` exactly once.

## Types

| Type | Purpose |
|---|---|
| `ChatCompletionRequest` | `model`, `messages`, `temperature`, `top_p`, `max_completion_tokens`, `max_tokens`, `n`, `stop`, `tools`, `tool_choice`, `parallel_tool_calls`, `reasoning_effort`, `stream`, `stream_include_usage`, `extra_body` |
| `ChatMessage` | `role` (system, developer, user, assistant, tool); `content` is `optional<vector<ContentPart>>` (null for tool-call-only assistant turns; only text parts exist, so image parts can be added later); `tool_calls`; `tool_call_id`; `reasoning_content`/`refusal` (read from responses, never sent); `extra` |
| `ToolCall` | `id`, `type`, `name`, `arguments` (the exact string the model produced; never parsed by the client) |
| `ToolDefinition`, `ToolChoice` | function name, description, JSON-Schema `parameters` (`base::DictValue`), `strict`; auto / none / required / a named function |
| `ChatCompletion` | `id`, `model`, `created`, `system_fingerprint`, `service_tier`, `choices`, `usage`, `extra` (unrecognized fields) |
| `Choice` | `index`, `message`, `finish_reason` (enum, `kUnknown` for new values) + `finish_reason_raw`, `extra` |
| `Usage` | `prompt_tokens`, `completion_tokens`, `total_tokens`, `cached_tokens`, `reasoning_tokens`, `cost`, each `optional`: unreported is not zero |
| `ChatCompletionDelta` | one streaming update: `choice_index` (-1 for usage-only chunks), `role`, `content`, `reasoning_content` (never mixed into `content`), `refusal`, `tool_calls` (fragments: `index`, `id`, `name`, `arguments`), `finish_reason`, `usage` |
| `CompletionResult` | `error` (nullopt on success), `completion`, `partial`, `metrics` |
| `ChatError` | `category`, `message`, `http_status`, `net_error`, `provider_code/message/type`, `request_id`, `retry_after`, `incomplete`, `timeout_kind` |
| `RequestMetrics` | `time_to_headers`, `time_to_first_byte`, `time_to_first_content`, `total_duration`, `response_bytes`, `prompt_tokens`, `completion_tokens`, `http_status`, `net_error`, `success`, `error_category`, `request_id` (all `base::TimeTicks` based) |

`ChatMessage`, `ChatCompletionRequest` and `ChatCompletion` contain JSON dictionaries and are move-only; use `Clone()` for a copy (a conversation history is a `std::vector<ChatMessage>` whose elements you `Clone()` into each request).

Error categories: `kInvalidConfig`, `kInvalidRequest`, `kNetwork`, `kDns`, `kTls`, `kHttp`, `kAuthentication` (401/403), `kRateLimited` (429, with `retry_after`), `kProviderApi` (error object, also inside a 200 response or a stream), `kJsonParse`, `kSseParse`, `kIncomplete`, `kResponseTooLarge`, `kTimeout` (`timeout_kind` is `headers`, `idle` or `request`), `kCancelled`, `kTooManyRequests`, `kRedirectBlocked`. Transport failures (`kNetwork`, `kDns`, `kTls`, `kTimeout`, `kRedirectBlocked`) carry `net_error` or the timeout kind; protocol failures (`kJsonParse`, `kSseParse`, `kProviderApi`, ...) do not.

## Lifetime, threading and cancellation (the contract)

* **Accepted requests.** Every `CreateCompletion`/`StreamCompletion` call returns a non-null handle and delivers exactly one completion callback, including invalid configuration, invalid requests (this includes extension-field conflicts, see below), the concurrent request limit, timeouts, HTTP and parse errors, cancellation and client destruction.
* **When callbacks run.** The completion callback never runs inside `CreateCompletion`, `StreamCompletion` or `Cancel()`; it runs from a later task on the client's sequence. The delta callback runs on the same sequence, only before the completion callback, and never after the request reached a terminal state (cancelled, failed, finished).
* **Client destruction.** `~ChatCompletionClient()` cancels everything in flight. The still-pending completion callbacks run synchronously inside the destructor, with `kCancelled` and any partial output; they must not touch the client. Destroying the client from inside a delta callback is not supported; destroying it from inside a completion callback is.
* **Handles.** A `RequestHandle` is a weak control. Destroying it does not cancel the request; call `Cancel()`. It may outlive the request or the client (`Cancel()` is then a no-op). `Cancel()` is idempotent and safe inside the delta callback: no further delta is delivered after the cancelling callback returns, and the result reports `kCancelled` with the output accumulated so far (`partial = true`).
* **Sequence.** The client is not thread-safe. Create, use and destroy it on one sequence with an IO message pump; all callbacks run there. Blocking work (terminal input, files, running tools) belongs on `base::ThreadPool`, not on that sequence.
* **Partial output.** When a stream fails after output arrived, `CompletionResult::completion` holds what was accumulated and `partial` is true. Treat it as incomplete; the client never retries or resumes a stream.
* **Success of a stream** means `data: [DONE]` arrived, or the server ended the response cleanly after every choice reported a finish reason. A connection that closes earlier is `kIncomplete`.

## Requests

* `base_url` is joined with `/chat/completions` without duplicating it: `https://api.openai.com/v1` and `https://api.openai.com/v1/` both give `https://api.openai.com/v1/chat/completions`; a URL already ending in `/chat/completions` is used as is; a query (e.g. `?api-version=...`) is kept. Include `/v1` where the provider needs it (`http://localhost:8080` gives `http://localhost:8080/chat/completions`). Credentials and fragments in the URL are rejected.
* `extra_body` is merged into the JSON body. Keys the client writes for this request are a conflict and the request fails with `kInvalidRequest`: `model`, `messages`, `stream` always, and `temperature`, `top_p`, `max_completion_tokens`, `max_tokens`, `n`, `stop`, `tools`, `tool_choice`, `parallel_tool_calls`, `reasoning_effort`, `stream_options` when the matching typed field is set. An extension for a typed field you did not set is allowed. `ChatMessage::extra` follows the same rule inside a message.
* `stream_include_usage` sends `stream_options.include_usage`; providers that ignore it simply report no usage (`Usage` stays unset).
* `reasoning_effort` is sent as given (`none`, `minimal`, `low`, `medium`, `high`, `xhigh`, `max`); unset, nothing is sent and the server decides.
* `FetchModelInfo(model, done)` asks the server which of these it takes and how large its window is, with the key and headers of a chat request and no redirects. For OpenRouter (`openrouter.ai` and its subdomains) it reads `GET <base>/model/<model>`, for any other server `GET /props` at its root (llama-server). `done` gets a `ModelInfo`: `values` (`none` first when the model can do without thinking, then rising; possibly empty; only if `values_known`) and `context_window` (llama-server's `n_ctx` of a slot, OpenRouter's `context_length`; unset if the reply has none), or `nullopt` after `model_info_timeout` (3 s), an error, a redirect, a body over 1 MB or a reply that tells neither. It runs once, from a later task or from the destructor, and does not count in `active_requests()`. `ModelInfoUrl()` and `ParseModelInfo()` are the two halves without I/O.
* Not supported yet: multimodal content parts, automatic retries (a retry can bill twice and cannot resume a stream, so it is left to the caller), HTTP proxies other than direct connections in the client-owned context.

## Security behavior

* TLS verification is Chromium's and cannot be turned off through this API.
* **Redirects are never followed.** A redirect response ends the request with `kRedirectBlocked`, so the API key and extra headers cannot reach another origin. Cookies are not stored or sent (client-owned context) and the HTTP cache is bypassed.
* An API key is sent only over `https`, or over `http` to a loopback host; `allow_insecure_http_credentials` overrides that. An empty key is rejected unless `allow_unauthenticated` is set. Keys are never written to logs or error messages by this library. Obtain them with `ApiKeyFromEnvironment(name)` rather than the command line.
* Extra headers are validated (no CR/LF, no `Authorization`, `Content-Type`, `Content-Length`, `Host`, `Transfer-Encoding`, `Connection`).
* Limits (`ClientConfig`): request body, raw response bytes, SSE line and event size, accumulated streamed content, tool-argument size, concurrent requests, and the three deadlines `header_timeout` (until headers arrive; for a non-streaming request that covers the whole generation), `idle_timeout` (gap between body reads while streaming) and `request_timeout` (total).
* Model output and server responses are treated as untrusted data. The client never executes anything; tool execution belongs to the caller.

## Layers

`transport/http_client.h` carries bytes (POST, headers, incremental body, deadlines, response-size limit, structured failures) and knows nothing about OpenAI. `transport/sse_decoder.h` decodes any `text/event-stream` (arbitrary chunking, LF/CRLF/CR, BOM, multi-line data, comments, `id`/`retry`, limits) and treats `[DONE]` as ordinary data. `model/openai/chat_completion_encoder.h` and `chat_completion_decoder.h` convert between the types above and JSON and are testable without a network. `stream_accumulator.h` folds chunks into deltas and the final completion; tool calls are keyed by `(choice index, tool call index)`, with a fallback for providers that omit `index`. See [architecture.md](architecture.md).
