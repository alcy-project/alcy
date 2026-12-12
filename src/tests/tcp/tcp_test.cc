// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "tcp/tcp.h"

#include <span>
#include <string_view>
#include <utility>

#include "config/build_config.h"
#include "doctest/doctest.h"
#include "fpag/base/numeric.h"
#include "tcp/connection.h"
#include "tcp/detail.h"
#include "tcp/endpoint.h"
#include "tcp/error.h"
#include "tcp/init.h"
#include "tcp/listener.h"

namespace tcp {

TEST_CASE("Only loopback hosts are accepted for an unauthenticated listener") {
  CHECK(is_loopback(""));
  CHECK(is_loopback("localhost"));
  CHECK(is_loopback("127.0.0.1"));
  CHECK(is_loopback("::1"));
  CHECK(!is_loopback("0.0.0.0"));
  CHECK(!is_loopback("example.com"));
}

TEST_CASE("A loopback connection carries bytes in both directions") {
  Init init;
  CHECK(init.ok());
  if (!init.ok()) {
    return;
  }

  u16 port = 0;
  auto listener = Listener::listen(Endpoint{"127.0.0.1", 0}, &port);
  if (!listener.is_ok() || port == 0) {
    return;
  }

  auto client = Connection::connect(Endpoint{"127.0.0.1", port});
  CHECK(client.is_ok());
  if (!client.is_ok()) {
    return;
  }
  auto accepted = listener.value().accept();
  CHECK(accepted.is_ok());
  if (!accepted.is_ok()) {
    return;
  }
  listener.value() = Listener{};

  CHECK(client.value().write("ping").is_ok());
  char received[4] = {};
  auto count = accepted.value().read(received);
  CHECK(count.is_ok());
  if (!count.is_ok()) {
    return;
  }
  CHECK(count.value() == 4);
  CHECK(std::string_view(received, count.value()) == "ping");

  CHECK(accepted.value().write("pong").is_ok());
  char answer[4] = {};
  count = client.value().read(answer);
  CHECK(count.is_ok());
  if (!count.is_ok()) {
    return;
  }
  CHECK(count.value() == 4);
  CHECK(std::string_view(answer, count.value()) == "pong");

  accepted.value() = Connection{};
  count = client.value().read(received);
  CHECK(count.is_ok());
  if (!count.is_ok()) {
    return;
  }
  CHECK(count.value() == 0);
}

TEST_CASE("every error kind names itself") {
  CHECK(message(Error::InitFailed) == "network initialization failed");
  CHECK(message(Error::ResolveFailed) == "could not resolve the address");
  CHECK(message(Error::SocketFailed) == "could not create a socket");
  CHECK(message(Error::BindFailed) == "could not bind the address");
  CHECK(message(Error::ListenFailed) == "could not listen on the socket");
  CHECK(message(Error::AcceptFailed) == "could not accept a connection");
  CHECK(message(Error::ConnectFailed) == "could not connect to the address");
  CHECK(message(Error::ReadFailed) == "could not read from the connection");
  CHECK(message(Error::WriteFailed) == "could not write to the connection");
  CHECK(message(Error::Disconnected) == "the connection closed");
  // A value outside the enumeration still gets a sentence, not a crash.
  CHECK(message(static_cast<Error>(250)) == "network error");
}

TEST_CASE("a handle that was never opened refuses work") {
  Connection connection;
  CHECK(!connection.valid());
  char buffer[4] = {};
  auto read = connection.read(buffer);
  CHECK(read.is_err());
  if (read.is_err()) {
    CHECK(std::move(read).unwrap_err() == Error::Disconnected);
  }
  auto wrote = connection.write("ping");
  CHECK(wrote.is_err());
  if (wrote.is_err()) {
    CHECK(std::move(wrote).unwrap_err() == Error::Disconnected);
  }

  Listener listener;
  CHECK(!listener.valid());
  auto accepted = listener.accept();
  CHECK(accepted.is_err());
  if (accepted.is_err()) {
    CHECK(std::move(accepted).unwrap_err() == Error::AcceptFailed);
  }

  // Closing an invalid handle is a no-op on both spellings.
  detail::close(INVALID_HANDLE);
  Connection closed;
  CHECK(!closed.valid());
  Listener closed_listener;
  CHECK(!closed_listener.valid());
}

TEST_CASE("an empty read and write move no bytes") {
  Init init;
  if (!init.ok()) {
    return;
  }
  u16 port = 0;
  auto listener = Listener::listen(Endpoint{"127.0.0.1", 0}, &port);
  if (!listener.is_ok() || port == 0) {
    return;
  }
  auto client = Connection::connect(Endpoint{"127.0.0.1", port});
  if (!client.is_ok()) {
    return;
  }
  auto accepted = listener.value().accept();
  if (!accepted.is_ok()) {
    return;
  }

  char buffer[4] = {};
  const auto count = client.value().read(std::span<char>(buffer, 0));
  CHECK(count.is_ok());
  if (count.is_ok()) {
    CHECK(count.value() == 0);
  }
  CHECK(client.value().write("").is_ok());
  CHECK(accepted.value().write("").is_ok());
}

TEST_CASE("connecting where nobody listens is refused") {
  Init init;
  if (!init.ok()) {
    return;
  }
  u16 port = 0;
  auto listener = Listener::listen(Endpoint{"127.0.0.1", 0}, &port);
  if (!listener.is_ok() || port == 0) {
    return;
  }
  listener.value() = Listener{};

  auto client = Connection::connect(Endpoint{"127.0.0.1", port});
  CHECK(client.is_err());
  if (client.is_err()) {
    CHECK(std::move(client).unwrap_err() == Error::ConnectFailed);
  }
}

// Windows lets a second socket bind a listening port when both set
// SO_REUSEADDR, which open_listener always does; the refusal this
// case pins is the POSIX one.
#if !BUILD_FLAG(IS_OS_WIN)
TEST_CASE("binding a port already in use fails") {
  Init init;
  if (!init.ok()) {
    return;
  }
  u16 port = 0;
  auto listener = Listener::listen(Endpoint{"127.0.0.1", 0}, &port);
  if (!listener.is_ok() || port == 0) {
    return;
  }

  auto second = Listener::listen(Endpoint{"127.0.0.1", port});
  CHECK(second.is_err());
  if (second.is_err()) {
    CHECK(std::move(second).unwrap_err() == Error::BindFailed);
  }
}
#endif

// Emscripten's resolver does not refuse this name the way the native
// ones do (its listen even succeeds), so the refusal is pinned only
// where getaddrinfo resolves for real.
#if !BUILD_FLAG(IS_OS_ASMJS)
TEST_CASE("a host that cannot resolve fails before any socket") {
  Init init;
  if (!init.ok()) {
    return;
  }
  auto client = Connection::connect(Endpoint{"no such host.invalid", 9});
  CHECK(client.is_err());
  if (client.is_err()) {
    CHECK(std::move(client).unwrap_err() == Error::ResolveFailed);
  }
  auto listener = Listener::listen(Endpoint{"no such host.invalid", 0});
  CHECK(listener.is_err());
  if (listener.is_err()) {
    CHECK(std::move(listener).unwrap_err() == Error::ResolveFailed);
  }
}
#endif

TEST_CASE("moves transfer the handle and invalidate the source") {
  Init init;
  if (!init.ok()) {
    return;
  }
  u16 port = 0;
  auto listener = Listener::listen(Endpoint{"127.0.0.1", 0}, &port);
  if (!listener.is_ok() || port == 0) {
    return;
  }
  auto client = Connection::connect(Endpoint{"127.0.0.1", port});
  if (!client.is_ok()) {
    return;
  }
  auto accepted = listener.value().accept();
  if (!accepted.is_ok()) {
    return;
  }

  // A moved-from connection is closed for business; the move target
  // carries the conversation.
  Connection moved_client(std::move(client.value()));
  CHECK(!client.value().valid());
  CHECK(moved_client.valid());
  CHECK(moved_client.write("ping").is_ok());
  char received[4] = {};
  const auto count = accepted.value().read(received);
  CHECK(count.is_ok());
  if (!count.is_ok()) {
    return;
  }
  CHECK(std::string_view(received, count.value()) == "ping");

  // Move assignment over an idle handle, and a self-move that keeps
  // the handle it is asked to replace from itself.
  Connection assigned;
  assigned = std::move(accepted.value());
  CHECK(!accepted.value().valid());
  CHECK(assigned.valid());
  Connection& assigned_self = assigned;
  assigned = std::move(assigned_self);
  CHECK(assigned.valid());
  CHECK(assigned.write("pong").is_ok());
  const auto answer = moved_client.read(received);
  CHECK(answer.is_ok());
  if (!answer.is_ok()) {
    return;
  }
  CHECK(std::string_view(received, answer.value()) == "pong");

  Listener moved_listener(std::move(listener.value()));
  CHECK(!listener.value().valid());
  CHECK(moved_listener.valid());
  Listener assigned_listener;
  Listener* moved_from = &moved_listener;
  assigned_listener = std::move(moved_listener);
  CHECK(!moved_from->valid());
  CHECK(assigned_listener.valid());
  Listener& listener_self = assigned_listener;
  assigned_listener = std::move(listener_self);
  CHECK(assigned_listener.valid());

  assigned = Connection{};
  CHECK(!assigned.valid());
}

}  // namespace tcp
