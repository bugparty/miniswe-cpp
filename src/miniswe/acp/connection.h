// Copyright 2026 MiniSWE++ contributors
// Use of this source code is governed by a BSD-style license.

/// @file
/// The agent side of an ACP (Agent Client Protocol) connection: JSON-RPC 2.0, one message
/// per line, over a pair of file descriptors (the agent's stdin and stdout). Depends only
/// on the Foundation.
///
/// Writing to a pipe whose reader has gone raises `SIGPIPE`; the program must ignore that
/// signal (`signal(SIGPIPE, SIG_IGN)`) so that the write fails with `EPIPE` instead.
/// Sockets are written with `MSG_NOSIGNAL` and need nothing.

#ifndef MINISWE_ACP_CONNECTION_H_
#define MINISWE_ACP_CONNECTION_H_

#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <string>

#include "base/files/file_descriptor_watcher_posix.h"
#include "base/functional/callback.h"
#include "base/memory/weak_ptr.h"
#include "base/sequence_checker.h"
#include "base/types/expected.h"
#include "base/values.h"
#include "miniswe/acp/json_line.h"

namespace miniswe::acp {

/// A JSON-RPC error object.
struct Error {
  int code;                        ///<
  std::string message;             ///<
  std::optional<base::Value> data; ///<
};

/// The answer to a request: the `result`, or the `error`.
using Reply = base::OnceCallback<void(base::expected<base::Value, Error>)>;

/// Speaks ACP's JSON-RPC to one peer (the client). Sequence-bound; asynchronous: reads
/// with `FileDescriptorWatcher`, writes through a buffer and never blocks. May be destroyed
/// at any time, also from inside a handler; callbacks that it has not run yet are dropped
/// then. The file descriptors stay the caller's: close them only after destroying the Connection.
class Connection {
 public:
  /// What the agent does with what arrives. A null handler ignores the input.
  struct Handlers {
    /// `initialize`: the agent's `info` and `capabilities`; the Connection adds
    /// `protocolVersion` 2. Runs only for a supported protocol version.
    base::RepeatingCallback<base::DictValue(const base::DictValue& params)> initialize;
    /// A client request after `initialize`; |params| is an empty dict if absent. The
    /// handler must run |reply| exactly once (replying `-32601` for an unknown |method| is
    /// its job); |reply| may be run later and in any order, and does nothing once the
    /// Connection is gone or closed.
    base::RepeatingCallback<void(const std::string& method,
                                 base::DictValue params,
                                 Reply reply)>
        request;
    /// A client notification after `initialize`.
    base::RepeatingCallback<void(const std::string& method, base::DictValue params)>
        notification;
    /// `$/cancel_request` from the client; the agent replies (e.g. `-32800`) itself.
    base::RepeatingCallback<void(const base::Value& id)> cancel_request;
    /// Run once, from a posted task, when the connection ended: EOF, a read or write
    /// error, or a line over `kMaxLine`.
    base::OnceClosure closed;
  };

  /// Reads from |in_fd| and writes to |out_fd| (they may be the same descriptor). Both are
  /// made non-blocking by `Start()`.
  Connection(int in_fd, int out_fd, Handlers handlers);
  ~Connection();
  Connection(const Connection&) = delete;
  Connection& operator=(const Connection&) = delete;

  /// Begins reading.
  void Start();

  /// The `id` of the client request whose handler is running; none (null) outside one. Lets
  /// a handler tell what a later `$/cancel_request` refers to.
  const base::Value& request_id() const { return request_id_; }

  /// Sends a notification to the client.
  void Notify(const std::string& method, base::DictValue params);

  /// Sends a request to the client; |reply| gets the result or the error, from the message
  /// loop, exactly once unless the request was cancelled or the Connection destroyed. If
  /// the connection ends first, |reply| gets an error. Returns the request's id.
  int64_t Request(const std::string& method, base::DictValue params, Reply reply);

  /// Sends `$/cancel_request` for |id|; a reply to it is then dropped, |reply| never runs.
  void CancelRequest(int64_t id);

 private:
  void OnReadable();
  void HandleLine(const std::string& line);
  void HandleRequest(const base::Value& id, const std::string& method, base::Value* params);
  void HandleNotification(const std::string& method, base::Value* params);
  void HandleResponse(const base::DictValue& message);
  void SendResult(const base::Value& id, base::expected<base::Value, Error> result);
  void SendError(const base::Value& id, int code, const std::string& message,
                 std::optional<base::Value> data = std::nullopt);
  void Send(const base::Value& message);
  /// Queues |line|, which is encoded and ends with a newline.
  void SendLine(std::string line);
  void Flush();
  void Close();
  void Finish(std::vector<Reply> pending);

  const int in_fd_;
  const int out_fd_;
  const bool out_is_socket_;
  int in_flags_ = -1;   ///< of |in_fd_| before Start(), put back by the destructor
  int out_flags_ = -1;  ///< likewise
  Handlers handlers_;
  LineSplitter splitter_;
  std::string out_;       ///< Bytes not yet written, from |out_offset_| on.
  size_t out_offset_ = 0;
  std::unique_ptr<base::FileDescriptorWatcher::Controller> read_watch_;
  std::unique_ptr<base::FileDescriptorWatcher::Controller> write_watch_;
  bool started_ = false;
  bool initialized_ = false;
  bool closed_ = false;
  int64_t next_id_ = 1;
  base::Value request_id_;  ///< of the request being handled
  std::map<int64_t, Reply> pending_;  ///< Requests to the client awaiting an answer.

  SEQUENCE_CHECKER(sequence_checker_);
  base::WeakPtrFactory<Connection> weak_factory_{this};
};

}  // namespace miniswe::acp

#endif  // MINISWE_ACP_CONNECTION_H_
