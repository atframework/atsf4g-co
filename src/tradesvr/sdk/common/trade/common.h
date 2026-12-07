// Copyright 2026 atframework

#pragma once

namespace atframework {
namespace trade_api {

template <class T>
inline static void copy_buffer_into(char* start, size_t offset, T value) {
  memcpy(start + offset, &value, sizeof(value));
}

}  // namespace trade_api
}  // namespace atframework
