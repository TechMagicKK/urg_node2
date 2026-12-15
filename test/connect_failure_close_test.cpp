// Copyright 2026 TechMagic K.K.
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#include <arpa/inet.h>
#include <dirent.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <memory>
#include <vector>

#include "gtest/gtest.h"
#include "lifecycle_msgs/msg/state.hpp"
#include "urg_node2/urg_node2.hpp"

using lifecycle_msgs::msg::State;

namespace
{

// 応答を返さない LiDAR の代わり。TCP 接続は成立するが何も送らないため、
// urg_open() は接続確立後の connect_urg_device() で失敗する
class SilentServer
{
public:
  SilentServer()
  {
    fd_ = socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    bind(fd_, reinterpret_cast<sockaddr *>(&addr), sizeof(addr));
    listen(fd_, 8);
    socklen_t len = sizeof(addr);
    getsockname(fd_, reinterpret_cast<sockaddr *>(&addr), &len);
    port_ = ntohs(addr.sin_port);
  }
  ~SilentServer() {close(fd_);}

  int port() const {return port_;}

  // 受付済みの接続を 1 本取り出す（無ければ -1）
  int accept_one(int timeout_ms) const
  {
    pollfd p{fd_, POLLIN, 0};
    if (poll(&p, 1, timeout_ms) <= 0) {
      return -1;
    }
    return accept(fd_, nullptr, nullptr);
  }

private:
  int fd_;
  int port_;
};

// クライアントが接続を閉じたか（届いたデータは読み捨て、EOF/RST まで待つ）
bool peer_closed(int fd, int timeout_ms)
{
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
  char buf[256];
  while (std::chrono::steady_clock::now() < deadline) {
    const auto remain = std::chrono::duration_cast<std::chrono::milliseconds>(
      deadline - std::chrono::steady_clock::now()).count();
    pollfd p{fd, POLLIN, 0};
    if (poll(&p, 1, static_cast<int>(remain)) <= 0) {
      return false;
    }
    const ssize_t n = recv(fd, buf, sizeof(buf), 0);
    if (n == 0 || (n < 0 && errno == ECONNRESET)) {
      return true;
    }
  }
  return false;
}

int count_open_fds()
{
  int count = 0;
  DIR * dir = opendir("/proc/self/fd");
  while (readdir(dir) != nullptr) {
    ++count;
  }
  closedir(dir);
  return count;
}

std::shared_ptr<urg_node2::UrgNode2> make_node(int port)
{
  rclcpp::NodeOptions options;
  options.append_parameter_override("ip_address", "127.0.0.1");
  options.append_parameter_override("ip_port", port);
  return std::make_shared<urg_node2::UrgNode2>(options);
}

class ConnectFailureClose : public ::testing::Test
{
protected:
  static void SetUpTestSuite() {rclcpp::init(0, nullptr);}
  static void TearDownTestSuite() {rclcpp::shutdown();}
};

}  // namespace

// 接続成立後に urg_open() が失敗しても、接続を閉じてから失敗を返すこと
// （閉じないと再試行の度に生きた TCP 接続が 1 本ずつ溜まる）
TEST_F(ConnectFailureClose, failed_open_after_tcp_connect_closes_socket)
{
  SilentServer server;
  auto node = make_node(server.port());

  constexpr int kAttempts = 3;
  std::vector<int> fd_counts;
  for (int i = 0; i < kAttempts; ++i) {
    EXPECT_EQ(node->configure().id(), State::PRIMARY_STATE_UNCONFIGURED);

    const int accepted = server.accept_one(1000);
    ASSERT_GE(accepted, 0) << "attempt " << i << ": node did not connect";
    EXPECT_TRUE(peer_closed(accepted, 2000)) << "attempt " << i << ": socket left open";
    close(accepted);
    fd_counts.push_back(count_open_fds());
  }
  EXPECT_EQ(fd_counts.front(), fd_counts.back()) << "fd count grew across retries";

  node->shutdown();
}

// 接続拒否（ポートが閉じている）でもハングせず失敗し、fd が増えないこと
TEST_F(ConnectFailureClose, connection_refused_fails_without_fd_growth)
{
  int port;
  {
    SilentServer closed_port;
    port = closed_port.port();
  }
  auto node = make_node(port);

  EXPECT_EQ(node->configure().id(), State::PRIMARY_STATE_UNCONFIGURED);
  const int before = count_open_fds();
  for (int i = 0; i < 3; ++i) {
    EXPECT_EQ(node->configure().id(), State::PRIMARY_STATE_UNCONFIGURED);
  }
  EXPECT_EQ(count_open_fds(), before);

  node->shutdown();
}

// 失敗時に閉じた fd 番号が他で再利用された後、切断処理や破棄で二重に閉じないこと
TEST_F(ConnectFailureClose, no_double_close_after_failed_open)
{
  SilentServer server;
  auto node = make_node(server.port());

  EXPECT_EQ(node->configure().id(), State::PRIMARY_STATE_UNCONFIGURED);
  const int accepted = server.accept_one(1000);
  ASSERT_GE(accepted, 0);
  ASSERT_TRUE(peer_closed(accepted, 2000));
  close(accepted);

  // 解放された番号（ノード側とサーバ側の 2 本）を再利用させる
  const int sentinels[] = {open("/dev/null", O_RDONLY), open("/dev/null", O_RDONLY)};
  for (const int fd : sentinels) {
    ASSERT_GE(fd, 0);
  }

  // on_shutdown() 内の disconnect() と破棄を通す
  EXPECT_EQ(node->shutdown().id(), State::PRIMARY_STATE_FINALIZED);
  node.reset();

  for (const int fd : sentinels) {
    EXPECT_NE(fcntl(fd, F_GETFD), -1) << "sentinel fd " << fd << " was closed by the node";
    close(fd);
  }
}
