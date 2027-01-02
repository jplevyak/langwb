#pragma once

#include <cstring>
#include <string>
#include <string_view>

namespace langwb::parse {

// An immutable string for CST and syntax nodes (Step 16 M5, FC-37).
// Short strings (<= kMaxInternLen: all identifiers, keywords, grammar symbols,
// literals, property keys) are interned in unscanned `malloc` memory so
// equality is a single pointer comparison and GC never scans the table.
// Long strings (> kMaxInternLen: e.g. whole-block/file non-terminal CST source
// slices) are allocated in `GC_MALLOC_ATOMIC` (no finalizer, no GC pointer
// scanning, and collected when the parse finishes so long-lived LSP/REPL
// sessions never leak memory).
class Str {
 public:
  static constexpr size_t kMaxInternLen = 64;

  Str() : data_(""), size_(0) {}
  Str(const std::string &s) { assign(s); }
  Str(std::string_view s) { assign(s); }
  Str(const char *s) {
    if (s && *s) {
      assign(std::string_view(s));
    } else {
      data_ = "";
      size_ = 0;
    }
  }

  std::string str() const { return std::string(data_, size_); }
  std::string_view view() const { return std::string_view(data_, size_); }
  operator std::string() const { return std::string(data_, size_); }
  operator std::string_view() const { return std::string_view(data_, size_); }

  bool empty() const { return size_ == 0; }
  size_t size() const { return size_; }
  size_t length() const { return size_; }
  const char *c_str() const { return data_; }
  const char *data() const { return data_; }
  char operator[](size_t i) const { return data_[i]; }
  char front() const { return data_[0]; }
  char back() const { return data_[size_ - 1]; }
  const char *begin() const { return data_; }
  const char *end() const { return data_ + size_; }
  size_t find(std::string_view t, size_t pos = 0) const { return view().find(t, pos); }
  size_t find(char c, size_t pos = 0) const { return view().find(c, pos); }
  size_t rfind(std::string_view t, size_t pos = std::string_view::npos) const {
    return view().rfind(t, pos);
  }
  size_t rfind(char c, size_t pos = std::string_view::npos) const { return view().rfind(c, pos); }
  size_t find_first_of(std::string_view t, size_t pos = 0) const {
    return view().find_first_of(t, pos);
  }
  size_t find_first_not_of(std::string_view t, size_t pos = 0) const {
    return view().find_first_not_of(t, pos);
  }
  size_t find_last_of(std::string_view t, size_t pos = std::string_view::npos) const {
    return view().find_last_of(t, pos);
  }
  std::string substr(size_t pos = 0, size_t n = std::string::npos) const {
    return std::string(view().substr(pos, n));
  }
  bool starts_with(std::string_view t) const { return view().starts_with(t); }
  bool starts_with(char c) const { return view().starts_with(c); }
  bool ends_with(std::string_view t) const { return view().ends_with(t); }
  bool ends_with(char c) const { return view().ends_with(c); }
  int compare(std::string_view t) const { return view().compare(t); }
  int compare(size_t pos, size_t n, std::string_view t) const {
    return view().substr(pos, n).compare(t);
  }
  Str &operator+=(std::string_view t) {
    if (!t.empty()) {
      std::string tmp;
      tmp.reserve(size_ + t.size());
      tmp.append(data_, size_);
      tmp.append(t.data(), t.size());
      assign(tmp);
    }
    return *this;
  }
  Str &operator+=(char c) {
    std::string tmp;
    tmp.reserve(size_ + 1);
    tmp.append(data_, size_);
    tmp.push_back(c);
    assign(tmp);
    return *this;
  }

  friend bool operator==(const Str &a, const Str &b) {
    if (a.data_ == b.data_) return true;
    if (a.size_ != b.size_) return false;
    if (a.size_ <= kMaxInternLen) return false;
    return std::memcmp(a.data_, b.data_, a.size_) == 0;
  }
  friend bool operator==(const Str &a, const std::string &b) { return a.view() == b; }
  friend bool operator==(const std::string &a, const Str &b) { return a == b.view(); }
  friend bool operator==(const Str &a, std::string_view b) { return a.view() == b; }
  friend bool operator==(const Str &a, const char *b) { return b && a.view() == b; }
  friend bool operator<(const Str &a, const Str &b) { return a.view() < b.view(); }
  friend std::string operator+(const Str &a, const Str &b) {
    std::string out;
    out.reserve(a.size_ + b.size_);
    out.append(a.data_, a.size_);
    out.append(b.data_, b.size_);
    return out;
  }
  friend std::string operator+(const Str &a, const std::string &b) {
    std::string out;
    out.reserve(a.size_ + b.size());
    out.append(a.data_, a.size_);
    out.append(b);
    return out;
  }
  friend std::string operator+(const std::string &a, const Str &b) {
    std::string out;
    out.reserve(a.size() + b.size_);
    out.append(a);
    out.append(b.data_, b.size_);
    return out;
  }
  friend std::string operator+(const Str &a, const char *b) {
    std::string out(a.data_, a.size_);
    if (b) out.append(b);
    return out;
  }
  friend std::string operator+(const char *a, const Str &b) {
    std::string out = a ? std::string(a) : std::string();
    out.append(b.data_, b.size_);
    return out;
  }
  friend std::string operator+(const Str &a, char b) {
    std::string out;
    out.reserve(a.size_ + 1);
    out.append(a.data_, a.size_);
    out.push_back(b);
    return out;
  }
  friend std::string operator+(char a, const Str &b) {
    std::string out;
    out.reserve(1 + b.size_);
    out.push_back(a);
    out.append(b.data_, b.size_);
    return out;
  }

 private:
  void assign(std::string_view s) {
    if (s.empty()) {
      data_ = "";
      size_ = 0;
    } else {
      data_ = alloc_data(s);
      size_ = s.size();
    }
  }
  static const char *alloc_data(std::string_view s);
  const char *data_;
  size_t size_;
};

}  // namespace langwb::parse
