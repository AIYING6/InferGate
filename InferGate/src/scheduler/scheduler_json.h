#pragma once

// Internal JSON field-access and BackendInfo <-> JSON helpers shared by
// scheduler_config.cpp (config file loading) and scheduler_wire.cpp (IPC
// message encoding). Not part of the public scheduler API: callers outside
// src/scheduler/ should use loadSchedulerConfig / decode* instead.
//
// Every helper returns a Result whose Status carries kInvalidArgument with a
// message naming the offending field, so decode errors surface as the same
// status family regardless of which message produced them.

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "infergate/json/value.h"
#include "infergate/scheduler/scheduler_types.h"
#include "nebula/base/result.h"

namespace infergate::scheduler::json_detail {

using infergate::json::Value;
using nebula::base::Result;
using nebula::base::Status;

[[nodiscard]] Status invalid(std::string message);

[[nodiscard]] Result<const Value*> requireField(const Value::Object& object,
                                                 std::string_view name);
[[nodiscard]] Result<std::string> requireString(const Value::Object& object,
                                                 std::string_view name);
[[nodiscard]] Result<std::uint64_t> requireUnsigned(const Value::Object& object,
                                                     std::string_view name,
                                                     std::uint64_t minimum,
                                                     std::uint64_t maximum);
[[nodiscard]] Result<double> optionalDouble(const Value::Object& object,
                                             std::string_view name, double default_value,
                                             double minimum, double maximum);
[[nodiscard]] Result<std::uint64_t> optionalUnsigned(const Value::Object& object,
                                                      std::string_view name,
                                                      std::uint64_t default_value,
                                                      std::uint64_t minimum,
                                                      std::uint64_t maximum);
[[nodiscard]] Result<std::vector<std::string>> optionalStringArray(
    const Value::Object& object, std::string_view name);
[[nodiscard]] Result<bool> optionalBool(const Value::Object& object, std::string_view name,
                                         bool default_value);
[[nodiscard]] Result<Value::Object> parseObjectPayload(std::string_view payload,
                                                       std::string_view name);

[[nodiscard]] Result<BackendInfo> parseBackend(const Value& value);
[[nodiscard]] Value backendToJson(const BackendInfo& backend);

}  // namespace infergate::scheduler::json_detail
