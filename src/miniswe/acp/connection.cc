// Copyright 2026 MiniSWE++ contributors
// Use of this source code is governed by a BSD-style license.

#include "miniswe/acp/connection.h"

#include <errno.h>
#include <fcntl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cmath>
#include <utility>
#include <vector>

#include "base/functional/bind.h"
#include "base/json/json_reader.h"
#include "base/task/single_thread_task_runner.h"

namespace miniswe::acp {

namespace {

constexpr int kParseError = -32700;
constexpr int kInvalidRequest = -32600;
constexpr int kInvalidParams = -32602;
constexpr int kInternalError = -32603;
constexpr int kUnsupportedVersion = -32022;
constexpr int kProtocolVersion = 2;

bool IsSocket(int fd) {
  struct stat st;
  return fstat(fd, &st) == 0 && S_ISSOCK(st.st_mode);
}

/// Makes |fd| non-blocking; returns its flags as they were, or -1.
int SetNonBlocking(int fd) {
  const int flags = fcntl(fd, F_GETFL);
  if (flags >= 0) fcntl(fd, F_SETFL, flags | O_NONBLOCK);
  return flags;
}

/// |value| as an integer id if it is a JSON number with an integral value.
std::optional<int64_t> AsInteger(const base::Value& value) {
  if (value.is_int()) return value.GetInt();
  if (value.is_double()) {
    const double d = value.GetDouble();
    if (std::floor(d) == d && std::fabs(d) < 9e15) return static_cast<int64_t>(d);
  }
  return std::nullopt;
}

base::DictValue ErrorObject(int code, const std::string& message,
                            std::optional<base::Value> data) {
  base::DictValue error;
  error.Set("code", code);
  error.Set("message", ToValidUtf8(message));
  if (data) error.Set("data", std::move(*data));
  return error;
}

}  // namespace

Connection::Connection(int in_fd, int out_fd, Handlers handlers)
    : in_fd_(in_fd),
      out_fd_(out_fd),
      out_is_socket_(IsSocket(out_fd)),
      handlers_(std::move(handlers)) {}

Connection::~Connection() {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  // The flags belong to the open file, which the program's parent and children share.
  if (started_) {
    if (out_flags_ >= 0) fcntl(out_fd_, F_SETFL, out_flags_);
    if (in_flags_ >= 0) fcntl(in_fd_, F_SETFL, in_flags_);
  }
}

void Connection::Start() {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  if (started_ || closed_) return;
  started_ = true;
  in_flags_ = SetNonBlocking(in_fd_);
  out_flags_ = SetNonBlocking(out_fd_);
  read_watch_ = base::FileDescriptorWatcher::WatchReadable(
      in_fd_, base::BindRepeating(&Connection::OnReadable, base::Unretained(this)));
}

void Connection::OnReadable() {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  if (closed_) return;
  char chunk[65536];
  const ssize_t n = read(in_fd_, chunk, sizeof(chunk));
  if (n < 0) {
    if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) Close();
    return;
  }
  if (n == 0) {  // EOF
    Close();
    return;
  }
  base::WeakPtr<Connection> self = weak_factory_.GetWeakPtr();
  splitter_.Feed(std::string_view(chunk, static_cast<size_t>(n)));
  while (std::optional<std::string> line = splitter_.Next()) {
    if (line->empty()) continue;
    HandleLine(*line);
    if (!self || closed_) return;  // a handler may have destroyed or closed us
  }
  if (splitter_.overflowed()) Close();
}

void Connection::HandleLine(const std::string& line) {
  base::WeakPtr<Connection> self = weak_factory_.GetWeakPtr();
  std::optional<base::Value> parsed = base::JSONReader::Read(line, base::JSON_PARSE_RFC);
  if (!parsed) {
    SendError(base::Value(), kParseError, "Parse error");
    return;
  }
  if (!parsed->is_dict()) {
    SendError(base::Value(), kInvalidRequest, "Invalid Request");
    return;
  }
  base::DictValue& message = parsed->GetDict();
  const base::Value* id = message.Find("id");
  if (id && !(id->is_string() || AsInteger(*id))) {  // null, boolean, fractional, ...
    SendError(base::Value(), kInvalidRequest, "Invalid Request: bad id");
    return;
  }
  const std::string* method = message.FindString("method");
  if (method) {
    base::Value* params = message.Find("params");
    if (id) {
      HandleRequest(*id, *method, params);
    } else {
      HandleNotification(*method, params);
    }
    return;
  }
  if (id && (message.Find("result") || message.Find("error"))) {
    HandleResponse(message);
    return;
  }
  SendError(id ? id->Clone() : base::Value(), kInvalidRequest, "Invalid Request");
}

