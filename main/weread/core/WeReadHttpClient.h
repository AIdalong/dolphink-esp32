#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>

#if defined(FREEINK_NET_WOLFSSL) && !defined(CROSSPOINT_EMULATED)
#include <SecureClient.h>
#else
#include <esp_http_client.h>
#endif

namespace WeReadHttpClient {

using DataCallback = std::function<bool(const uint8_t* data, size_t len)>;
using HeaderCallback = std::function<void(const char* name, const char* value)>;

enum class Result : uint8_t {
  Ok,
  NetworkError,
  Aborted,
  TimedOut,  // 请求级墙钟超时中止（服务端限速滴漏）；区别于 sink 写失败导致的 Aborted
};

struct Header {
  const char* name;
  const char* value;
};

struct RequestOptions {
  const char* method = "GET";
  const uint8_t* body = nullptr;
  size_t bodySize = 0;
  const Header* headers = nullptr;
  size_t headerCount = 0;
  int timeoutMs = 60000;
  uint8_t* readBuffer = nullptr;
  size_t readBufferSize = 0;
};

struct HttpsUrlView {
  const char* host = nullptr;
  size_t hostLength = 0;
  const char* path = nullptr;
};

class Session {
 public:
  Session() = default;
  ~Session();
  Session(const Session&) = delete;
  Session& operator=(const Session&) = delete;

  bool reusable();
  void reset();
  void clearStats();
  uint32_t newConnections() const { return newConnections_; }
  uint32_t reusedRequests() const { return reusedRequests_; }

 private:
  friend Result request(Session& session, const char* url, const RequestOptions& options, const DataCallback& onData,
                        const HeaderCallback& onHeader, int& status);
#if defined(FREEINK_NET_WOLFSSL) && !defined(CROSSPOINT_EMULATED)
  freeink::SecureClient client_;
#else
  esp_http_client_handle_t client_ = nullptr;
#endif
  char host_[128] = {};
  uint32_t newConnections_ = 0;
  uint32_t reusedRequests_ = 0;
  unsigned long connectedAt_ = 0;  // 当前 keep-alive 连接建立时间，用于寿命上限
};

bool parseHttpsUrl(const char* url, HttpsUrlView& view);
bool extractHttpsHost(const char* url, char* host, size_t hostSize);
bool networkReady();
Result request(const char* url, const RequestOptions& options, const DataCallback& onData,
               const HeaderCallback& onHeader, int& status);
Result request(Session& session, const char* url, const RequestOptions& options, const DataCallback& onData,
               const HeaderCallback& onHeader, int& status);

}  // namespace WeReadHttpClient
