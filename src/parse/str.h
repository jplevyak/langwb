#pragma once
#include <string>
#include <string_view>

namespace langwb::parse {

// An interned, immutable string (Step 16 M5, FC-37). The names and text of
// syntax and CST nodes are interned so that a node owns no `malloc` memory and needs
// no finalizer: finalizers kept every dead node alive for one more
// collection and cost half of the analysis stage's time. Interned strings live for
// the process. Reads convert to `const std::string &`; equality of two
// `Str`s is a pointer comparison.
class Str {
 public:
  Str() : p_(empty_ptr()) {}
  Str(const std::string &s) : p_(intern(s)) {}
  Str(std::string_view s) : p_(intern(s)) {}
  Str(const char *s) : p_(s ? intern(std::string_view(s)) : empty_ptr()) {}

  const std::string &str() const { return *p_; }
  operator const std::string &() const { return *p_; }
  operator std::string_view() const { return *p_; }

  bool empty() const { return p_->empty(); }
  size_t size() const { return p_->size(); }
  size_t length() const { return p_->size(); }
  const char *c_str() const { return p_->c_str(); }
  const char *data() const { return p_->data(); }
  char operator[](size_t i) const { return (*p_)[i]; }
  char front() const { return p_->front(); }
  char back() const { return p_->back(); }
  std::string::const_iterator begin() const { return p_->begin(); }
  std::string::const_iterator end() const { return p_->end(); }
  size_t find(std::string_view t, size_t pos = 0) const { return p_->find(t, pos); }
  size_t find(char c, size_t pos = 0) const { return p_->find(c, pos); }
  size_t rfind(std::string_view t, size_t pos = std::string::npos) const { return p_->rfind(t, pos); }
  size_t rfind(char c, size_t pos = std::string::npos) const { return p_->rfind(c, pos); }
  size_t find_first_of(std::string_view t, size_t pos = 0) const { return p_->find_first_of(t, pos); }
  size_t find_first_not_of(std::string_view t, size_t pos = 0) const {
    return p_->find_first_not_of(t, pos);
  }
  size_t find_last_of(std::string_view t, size_t pos = std::string::npos) const {
    return p_->find_last_of(t, pos);
  }
  std::string substr(size_t pos = 0, size_t n = std::string::npos) const { return p_->substr(pos, n); }
  bool starts_with(std::string_view t) const { return p_->starts_with(t); }
  bool starts_with(char c) const { return p_->starts_with(c); }
  bool ends_with(std::string_view t) const { return p_->ends_with(t); }
  bool ends_with(char c) const { return p_->ends_with(c); }
  int compare(std::string_view t) const { return p_->compare(t); }
  int compare(size_t pos, size_t n, std::string_view t) const { return p_->compare(pos, n, t); }
  Str &operator+=(std::string_view t) {
    p_ = intern(*p_ + std::string(t));
    return *this;
  }
  Str &operator+=(char c) {
    p_ = intern(*p_ + c);
    return *this;
  }

  friend bool operator==(const Str &a, const Str &b) { return a.p_ == b.p_; }
  friend bool operator==(const Str &a, const std::string &b) { return *a.p_ == b; }
  friend bool operator==(const std::string &a, const Str &b) { return a == *b.p_; }
  friend bool operator==(const Str &a, std::string_view b) { return *a.p_ == b; }
  friend bool operator==(const Str &a, const char *b) { return *a.p_ == b; }
  friend bool operator<(const Str &a, const Str &b) { return *a.p_ < *b.p_; }
  friend std::string operator+(const Str &a, const Str &b) { return *a.p_ + *b.p_; }
  friend std::string operator+(const Str &a, const std::string &b) { return *a.p_ + b; }
  friend std::string operator+(const std::string &a, const Str &b) { return a + *b.p_; }
  friend std::string operator+(const Str &a, const char *b) { return *a.p_ + b; }
  friend std::string operator+(const char *a, const Str &b) { return a + *b.p_; }
  friend std::string operator+(const Str &a, char b) { return *a.p_ + b; }
  friend std::string operator+(char a, const Str &b) { return a + *b.p_; }

 private:
  static const std::string *intern(std::string_view s);
  static const std::string *empty_ptr();
  const std::string *p_;
};

}  // namespace langwb::parse