void Connection::HandleRequest(const base::Value& id,
                               const std::string& method,
                               base::Value* params) {
  base::DictValue dict;
  if (params) {
    if (!params->is_dict()) {
      SendError(id, kInvalidParams, "Invalid params: expected an object");
      return;
    }
    dict = std::move(params->GetDict());
  }
  base::WeakPtr<Connection> self = weak_factory_.GetWeakPtr();

  if (method == "initialize") {
    if (initialized_) {
      SendError(id, kInvalidRequest, "Already initialized");
      return;
    }
    const base::Value* version = dict.Find("protocolVersion");
    std::optional<int64_t> number = version ? AsInteger(*version) : std::nullopt;
    if (number != kProtocolVersion) {
      base::ListValue supported;
      supported.Append(kProtocolVersion);
      base::DictValue data;
      data.Set("requested", number ? base::Value(static_cast<double>(*number)) : base::Value());
      data.Set("supported", std::move(supported));
      SendError(id, kUnsupportedVersion, "Unsupported protocol version",
                base::Value(std::move(data)));
      return;
    }
    base::DictValue result;
    if (handlers_.initialize) result = handlers_.initialize.Run(dict);
    if (!self) return;
    result.Set("protocolVersion", kProtocolVersion);
    initialized_ = true;
    SendResult(id, base::Value(std::move(result)));
    return;
  }

  if (!initialized_) {
    SendError(id, kInvalidRequest, "Not initialized");
    return;
  }
  if (!handlers_.request) {
    SendError(id, kInternalError, "No handler");
    return;
  }
  Reply reply = base::BindOnce(
      [](base::WeakPtr<Connection> self, base::Value id,
         base::expected<base::Value, Error> result) {
        if (self) self->SendResult(id, std::move(result));
      },
      self, id.Clone());
  request_id_ = id.Clone();
  handlers_.request.Run(method, std::move(dict), std::move(reply));
  if (self) request_id_ = base::Value();
}

void Connection::HandleNotification(const std::string& method, base::Value* params) {
  if (!initialized_) return;
  base::DictValue dict;
  if (params && params->is_dict()) dict = std::move(params->GetDict());
  if (method == "$/cancel_request") {
    const base::Value* id = dict.Find("requestId");
    if (id && handlers_.cancel_request) handlers_.cancel_request.Run(*id);
    return;
  }
  if (handlers_.notification) handlers_.notification.Run(method, std::move(dict));
}

void Connection::HandleResponse(const base::DictValue& message) {
  std::optional<int64_t> id = AsInteger(*message.Find("id"));
  if (!id) return;  // ours are numbers
  auto it = pending_.find(*id);
  if (it == pending_.end()) return;  // not ours, or cancelled
  Reply reply = std::move(it->second);
  pending_.erase(it);
  if (const base::DictValue* error = message.FindDict("error")) {
    Error e{error->FindInt("code").value_or(kInternalError),
            error->FindString("message") ? *error->FindString("message") : std::string(),
            std::nullopt};
    if (const base::Value* data = error->Find("data")) e.data = data->Clone();
    std::move(reply).Run(base::unexpected(std::move(e)));
  } else if (const base::Value* result = message.Find("result");
             result && !message.Find("error")) {
    std::move(reply).Run(result->Clone());
  } else {  // `error` that is not an object, or neither member
    std::move(reply).Run(base::unexpected(
        Error{kInternalError, "Malformed response from the client", std::nullopt}));
  }
}

