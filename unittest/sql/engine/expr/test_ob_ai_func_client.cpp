/*
 * Copyright (c) 2026 OceanBase.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */
#include <gtest/gtest.h>
#ifndef _WIN32
#include <arpa/inet.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#include <atomic>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#include "sql/engine/expr/ob_expr_ai/ob_ai_func_client.h"
#include "sql/engine/expr/ob_expr_ai/ob_ai_func_utils.h"

using namespace oceanbase::common;

namespace {
// A bounded loopback HTTP peer exercises the actual CURL client without models.
class LocalAiHttpPeer
{
public:
  explicit LocalAiHttpPeer(std::vector<std::string> replies = {}, int status = 200)
      : replies_(std::move(replies)), status_(status) {}
  ~LocalAiHttpPeer()
  {
    stopping_.store(true);
    if (worker_.joinable()) { worker_.join(); }
    if (fd_ >= 0) { close(fd_); }
  }
  bool start()
  {
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t length = sizeof(address);
    if ((fd_ = socket(AF_INET, SOCK_STREAM, 0)) < 0
        || bind(fd_, reinterpret_cast<sockaddr *>(&address), length) != 0
        || listen(fd_, 16) != 0
        || getsockname(fd_, reinterpret_cast<sockaddr *>(&address), &length) != 0) {
      return false;
    }
    url_ = "http://127.0.0.1:" + std::to_string(ntohs(address.sin_port)) + "/";
    worker_ = std::thread([this] { run(); });
    return true;
  }
  ObString url() { return ObString(url_.size(), url_.data()); }
  int count()
  {
    std::lock_guard<std::mutex> guard(lock_);
    return requests_.size();
  }
private:
  void run()
  {
    while (!stopping_.load()) {
      pollfd event{fd_, POLLIN, 0};
      if (poll(&event, 1, 50) <= 0) { continue; }
      int connection = accept(fd_, nullptr, nullptr);
      if (connection < 0) { continue; }
      timeval timeout{2, 0};
      setsockopt(connection, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
      setsockopt(connection, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
      std::string request;
      size_t header_end = std::string::npos;
      size_t body_length = 0;
      char buffer[4096];
      while (request.size() < 1024 * 1024) {
        ssize_t bytes = recv(connection, buffer, sizeof(buffer), 0);
        if (bytes <= 0) { break; }
        request.append(buffer, bytes);
        header_end = request.find("\r\n\r\n");
        if (header_end != std::string::npos) {
          size_t field = request.find("Content-Length:");
          if (field != std::string::npos) {
            sscanf(request.c_str() + field, "Content-Length: %zu", &body_length);
          }
          if (request.size() >= header_end + 4 + body_length) { break; }
        }
      }
      if (header_end != std::string::npos) {
        std::string body = request.substr(header_end + 4, body_length);
        size_t index;
        {
          std::lock_guard<std::mutex> guard(lock_);
          index = requests_.size();
          requests_.push_back(body);
        }
        std::string reply = replies_.empty() ? body : replies_[index % replies_.size()];
        std::string response = "HTTP/1.1 " + std::to_string(status_) + " Test\r\n"
            "Content-Type: application/json\r\nConnection: close\r\nContent-Length: "
            + std::to_string(reply.size()) + "\r\n\r\n" + reply;
        for (size_t sent = 0; sent < response.size();) {
          ssize_t bytes = send(connection, response.data() + sent, response.size() - sent, MSG_NOSIGNAL);
          if (bytes <= 0) { break; }
          sent += bytes;
        }
      }
      close(connection);
    }
  }
  int fd_ = -1;
  std::string url_;
  std::vector<std::string> replies_;
  int status_;
  std::mutex lock_;
  std::vector<std::string> requests_;
  std::atomic<bool> stopping_{false};
  std::thread worker_;
};

int make_client_body(ObIAllocator &allocator, int64_t id, ObJsonObject *&body)
{
  int ret = ObAIFuncJsonUtils::get_json_object(allocator, body);
  ObJsonInt *number = nullptr;
  if (OB_SUCC(ret) && OB_SUCC(ret = ObAIFuncJsonUtils::get_json_int(allocator, id, number))) {
    ret = body->add("id", number);
  }
  return ret;
}
} // namespace

TEST(AiFuncClient, owns_large_post_body_and_can_be_reused)
{
  LocalAiHttpPeer peer;
  ASSERT_TRUE(peer.start());
  ObArenaAllocator allocator(ObModIds::TEST);
  ObArray<ObString> headers;
  ASSERT_EQ(OB_SUCCESS, headers.push_back(ObString("Content-Type: application/json")));
  ObJsonObject *body = nullptr;
  ASSERT_EQ(OB_SUCCESS, make_client_body(allocator, 7, body));
  std::string long_text(128 * 1024, 'x');
  ObString text(long_text.size(), long_text.data());
  ObJsonString *value = nullptr;
  ASSERT_EQ(OB_SUCCESS, ObAIFuncJsonUtils::get_json_string(allocator, text, value));
  ASSERT_EQ(OB_SUCCESS, body->add("text", value));
  ObAIFuncClient client;
  for (int i = 0; i < 2; ++i) {
    ObJsonObject *response = nullptr;
    ASSERT_EQ(OB_SUCCESS, client.send_post(allocator, peer.url(), headers, body, response));
    ASSERT_NE(nullptr, response);
    ASSERT_EQ(text.length(), response->get_value("text")->get_data_length());
  }
  ASSERT_EQ(2, peer.count());
}

TEST(AiFuncClient, rejects_nonobject_response)
{
  LocalAiHttpPeer peer({"[]"});
  ASSERT_TRUE(peer.start());
  ObArenaAllocator allocator(ObModIds::TEST);
  ObArray<ObString> headers;
  ASSERT_EQ(OB_SUCCESS, headers.push_back(ObString("Content-Type: application/json")));
  ObJsonObject *body = nullptr;
  ObJsonObject *response = nullptr;
  ASSERT_EQ(OB_SUCCESS, make_client_body(allocator, 0, body));
  ObAIFuncClient client;
  ASSERT_EQ(OB_INVALID_DATA, client.send_post(allocator, peer.url(), headers, body, response));
  ASSERT_EQ(nullptr, response);
}

TEST(AiFuncClient, batch_preserves_request_order_and_recovers_from_invalid_input)
{
  LocalAiHttpPeer peer;
  ASSERT_TRUE(peer.start());
  ObArenaAllocator allocator(ObModIds::TEST);
  ObArray<ObString> headers;
  ASSERT_EQ(OB_SUCCESS, headers.push_back(ObString("Content-Type: application/json")));
  ObArray<ObJsonObject *> bodies;
  ObArray<ObJsonObject *> responses;
  for (int i = 0; i < 3; ++i) {
    ObJsonObject *body = nullptr;
    ASSERT_EQ(OB_SUCCESS, make_client_body(allocator, i, body));
    ASSERT_EQ(OB_SUCCESS, bodies.push_back(body));
  }
  ObAIFuncClient client;
  ASSERT_EQ(OB_SUCCESS, bodies.push_back(nullptr));
  ASSERT_EQ(OB_INVALID_ARGUMENT, client.send_post_batch(allocator, peer.url(), headers, bodies, responses));
  ASSERT_TRUE(responses.empty());
  bodies.pop_back();
  ASSERT_EQ(OB_SUCCESS, client.send_post_batch(allocator, peer.url(), headers, bodies, responses));
  ASSERT_EQ(3, responses.count());
  for (int i = 0; i < 3; ++i) {
    int64_t id = -1;
    ASSERT_EQ(OB_SUCCESS, responses.at(i)->get_value("id")->to_int(id, true));
    ASSERT_EQ(i, id);
  }
}

TEST(AiFuncClient, batch_failure_does_not_publish_partial_results)
{
  LocalAiHttpPeer peer({"{\"id\":0}", "[]"});
  ASSERT_TRUE(peer.start());
  ObArenaAllocator allocator(ObModIds::TEST);
  ObArray<ObString> headers;
  ASSERT_EQ(OB_SUCCESS, headers.push_back(ObString("Content-Type: application/json")));
  ObArray<ObJsonObject *> bodies;
  ObArray<ObJsonObject *> responses;
  ObJsonObject *body = nullptr;
  ASSERT_EQ(OB_SUCCESS, make_client_body(allocator, 0, body));
  ASSERT_EQ(OB_SUCCESS, bodies.push_back(body));
  ASSERT_EQ(OB_SUCCESS, bodies.push_back(body));
  ObAIFuncClient client;
  ASSERT_EQ(OB_INVALID_DATA, client.send_post_batch(allocator, peer.url(), headers, bodies, responses));
  ASSERT_TRUE(responses.empty());
}

TEST(AiFuncClient, exhausted_batch_retries_return_failure)
{
  LocalAiHttpPeer peer({"{}"}, 503);
  ASSERT_TRUE(peer.start());
  ObArenaAllocator allocator(ObModIds::TEST);
  ObArray<ObString> headers;
  ASSERT_EQ(OB_SUCCESS, headers.push_back(ObString("Content-Type: application/json")));
  ObArray<ObJsonObject *> bodies;
  ObArray<ObJsonObject *> responses;
  ObJsonObject *body = nullptr;
  ASSERT_EQ(OB_SUCCESS, make_client_body(allocator, 0, body));
  ASSERT_EQ(OB_SUCCESS, bodies.push_back(body));
  ObAIFuncClient client;
  ASSERT_EQ(OB_CURL_ERROR, client.send_post_batch(allocator, peer.url(), headers, bodies, responses));
  ASSERT_TRUE(responses.empty());
  ASSERT_EQ(4, peer.count());
}
#endif
