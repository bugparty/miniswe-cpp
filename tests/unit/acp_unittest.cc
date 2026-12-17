// Copyright 2026 MiniSWE++ contributors
// Use of this source code is governed by a BSD-style license.

#include <errno.h>
#include <fcntl.h>
#include <sys/socket.h>
#include <unistd.h>

#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "base/files/file_descriptor_watcher_posix.h"
#include "base/functional/bind.h"
#include "base/json/json_reader.h"
#include "base/values.h"
#include "miniswe/acp/connection.h"
#include "miniswe/acp/json_line.h"
#include "tests/loop_util.h"
#include "tests/test_util.h"

namespace miniswe::acp {
namespace {

using testing::RunUntil;
using testing::Settle;


/// The test's end of a socketpair; the other end belongs to the Connection.
class Peer {
 public:
  Peer() {
    int fds[2];
    ok_ = socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0;
    if (!ok_) return;
    fd_ = fds[0];
    conn_fd_ = fds[1];
    fcntl(fd_, F_SETFL, fcntl(fd_, F_GETFL) | O_NONBLOCK);
    watch_ = base::FileDescriptorWatcher::WatchReadable(
        fd_, base::BindRepeating(&Peer::Drain, base::Unretained(this)));
  }
  ~Peer() {
    watch_.reset();  // before the descriptor closes
    if (fd_ >= 0) close(fd_);
    if (conn_fd_ >= 0) close(conn_fd_);
  }

  bool ok() const { return ok_; }
  int conn_fd() const { return conn_fd_; }

  void Send(const std::string& text) {
    size_t off = 0;
    int stalls = 0;  // a peer that no longer reads must not hang the test
    while (off < text.size()) {
      ssize_t n = write(fd_, text.data() + off, text.size() - off);
      if (n > 0) {
        off += static_cast<size_t>(n);
      } else if (n < 0 && errno == EAGAIN && ++stalls < 500) {
        Settle(base::Milliseconds(1));  // let the Connection read
      } else {
        return;
      }
    }
  }
  void SendJson(const std::string& json) { Send(json + "\n"); }

  /// Closes the peer's end.
  void Close() {
    watch_.reset();
    close(fd_);
    fd_ = -1;
  }
  /// Gives up the Connection's end (it is closed with the Connection's fds by the test).
  void CloseConnectionEnd() {
    close(conn_fd_);
    conn_fd_ = -1;
  }

  /// The next line the Connection wrote, parsed; nullopt on timeout.
  std::optional<base::Value> Next() {
    if (!RunUntil([&] { return HasLine(); })) return std::nullopt;
    const size_t nl = buffer_.find('\n');
    std::string line = buffer_.substr(0, nl);
    buffer_.erase(0, nl + 1);
    return base::JSONReader::Read(line, base::JSON_PARSE_RFC);
  }
  /// Everything received so far, unparsed.
  size_t received() const { return total_; }
  /// Reads until |count| bytes arrived in total.
  bool WaitForBytes(size_t count) {
    return RunUntil([&] { return total_ >= count; });
  }
  std::string TakeAll() {
    std::string all = std::move(buffer_);
    buffer_.clear();
    return all;
  }

 private:
  bool HasLine() {
    Drain();
    return buffer_.find('\n') != std::string::npos;
  }
  void Drain() {
    if (fd_ < 0) return;
    char chunk[65536];
    for (;;) {
      ssize_t n = read(fd_, chunk, sizeof(chunk));
      if (n <= 0) break;
      buffer_.append(chunk, static_cast<size_t>(n));
      total_ += static_cast<size_t>(n);
    }
    testing::Poke();
  }

