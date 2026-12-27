#pragma once

#include <optional>
#include <string>
#include <utility>

namespace core {

enum class ErrorCode {
  Ok = 0,
  InvalidUrl,
  CurlInitFailed,
  NetworkError,
  HttpError,
  UnsupportedContent,
  TooLarge,
  CharsetError,
  JsRuntimeError,
  JsException,
  ReadabilityFailed,
  JsonError,
  Cancelled,
  Internal,
};

struct Error {
  ErrorCode code = ErrorCode::Internal;
  std::string message;
  long httpStatus = 0;
};

inline Error makeError(ErrorCode code,
                       std::string message,
                       long httpStatus = 0) {
  return Error{code, std::move(message), httpStatus};
}

struct Status {
  std::optional<Error> error;

  bool ok() const noexcept { return !error.has_value(); }
  explicit operator bool() const noexcept { return ok(); }
};

template <typename T>
struct Result {
  std::optional<T> value;
  std::optional<Error> error;

  bool ok() const noexcept { return value.has_value(); }
  explicit operator bool() const noexcept { return ok(); }
};

template <typename T>
inline Result<T> Ok(T value) {
  Result<T> result;
  result.value.emplace(std::move(value));
  return result;
}

template <typename T>
inline Result<T> Fail(Error error) {
  Result<T> result;
  result.error.emplace(std::move(error));
  return result;
}

}  // namespace core
