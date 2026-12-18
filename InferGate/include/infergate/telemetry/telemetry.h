#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>

#include "nebula/base/status.h"

namespace infergate::telemetry {

struct TraceContext {
    std::string trace_id;
    std::string span_id;
    std::string trace_flags{"01"};

    [[nodiscard]] std::string traceparent() const;
    static std::optional<TraceContext> parseTraceparent(std::string_view value);
    static TraceContext generate();
};

struct TelemetryEvent {
    std::int64_t timestamp_unix_ms{0};
    std::string request_id;
    TraceContext trace;
    std::string state;
    std::uint64_t latency_ms{0};
    std::optional<std::uint64_t> ttft_ms;
    std::size_t output_events{0};
    std::string backend_id;
    bool degraded{false};
    std::string model;
    std::size_t input_tokens{0};
    std::size_t output_tokens{0};
    std::string extra;

    [[nodiscard]] std::string toJson() const;
};

struct BrokerRecord {
    std::string topic;
    std::string key;
    std::string value;
};

class BrokerRecordEncoder final {
  public:
    static BrokerRecord encode(std::string topic, const TelemetryEvent& event);
};

class TelemetrySink {
  public:
    virtual ~TelemetrySink() = default;
    virtual nebula::base::Status write(const TelemetryEvent& event) = 0;
};

class JsonlFileSink final : public TelemetrySink {
  public:
    explicit JsonlFileSink(std::string path);
    nebula::base::Status write(const TelemetryEvent& event) override;

  private:
    std::string path_;
    std::mutex mutex_;
};

class AsyncTelemetryPipeline final {
  public:
    AsyncTelemetryPipeline(std::shared_ptr<TelemetrySink> sink, std::size_t max_queue);
    ~AsyncTelemetryPipeline();

    bool emit(TelemetryEvent event);
    void flush();
    void stop();
    [[nodiscard]] std::uint64_t written() const noexcept { return written_.load(); }
    [[nodiscard]] std::uint64_t dropped() const noexcept { return dropped_.load(); }
    [[nodiscard]] std::uint64_t errors() const noexcept { return errors_.load(); }

  private:
    void run();

    std::shared_ptr<TelemetrySink> sink_;
    std::size_t max_queue_;
    std::mutex mutex_;
    std::condition_variable cv_;
    std::condition_variable drained_cv_;
    std::deque<TelemetryEvent> queue_;
    bool stopping_{false};
    bool worker_busy_{false};
    std::thread worker_;
    std::atomic_uint64_t written_{0};
    std::atomic_uint64_t dropped_{0};
    std::atomic_uint64_t errors_{0};
};

std::int64_t unixTimeMilliseconds();
std::string makeOtelGenAiAttributesJson(const TelemetryEvent& event);
std::string makeOtlpHttpTraceExportJson(const TelemetryEvent& event,
                                        std::string_view service_name = "infergate");

}  // namespace infergate::telemetry
