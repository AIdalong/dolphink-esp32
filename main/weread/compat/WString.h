#pragma once

// Minimal Arduino-compatible String, backed by std::string.
// The ported code only uses: construction from const char*, assignment,
// c_str(), length(), isEmpty(), concatenation and equality.
//
// NOTE: named WString.h (Arduino's canonical name) — a header named
// String.h hijacks #include <string.h> on case-insensitive filesystems.

#include <string>
#include <utility>

class String {
 public:
  String() = default;
  String(const char* s) : s_(s ? s : "") {}
  explicit String(const std::string& s) : s_(s) {}

  const char* c_str() const { return s_.c_str(); }
  size_t length() const { return s_.size(); }
  bool isEmpty() const { return s_.empty(); }
  void clear() { s_.clear(); }
  char charAt(size_t index) const { return s_[index]; }
  char operator[](size_t index) const { return s_[index]; }

  const std::string& str() const { return s_; }

  String& operator+=(const String& other) {
    s_ += other.s_;
    return *this;
  }
  String& operator+=(const char* other) {
    if (other) s_ += other;
    return *this;
  }
  String& operator=(const char* other) {
    s_ = other ? other : "";
    return *this;
  }

  bool operator==(const String& other) const { return s_ == other.s_; }
  bool operator==(const char* other) const { return s_ == (other ? other : ""); }
  bool operator!=(const String& other) const { return s_ != other.s_; }
  bool operator!=(const char* other) const { return s_ != (other ? other : ""); }

 private:
  std::string s_;
};

inline String operator+(const String& a, const String& b) {
  return String(a.str() + b.str());
}

inline String operator+(const String& a, const char* b) {
  return String(a.str() + (b ? b : ""));
}