  bool ok_ = false;
  int fd_ = -1;
  int conn_fd_ = -1;
  std::string buffer_;
  size_t total_ = 0;
  std::unique_ptr<base::FileDescriptorWatcher::Controller> watch_;
};

struct Calls {
  int closed = 0;
  std::vector<std::string> methods;
  std::vector<std::string> notifications;
  std::vector<base::Value> cancels;
  std::vector<Reply> replies;  ///< Held so that a test decides when to answer.
  Connection* connection = nullptr;  ///< if set, the handler records its request_id()
  std::vector<base::Value> request_ids;
};

Connection::Handlers MakeHandlers(Calls* calls) {
  Connection::Handlers handlers;
  handlers.initialize = base::BindRepeating([](const base::DictValue&) {
    base::DictValue result;
    base::DictValue info;
    info.Set("name", "agent");
    info.Set("version", "0");
    result.Set("info", std::move(info));
    result.Set("capabilities", base::DictValue());
    return result;
  });
  handlers.request = base::BindRepeating(
      [](Calls* calls, const std::string& method, base::DictValue, Reply reply) {
        calls->methods.push_back(method);
        if (calls->connection) calls->request_ids.push_back(calls->connection->request_id().Clone());
        calls->replies.push_back(std::move(reply));
        testing::Poke();
      },
      calls);
  handlers.notification = base::BindRepeating(
      [](Calls* calls, const std::string& method, base::DictValue) {
        calls->notifications.push_back(method);
        testing::Poke();
      },
      calls);
  handlers.cancel_request = base::BindRepeating(
      [](Calls* calls, const base::Value& id) {
        calls->cancels.push_back(id.Clone());
        testing::Poke();
      },
      calls);
  handlers.closed = base::BindOnce(
      [](Calls* calls) {
        ++calls->closed;
        testing::Poke();
      },
      calls);
  return handlers;
}

const char kInitialize[] =
    R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":2,)"
    R"("info":{"name":"t","version":"1"}}})";

/// Sends `initialize` and consumes the reply.
bool Handshake(Peer& peer) {
  peer.SendJson(kInitialize);
  std::optional<base::Value> reply = peer.Next();
  return reply && reply->is_dict() && reply->GetDict().FindDict("result");
}

std::optional<int> ErrorCode(const std::optional<base::Value>& message) {
  if (!message || !message->is_dict()) return std::nullopt;
  const base::DictValue* error = message->GetDict().FindDict("error");
  if (!error) return std::nullopt;
  return error->FindInt("code");
}

MINISWE_TEST(AcpLineSplitterJoinsPartsAndStopsOverLimit) {
  LineSplitter splitter;
  splitter.Feed("{\"a\":");
  EXPECT_FALSE(splitter.Next().has_value());
  splitter.Feed("1}\n{}");
  std::optional<std::string> line = splitter.Next();
  ASSERT_TRUE(line.has_value());
  EXPECT_EQ(*line, std::string("{\"a\":1}"));
  EXPECT_FALSE(splitter.Next().has_value());
  EXPECT_FALSE(splitter.overflowed());
  splitter.Feed("\r\n");
  line = splitter.Next();
  ASSERT_TRUE(line.has_value());
  EXPECT_EQ(*line, std::string("{}"));

  LineSplitter big;
  big.Feed(std::string(kMaxLine, 'x'));
  EXPECT_FALSE(big.overflowed());
  big.Feed("x");
  EXPECT_TRUE(big.overflowed());
  EXPECT_FALSE(big.Next().has_value());
}

MINISWE_TEST(AcpToValidUtf8) {
  EXPECT_EQ(ToValidUtf8("a\xff" "b"), std::string("a\xef\xbf\xbd" "b"));
  EXPECT_EQ(ToValidUtf8("\xc3\xa9"), std::string("\xc3\xa9"));
  EXPECT_EQ(ToValidUtf8("\xed\xa0\x80"), std::string("\xef\xbf\xbd\xef\xbf\xbd\xef\xbf\xbd"));
  EXPECT_EQ(ToValidUtf8("\xe2\x82"), std::string("\xef\xbf\xbd\xef\xbf\xbd"));
}

MINISWE_TEST(AcpInitializeNegotiates) {
  Peer peer;
  ASSERT_TRUE(peer.ok());
  Calls calls;
  Connection connection(peer.conn_fd(), peer.conn_fd(), MakeHandlers(&calls));
  connection.Start();

  for (int version : {1, 3}) {
    peer.SendJson(R"({"jsonrpc":"2.0","id":7,"method":"initialize","params":{"protocolVersion":)" +
                  std::to_string(version) + "}}");
    std::optional<base::Value> reply = peer.Next();
    ASSERT_TRUE(reply.has_value());
    EXPECT_EQ(ErrorCode(reply), std::optional<int>(-32022));
    const base::DictValue* error = reply->GetDict().FindDict("error");
    ASSERT_TRUE(error != nullptr);
    const base::DictValue* data = error->FindDict("data");
    ASSERT_TRUE(data != nullptr);
    const base::ListValue* supported = data->FindList("supported");
    ASSERT_TRUE(supported != nullptr);
    ASSERT_TRUE(supported->size() == 1);
    EXPECT_EQ((*supported)[0].GetInt(), 2);
    EXPECT_EQ(data->FindDouble("requested"), std::optional<double>(version));
    EXPECT_EQ(reply->GetDict().FindInt("id"), std::optional<int>(7));
  }

  // `requested` is null when the version is absent or not an integer.
  peer.SendJson(R"({"jsonrpc":"2.0","id":8,"method":"initialize","params":{"protocolVersion":"2"}})");
  std::optional<base::Value> absent = peer.Next();
  ASSERT_TRUE(absent.has_value());
  EXPECT_EQ(ErrorCode(absent), std::optional<int>(-32022));
  EXPECT_TRUE(absent->GetDict().FindDict("error")->FindDict("data")->Find("requested")->is_none());

  // Still uninitialized after the failures.
  peer.SendJson(R"({"jsonrpc":"2.0","id":2,"method":"session/new","params":{}})");
  EXPECT_EQ(ErrorCode(peer.Next()), std::optional<int>(-32600));

  peer.SendJson(kInitialize);
  std::optional<base::Value> reply = peer.Next();
  ASSERT_TRUE(reply.has_value());
  const base::DictValue* result = reply->GetDict().FindDict("result");
  ASSERT_TRUE(result != nullptr);
  EXPECT_EQ(result->FindInt("protocolVersion"), std::optional<int>(2));
  const base::DictValue* info = result->FindDict("info");
  ASSERT_TRUE(info != nullptr);
  EXPECT_EQ(*info->FindString("name"), std::string("agent"));
  EXPECT_EQ(*reply->GetDict().FindString("jsonrpc"), std::string("2.0"));

  // A second initialize.
  peer.SendJson(kInitialize);
  EXPECT_EQ(ErrorCode(peer.Next()), std::optional<int>(-32600));
}

MINISWE_TEST(AcpRulesBeforeAndAround) {
  Peer peer;
  ASSERT_TRUE(peer.ok());
  Calls calls;
  Connection connection(peer.conn_fd(), peer.conn_fd(), MakeHandlers(&calls));
  calls.connection = &connection;
  connection.Start();

  peer.SendJson(R"({"jsonrpc":"2.0","id":1,"method":"session/new","params":{}})");
  EXPECT_EQ(ErrorCode(peer.Next()), std::optional<int>(-32600));
  peer.SendJson("[]");
  std::optional<base::Value> reply = peer.Next();
  EXPECT_EQ(ErrorCode(reply), std::optional<int>(-32600));
  ASSERT_TRUE(reply.has_value());
  EXPECT_TRUE(reply->GetDict().Find("id")->is_none());
  peer.SendJson(R"({"jsonrpc":"2.0","id":null,"method":"x"})");
  reply = peer.Next();
  EXPECT_EQ(ErrorCode(reply), std::optional<int>(-32600));
  peer.SendJson("not json");
  reply = peer.Next();
  EXPECT_EQ(ErrorCode(reply), std::optional<int>(-32700));
  ASSERT_TRUE(reply.has_value());
  EXPECT_TRUE(reply->GetDict().Find("id")->is_none());
  EXPECT_TRUE(calls.methods.empty());

  ASSERT_TRUE(Handshake(peer));

  // A string id is echoed, whether the agent answers with a result or an error.
  peer.SendJson(R"({"jsonrpc":"2.0","id":"x","method":"session/new"})");
  ASSERT_TRUE(RunUntil([&] { return calls.replies.size() == 1; }));
  EXPECT_EQ(calls.methods[0], std::string("session/new"));
  std::move(calls.replies[0]).Run(base::Value(base::DictValue()));
  reply = peer.Next();
  ASSERT_TRUE(reply.has_value());
  EXPECT_EQ(*reply->GetDict().FindString("id"), std::string("x"));
  EXPECT_TRUE(reply->GetDict().FindDict("result") != nullptr);

  peer.SendJson(R"({"jsonrpc":"2.0","id":"y","method":"nope","params":{}})");
  ASSERT_TRUE(RunUntil([&] { return calls.replies.size() == 2; }));
  std::move(calls.replies[1]).Run(base::unexpected(Error{-32601, "Method not found", std::nullopt}));
  reply = peer.Next();
  ASSERT_TRUE(reply.has_value());
  EXPECT_EQ(*reply->GetDict().FindString("id"), std::string("y"));
  EXPECT_EQ(ErrorCode(reply), std::optional<int>(-32601));

  // params that is not an object.
  peer.SendJson(R"({"jsonrpc":"2.0","id":3,"method":"foo","params":[1]})");
  EXPECT_EQ(ErrorCode(peer.Next()), std::optional<int>(-32602));

  // Notifications and cancellations reach the handlers; unknown responses are ignored.
  peer.SendJson(R"({"jsonrpc":"2.0","method":"session/cancel","params":{"sessionId":"s"}})");
  peer.SendJson(R"({"jsonrpc":"2.0","method":"$/cancel_request","params":{"requestId":"y"}})");
  peer.SendJson(R"({"jsonrpc":"2.0","id":99,"result":{}})");
  ASSERT_TRUE(RunUntil([&] { return !calls.cancels.empty(); }));
  EXPECT_EQ(calls.notifications.size(), size_t(1));
  EXPECT_EQ(calls.notifications[0], std::string("session/cancel"));
  EXPECT_EQ(calls.cancels[0].GetString(), std::string("y"));
  EXPECT_EQ(calls.closed, 0);
  // A handler can tell which request it serves; outside one there is none.
  ASSERT_TRUE(calls.request_ids.size() == size_t{2});
  EXPECT_EQ(calls.request_ids[0].GetString(), std::string("x"));
  EXPECT_EQ(calls.request_ids[1].GetString(), std::string("y"));
  EXPECT_TRUE(connection.request_id().is_none());
}

MINISWE_TEST(AcpAgentRequestsAndCancel) {
  Peer peer;
  ASSERT_TRUE(peer.ok());
  Calls calls;
  Connection connection(peer.conn_fd(), peer.conn_fd(), MakeHandlers(&calls));
  connection.Start();
  ASSERT_TRUE(Handshake(peer));

  std::optional<base::expected<base::Value, Error>> first;
  std::optional<base::expected<base::Value, Error>> second;
  base::DictValue params;
  params.Set("sessionId", "s1");
  const int64_t id1 = connection.Request(
      "session/request_permission", params.Clone(),
      base::BindOnce([](std::optional<base::expected<base::Value, Error>>* out,
                        base::expected<base::Value, Error> r) { *out = std::move(r); },
                     &first));
  std::optional<base::Value> message = peer.Next();
  ASSERT_TRUE(message.has_value());
  EXPECT_EQ(*message->GetDict().FindString("method"), std::string("session/request_permission"));
  EXPECT_EQ(*message->GetDict().FindString("jsonrpc"), std::string("2.0"));
  EXPECT_EQ(message->GetDict().FindInt("id"), std::optional<int>(static_cast<int>(id1)));
  EXPECT_EQ(*message->GetDict().FindDict("params")->FindString("sessionId"), std::string("s1"));

  peer.SendJson(R"({"jsonrpc":"2.0","id":)" + std::to_string(id1) +
                R"(,"result":{"outcome":"selected"}})");
  ASSERT_TRUE(RunUntil([&] { return first.has_value(); }));
  ASSERT_TRUE(first->has_value());
  EXPECT_EQ(*first->value().GetDict().FindString("outcome"), std::string("selected"));

  // An error reply.
  std::optional<base::expected<base::Value, Error>> failed;
  const int64_t id_error = connection.Request(
      "fs/read_text_file", base::DictValue(),
      base::BindOnce([](std::optional<base::expected<base::Value, Error>>* out,
                        base::expected<base::Value, Error> r) { *out = std::move(r); },
                     &failed));
  EXPECT_NE(id_error, id1);
  ASSERT_TRUE(peer.Next().has_value());
  peer.SendJson(R"({"jsonrpc":"2.0","id":)" + std::to_string(id_error) +
                R"(,"error":{"code":-32000,"message":"no"}})");
  ASSERT_TRUE(RunUntil([&] { return failed.has_value(); }));
  ASSERT_TRUE(!failed->has_value());
  EXPECT_EQ(failed->error().code, -32000);
  EXPECT_EQ(failed->error().message, std::string("no"));

  // Cancelled: the peer sees $/cancel_request and a later reply is dropped.
  const int64_t id2 = connection.Request(
      "session/request_permission", params.Clone(),
      base::BindOnce([](std::optional<base::expected<base::Value, Error>>* out,
                        base::expected<base::Value, Error> r) { *out = std::move(r); },
                     &second));
  ASSERT_TRUE(peer.Next().has_value());
  connection.CancelRequest(id2);
  message = peer.Next();
  ASSERT_TRUE(message.has_value());
  EXPECT_EQ(*message->GetDict().FindString("method"), std::string("$/cancel_request"));
  EXPECT_FALSE(message->GetDict().Find("id") != nullptr);
  EXPECT_EQ(message->GetDict().FindDict("params")->FindInt("requestId"),
            std::optional<int>(static_cast<int>(id2)));
  peer.SendJson(R"({"jsonrpc":"2.0","id":)" + std::to_string(id2) + R"(,"result":{}})");
  Settle();
  EXPECT_FALSE(second.has_value());
  EXPECT_EQ(calls.closed, 0);
}

MINISWE_TEST(AcpMalformedResponsesFailTheRequest) {
  Peer peer;
  ASSERT_TRUE(peer.ok());
  Calls calls;
  Connection connection(peer.conn_fd(), peer.conn_fd(), MakeHandlers(&calls));
  connection.Start();
  ASSERT_TRUE(Handshake(peer));
  const char* const kBad[] = {R"("error":"x")", R"("error":null)", R"("error":[1])"};
  for (const char* member : kBad) {
    std::optional<base::expected<base::Value, Error>> got;
    const int64_t id = connection.Request(
        "fs/read_text_file", base::DictValue(),
        base::BindOnce([](std::optional<base::expected<base::Value, Error>>* out,
                          base::expected<base::Value, Error> r) { *out = std::move(r); },
                       &got));
    ASSERT_TRUE(peer.Next().has_value());
    peer.SendJson(R"({"jsonrpc":"2.0","id":)" + std::to_string(id) + "," + member + "}");
    ASSERT_TRUE(RunUntil([&] { return got.has_value(); }));
    EXPECT_FALSE(got->has_value());
    EXPECT_EQ(got->error().code, -32603);
  }
  EXPECT_EQ(calls.closed, 0);
}

MINISWE_TEST(AcpNotifyAndLargeOutputKeepOrder) {
  Peer peer;
  ASSERT_TRUE(peer.ok());
  Calls calls;
  Connection connection(peer.conn_fd(), peer.conn_fd(), MakeHandlers(&calls));
  connection.Start();
  ASSERT_TRUE(Handshake(peer));

  // Far more than a socket buffer holds, while the peer does not read.
  const std::string big(4 << 20, 'a');
  base::DictValue first;
  first.Set("text", big);
  connection.Notify("session/update", std::move(first));
  base::DictValue second;
  second.Set("text", "tail");
  connection.Notify("session/update", std::move(second));

  std::optional<base::Value> message = peer.Next();
  ASSERT_TRUE(message.has_value());
  EXPECT_EQ(message->GetDict().FindDict("params")->FindString("text")->size(), big.size());
  message = peer.Next();
  ASSERT_TRUE(message.has_value());
  EXPECT_EQ(*message->GetDict().FindDict("params")->FindString("text"), std::string("tail"));
  EXPECT_EQ(calls.closed, 0);
}

MINISWE_TEST(AcpClosedOnEof) {
  Peer peer;
  ASSERT_TRUE(peer.ok());
  Calls calls;
  Connection connection(peer.conn_fd(), peer.conn_fd(), MakeHandlers(&calls));
  connection.Start();
  ASSERT_TRUE(Handshake(peer));
  std::optional<base::expected<base::Value, Error>> pending;
  connection.Request("fs/read_text_file", base::DictValue(),
                     base::BindOnce([](std::optional<base::expected<base::Value, Error>>* out,
                                       base::expected<base::Value, Error> r) {
                                      *out = std::move(r);
                                    },
                                    &pending));
  peer.Close();
  ASSERT_TRUE(RunUntil([&] { return calls.closed == 1; }));
  // The request that will never be answered fails, and the callback never runs twice.
  ASSERT_TRUE(pending.has_value());
  EXPECT_FALSE(pending->has_value());
  Settle();
  EXPECT_EQ(calls.closed, 1);
  // Using a closed connection is harmless.
  connection.Notify("session/update", base::DictValue());
  Settle();
  EXPECT_EQ(calls.closed, 1);
}

MINISWE_TEST(AcpClosedOnWriteErrorAndNeverSynchronously) {
  Peer peer;
  ASSERT_TRUE(peer.ok());
  Calls calls;
  Connection connection(peer.conn_fd(), peer.conn_fd(), MakeHandlers(&calls));
  connection.Start();
  ASSERT_TRUE(Handshake(peer));
  peer.Close();
  // Writing to a closed socket must neither kill the process nor run `closed` here.
  connection.Notify("session/update", base::DictValue());
  EXPECT_EQ(calls.closed, 0);
  ASSERT_TRUE(RunUntil([&] { return calls.closed == 1; }));
}

MINISWE_TEST(AcpClosedOnOverlongLine) {
  Peer peer;
  ASSERT_TRUE(peer.ok());
  Calls calls;
  Connection connection(peer.conn_fd(), peer.conn_fd(), MakeHandlers(&calls));
  connection.Start();
  ASSERT_TRUE(Handshake(peer));
  // Feed in pieces so that the peer's own non-blocking write can keep up.
  const std::string chunk(1 << 20, 'x');
  size_t sent = 0;
  while (sent <= kMaxLine && calls.closed == 0) {
    peer.Send(chunk);
    sent += chunk.size();
  }
  ASSERT_TRUE(RunUntil([&] { return calls.closed == 1; }));
}

MINISWE_TEST(AcpConnectionMayBeDestroyedInsideAHandler) {
  Peer peer;
  ASSERT_TRUE(peer.ok());
  Calls calls;
  std::unique_ptr<Connection> connection;
  Connection::Handlers handlers = MakeHandlers(&calls);
  handlers.notification = base::BindRepeating(
      [](std::unique_ptr<Connection>* connection, const std::string&, base::DictValue) {
        connection->reset();
        testing::Poke();
      },
      &connection);
  connection = std::make_unique<Connection>(peer.conn_fd(), peer.conn_fd(), std::move(handlers));
  connection->Start();
  ASSERT_TRUE(Handshake(peer));
  peer.Send(R"({"jsonrpc":"2.0","method":"a","params":{}})" "\n"
            R"({"jsonrpc":"2.0","method":"b","params":{}})" "\n");
  ASSERT_TRUE(RunUntil([&] { return connection == nullptr; }));
  Settle();
  EXPECT_EQ(calls.closed, 0);
}

// The descriptors are the process's own stdin and stdout, which other programs share: the
// connection hands them back as it found them.
MINISWE_TEST(AcpConnectionRestoresTheBlockingFlags) {
  Peer peer;
  ASSERT_TRUE(peer.ok());
  const int before = fcntl(peer.conn_fd(), F_GETFL);
  ASSERT_TRUE((before & O_NONBLOCK) == 0);
  {
    Calls calls;
    Connection connection(peer.conn_fd(), peer.conn_fd(), MakeHandlers(&calls));
    connection.Start();
    EXPECT_TRUE((fcntl(peer.conn_fd(), F_GETFL) & O_NONBLOCK) != 0);
  }
  EXPECT_EQ(fcntl(peer.conn_fd(), F_GETFL), before);
}

}  // namespace
}  // namespace miniswe::acp
