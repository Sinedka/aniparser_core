#pragma once
#include "api.hpp"

// sizeof(AnimeResult) already includes inline fields and small strings.
// Walk the same schema as the JSON bindings so new model fields count too.
namespace cache_memory {
template <class T> struct Heap {
  static std::size_t bytes(const T &) {
    static_assert(std::is_arithmetic_v<T>);
    return 0;
  }
};
template <> struct Heap<std::string> {
  static std::size_t bytes(const std::string &s) {
    const auto p = reinterpret_cast<std::uintptr_t>(s.data());
    const auto start = reinterpret_cast<std::uintptr_t>(&s);
    return p >= start && p < start + sizeof(s) ? 0 : s.capacity() + 1 + 16;
  }
};
template <class T> struct Heap<std::optional<T>> {
  static std::size_t bytes(const std::optional<T> &v) {
    return v ? Heap<T>::bytes(*v) : 0;
  }
};
template <class T> struct Heap<std::vector<T>> {
  static std::size_t bytes(const std::vector<T> &v) {
    auto n = v.capacity() * sizeof(T) + (v.capacity() ? 16 : 0);
    for (const auto &item : v) n += Heap<T>::bytes(item);
    return n;
  }
};
using namespace yani;
#define YANI_FIELD(type, name)                                                 \
  n += Heap<decltype(value.name)>::bytes(value.name);
#define YANI_FIELD_JSON(type, name, key) YANI_FIELD(type, name)
#define YANI_OPTIONAL_FIELD(type, name) YANI_FIELD(type, name)
#define YANI_OPTIONAL_FIELD_JSON(type, name, key) YANI_FIELD(type, name)
#define YANI_MODEL(name, fields)                                               \
  template <> struct Heap<name> {                                              \
    static std::size_t bytes(const name &value) {                              \
      std::size_t n = 0;                                                       \
      fields return n;                                                         \
    }                                                                          \
  };
#include "models.def"
#undef YANI_MODEL
#undef YANI_OPTIONAL_FIELD_JSON
#undef YANI_OPTIONAL_FIELD
#undef YANI_FIELD_JSON
#undef YANI_FIELD
} // namespace cache_memory
