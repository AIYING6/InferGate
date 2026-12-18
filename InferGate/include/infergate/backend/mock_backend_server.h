#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "infergate/http/http_parser.h"
#include "infergate/openai/chat_completion.h"
#include "nebula/base/noncopyable.h"
#include "nebula/net/callbacks.h"

namespace nebula::net {
class Buffer;
class EventLoop;
class TcpServer;
}

namespace infergate::backend {

struct MockBackendOptions {
    std::chrono::milliseconds response_delay{0};
    int forced_status_code{200};
    std::string backend_name{"mock-backend"};

    std::chrono::milliseconds first_token_delay{60};
    std::chrono::milliseconds token_interval{30};
    std::size_t stream_event_count{3U};
    std::size_t stream_payload_bytes{0U};
    std::size_t fail_after_events{0U};
};

class MockBackendServer final : private nebula::base::NonCopyable {
  public:
    MockBackendServer(nebula::net::EventLoop* loop, std::uint16_t listen_port,
                      MockBackendOptions options = {});
    ~MockBackendServer();

    void start();

  private:
    struct StreamState {
        infergate::openai::ChatCompletionRequest request;
        std::vector<std::string> events;
        std::size_t next_event{0U};
        std::size_t sent_events{0U};
        bool keep_alive{true};
    };

    struct ConnectionSession {
        infergate::http::HttpRequestParser parser;
        bool busy{false};
        std::shared_ptr<StreamState> stream;
    };

    void onConnection(const nebula::net::TcpConnectionPtr& connection);
    void onMessage(const nebula::net::TcpConnectionPtr& connection,
                   nebula::net::Buffer* buffer);
    void handleRequest(const nebula::net::TcpConnectionPtr& connection,
                       infergate::http::HttpRequest request);
    void startStreaming(const nebula::net::TcpConnectionPtr& connection,
                        const infergate::openai::ChatCompletionRequest& request,
                        bool keep_alive);
    void scheduleNextStreamEvent(
        const std::weak_ptr<nebula::net::TcpConnection>& weak_connection,
        std::string connection_name, const std::shared_ptr<StreamState>& stream,
        std::chrono::milliseconds delay);
    void sendNextStreamEvent(
        const std::weak_ptr<nebula::net::TcpConnection>& weak_connection,
        const std::string& connection_name, const std::shared_ptr<StreamState>& stream);
    void sendResponse(const nebula::net::TcpConnectionPtr& connection, int status_code,
                      std::string body, bool keep_alive);
    void finishDelayed(const std::weak_ptr<nebula::net::TcpConnection>& weak_connection,
                       std::string connection_name, bool keep_alive, int status_code,
                       std::string body);

    nebula::net::EventLoop* loop_;
    std::unique_ptr<nebula::net::TcpServer> server_;
    MockBackendOptions options_;
    std::map<std::string, ConnectionSession, std::less<>> sessions_;
};

}  // namespace infergate::backend