void Connection::SendResult(const base::Value& id,
                            base::expected<base::Value, Error> result) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  if (!result.has_value()) {
    SendError(id, result.error().code, result.error().message, std::move(result.error().data));
    return;
  }
  base::DictValue message;
  message.Set("jsonrpc", "2.0");
  message.Set("id", id.Clone());
  message.Set("result", std::move(result.value()));
  std::string line = EncodeLine(base::Value(std::move(message)));
  if (line.empty()) {
    SendError(id, kInternalError, "The result cannot be encoded");
    return;
  }
  SendLine(std::move(line));
}

void Connection::SendError(const base::Value& id,
                           int code,
                           const std::string& message,
                           std::optional<base::Value> data) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  base::DictValue response;
  response.Set("jsonrpc", "2.0");
  response.Set("id", id.Clone());
  response.Set("error", ErrorObject(code, message, std::move(data)));
  Send(base::Value(std::move(response)));
}

void Connection::Send(const base::Value& message) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  if (closed_) return;
  std::string line = EncodeLine(message);
  if (line.empty()) return;  // cannot happen for what the callers build
  SendLine(std::move(line));
}

void Connection::SendLine(std::string line) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  if (closed_) return;
  out_ += line;
  Flush();
}

void Connection::Flush() {
  while (!closed_ && out_offset_ < out_.size()) {
    const char* data = out_.data() + out_offset_;
    const size_t size = out_.size() - out_offset_;
    const ssize_t n = out_is_socket_ ? send(out_fd_, data, size, MSG_NOSIGNAL)
                                     : write(out_fd_, data, size);
    if (n > 0) {
      out_offset_ += static_cast<size_t>(n);
      continue;
    }
    if (n < 0 && errno == EINTR) continue;
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
      if (!write_watch_) {
        write_watch_ = base::FileDescriptorWatcher::WatchWritable(
            out_fd_, base::BindRepeating(&Connection::Flush, base::Unretained(this)));
      }
      return;
    }
    Close();  // EPIPE and the like
    return;
  }
  if (closed_) return;
  out_.clear();
  out_offset_ = 0;
  write_watch_.reset();
}

void Connection::Notify(const std::string& method, base::DictValue params) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  base::DictValue message;
  message.Set("jsonrpc", "2.0");
  message.Set("method", method);
  message.Set("params", std::move(params));
  Send(base::Value(std::move(message)));
}

int64_t Connection::Request(const std::string& method, base::DictValue params, Reply reply) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  const int64_t id = next_id_++;
  if (closed_) {
    base::SingleThreadTaskRunner::GetCurrentDefault()->PostTask(
        FROM_HERE,
        base::BindOnce(
            [](Reply reply) {
              std::move(reply).Run(
                  base::unexpected(Error{kInternalError, "Connection closed", std::nullopt}));
            },
            std::move(reply)));
    return id;
  }
  pending_.emplace(id, std::move(reply));
  base::DictValue message;
  message.Set("jsonrpc", "2.0");
  message.Set("id", static_cast<int>(id));
  message.Set("method", method);
  message.Set("params", std::move(params));
  Send(base::Value(std::move(message)));
  return id;
}

void Connection::CancelRequest(int64_t id) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  if (pending_.erase(id) == 0) return;  // answered, cancelled or never ours
  base::DictValue params;
  params.Set("requestId", static_cast<int>(id));
  Notify("$/cancel_request", std::move(params));
}

void Connection::Close() {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  if (closed_) return;
  closed_ = true;
  read_watch_.reset();
  write_watch_.reset();
  out_.clear();
  out_offset_ = 0;
  std::vector<Reply> pending;
  for (auto& entry : pending_) pending.push_back(std::move(entry.second));
  pending_.clear();
  base::SingleThreadTaskRunner::GetCurrentDefault()->PostTask(
      FROM_HERE, base::BindOnce(&Connection::Finish, weak_factory_.GetWeakPtr(),
                                std::move(pending)));
}

void Connection::Finish(std::vector<Reply> pending) {
  DCHECK_CALLED_ON_VALID_SEQUENCE(sequence_checker_);
  base::WeakPtr<Connection> self = weak_factory_.GetWeakPtr();
  for (Reply& reply : pending) {
    std::move(reply).Run(
        base::unexpected(Error{kInternalError, "Connection closed", std::nullopt}));
    if (!self) return;
  }
  if (handlers_.closed) std::move(handlers_.closed).Run();
}

}  // namespace miniswe::acp
