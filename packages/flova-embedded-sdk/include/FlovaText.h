#pragma once

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

namespace flova {

// Immutable bytes shared by the stream, callbacks and retry records. Like the
// device registry, handles are owned by the application polling thread.
class Text {
 public:
  Text(const char* value = "") : Text(value, value ? strlen(value) : 0) {}
  Text(const char* value, size_t length) {
    if (!length) return;
    if (!value || length > SIZE_MAX - sizeof(Header) - 1 || memchr(value, 0, length)) {
      header_ = invalidSentinel();
      return;
    }
    header_ = static_cast<Header*>(malloc(sizeof(Header) + length + 1));
    if (!header_) {
      header_ = invalidSentinel();
      return;
    }
    header_->refs = 1;
    header_->length = length;
    char* bytes = reinterpret_cast<char*>(header_ + 1);
    memcpy(bytes, value, length);
    bytes[length] = 0;
  }
  Text(const Text& other) : header_(other.header_) {
    retain(header_);
  }
  Text(Text&& other) noexcept : header_(other.header_) {
    other.header_ = nullptr;
  }
  Text& operator=(const Text& other) {
    retain(other.header_);
    release();
    header_ = other.header_;
    return *this;
  }
  Text& operator=(Text&& other) noexcept {
    if (this != &other) {
      release();
      header_ = other.header_;
      other.header_ = nullptr;
    }
    return *this;
  }
  ~Text() { release(); }
  const char* c_str() const {
    return hasHeapHeader() ? reinterpret_cast<const char*>(header_ + 1) : "";
  }
  size_t size() const { return hasHeapHeader() ? header_->length : 0; }
  bool empty() const { return !hasHeapHeader(); }
  bool valid() const { return header_ != invalidSentinel(); }

 private:
  struct Header { size_t refs, length; };
  Header* header_ = nullptr;
  static Header* invalidSentinel() {
    static Header sentinel = {1, 0};
    return &sentinel;
  }
  bool hasHeapHeader() const { return header_ && header_ != invalidSentinel(); }
  static void retain(Header* header) {
    if (header && header != invalidSentinel()) ++header->refs;
  }
  void release() {
    if (hasHeapHeader() && !--header_->refs) free(header_);
  }
};

}  // namespace flova
