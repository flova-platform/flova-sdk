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
      valid_ = false;
      return;
    }
    header_ = static_cast<Header*>(malloc(sizeof(Header) + length + 1));
    if (!header_) {
      valid_ = false;
      return;
    }
    header_->refs = 1;
    header_->length = length;
    char* bytes = reinterpret_cast<char*>(header_ + 1);
    memcpy(bytes, value, length);
    bytes[length] = 0;
  }
  Text(const Text& other) : header_(other.header_), valid_(other.valid_) {
    if (header_) ++header_->refs;
  }
  Text& operator=(const Text& other) {
    if (other.header_) ++other.header_->refs;
    release();
    header_ = other.header_;
    valid_ = other.valid_;
    return *this;
  }
  ~Text() { release(); }
  const char* c_str() const { return header_ ? reinterpret_cast<const char*>(header_ + 1) : ""; }
  size_t size() const { return header_ ? header_->length : 0; }
  bool empty() const { return !header_; }
  bool valid() const { return valid_; }

 private:
  struct Header { size_t refs, length; };
  Header* header_ = nullptr;
  bool valid_ = true;
  void release() {
    if (header_ && !--header_->refs) free(header_);
  }
};

}  // namespace flova
