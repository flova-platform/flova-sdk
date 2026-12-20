#pragma once

#include <FlovaLinkCodec.h>
#include <FlovaLinkMessages.h>
#include <math.h>

namespace flova {
namespace link {

inline bool validUtf8(const uint8_t* text, size_t length) {
  for (size_t i = 0; i < length;) {
    const uint8_t first = text[i++];
    if (first <= 0x7f) continue;

    uint32_t codepoint = 0;
    uint8_t continuation = 0;
    if (first >= 0xc2 && first <= 0xdf) {
      codepoint = first & 0x1f;
      continuation = 1;
    } else if (first >= 0xe0 && first <= 0xef) {
      codepoint = first & 0x0f;
      continuation = 2;
    } else if (first >= 0xf0 && first <= 0xf4) {
      codepoint = first & 0x07;
      continuation = 3;
    } else {
      return false;
    }

    if (continuation > length - i) return false;
    for (uint8_t part = 0; part < continuation; ++part) {
      const uint8_t next = text[i++];
      if ((next & 0xc0) != 0x80) return false;
      codepoint = (codepoint << 6) | (next & 0x3f);
    }
    if ((continuation == 2 && codepoint < 0x800) ||
        (continuation == 3 && codepoint < 0x10000) ||
        (codepoint >= 0xd800 && codepoint <= 0xdfff) || codepoint > 0x10ffff)
      return false;
  }
  return true;
}

// Positional records. Unsigned fields, counts and byte lengths use unsigned
// LEB128. Signed integers use ZigZag. IEEE floats use network byte order.
class Writer {
 public:
  Writer(uint8_t* data, size_t capacity) : data_(data), capacity_(data ? capacity : 0) {}
  size_t size() const { return used_; }

  bool number(uint64_t n) {
    do {
      if (used_ == capacity_) return false;
      data_[used_++] = static_cast<uint8_t>((n & 127) | (n >= 128 ? 128 : 0));
      n >>= 7;
    } while (n);
    return true;
  }
  bool bytes(const uint8_t* data, size_t n) {
    if (!number(n) || n > capacity_ - used_) return false;
    if (n) memcpy(data_ + used_, data, n);
    used_ += n;
    return true;
  }
  template <size_t N>
  bool text(const char (&s)[N], size_t limit = 96, bool empty = false) {
    size_t n = 0;
    while (n < N && s[n]) ++n;
    const auto* data = reinterpret_cast<const uint8_t*>(s);
    return n < N && n <= limit && (empty || n) && validUtf8(data, n) && bytes(data, n);
  }
  bool id(const FlovaLinkId& v) { return bytes(v.bytes, v.present ? 16 : 0); }
  bool scalar(const FlovaLinkValue& v) {
    if (!number(static_cast<uint8_t>(v.kind))) return false;
    switch (v.kind) {
      case FlovaLinkValueKind::Bool: return number(v.data.boolean);
      case FlovaLinkValueKind::Int64: {
        const uint64_t bits = static_cast<uint64_t>(v.data.integer);
        return number((bits << 1) ^ (uint64_t(0) - (bits >> 63)));
      }
      case FlovaLinkValueKind::Float32: return isfinite(v.data.float32) && fixed<uint32_t>(v.data.float32);
      case FlovaLinkValueKind::Float64: return isfinite(v.data.float64) && fixed<uint64_t>(v.data.float64);
      case FlovaLinkValueKind::Text: {
        const size_t n = v.data.text.length;
        const auto* p = reinterpret_cast<const uint8_t*>(v.data.text.bytes);
        return n <= capacity_ - used_ && (!n || (p && !memchr(p, 0, n) && validUtf8(p, n))) &&
               bytes(p, n);
      }
    }
    return false;
  }
 private:
  template <typename Bits, typename T> bool fixed(T value) {
    static_assert(sizeof(T) == sizeof(Bits), "unsupported scalar width");
    if (sizeof(T) > capacity_ - used_) return false;
    Bits bits;
    memcpy(&bits, &value, sizeof(bits));
    for (size_t i = sizeof(bits); i; --i) data_[used_++] = static_cast<uint8_t>(bits >> (8 * (i - 1)));
    return true;
  }
  uint8_t* data_;
  size_t capacity_, used_ = 0;
};

class Reader {
 public:
  explicit Reader(const FrameView& frame) : data_(frame.payload), left_(frame.payload ? frame.payloadLength : 0) {}
  Reader(const uint8_t* data, size_t size) : data_(data), left_(data ? size : 0) {}
  size_t remaining() const { return left_; }
  bool done() const { return !left_; }
  template <typename T> bool number(T& out) {
    static_assert(static_cast<T>(-1) > 0, "Reader::number requires unsigned or bool");
    uint64_t n = 0;
    for (unsigned shift = 0; shift <= 63 && left_; shift += 7) {
      const uint8_t b = *data_++;
      --left_;
      if (shift == 63 && b > 1) return false;
      n |= uint64_t(b & 127) << shift;
      if (b < 128) {
        if ((shift && !b) || static_cast<T>(n) != n) return false;
        out = static_cast<T>(n);
        return true;
      }
    }
    return false;
  }
  bool expect(uint64_t expected) {
    uint64_t n;
    return number(n) && n == expected;
  }
  template <size_t N>
  bool text(char (&out)[N], size_t limit = 96, bool empty = false) {
    size_t n;
    if (!number(n) || n >= N || n > limit || n > left_ || (!empty && !n)) return false;
    if (n && (memchr(data_, 0, n) || !validUtf8(data_, n))) return false;
    if (n) memcpy(out, data_, n);
    out[n] = 0;
    data_ += n;
    left_ -= n;
    return true;
  }
  bool id(FlovaLinkId& out, bool optional = false) {
    if (optional && left_ && !*data_) {
      out.present = false;
      return expect(0);
    }
    if (!expect(16) || left_ < 16) return false;
    memcpy(out.bytes, data_, 16);
    out.present = true;
    data_ += 16;
    left_ -= 16;
    return true;
  }
  bool checksum(char (&out)[65]) {
    if (!expect(32) || left_ < 32) return false;
    static const char hex[] = "0123456789abcdef";
    for (size_t i = 0; i < 32; ++i) {
      out[2*i] = hex[data_[i] >> 4];
      out[2*i+1] = hex[data_[i] & 15];
    }
    out[64] = 0;
    data_ += 32;
    left_ -= 32;
    return true;
  }
  bool scalar(FlovaLinkValue& v) {
    uint8_t kind;
    if (!number(kind)) return false;
    v.kind = static_cast<FlovaLinkValueKind>(kind);
    switch (v.kind) {
      case FlovaLinkValueKind::Bool: return number(v.data.boolean);
      case FlovaLinkValueKind::Int64: {
        uint64_t n;
        if (!number(n)) return false;
        const int64_t magnitude = static_cast<int64_t>(n >> 1);
        v.data.integer = (n & 1) ? -1 - magnitude : magnitude;
        return true;
      }
      case FlovaLinkValueKind::Float32: return fixed<uint32_t>(v.data.float32) && isfinite(v.data.float32);
      case FlovaLinkValueKind::Float64: return fixed<uint64_t>(v.data.float64) && isfinite(v.data.float64);
      case FlovaLinkValueKind::Text: {
        size_t n;
        if (!number(n) || n > left_) return false;
        if (n && (memchr(data_, 0, n) || !validUtf8(data_, n))) return false;
        v.data.text = {reinterpret_cast<const char*>(data_), n};
        data_ += n;
        left_ -= n;
        return true;
      }
    }
    return false;
  }
 private:
  template <typename Bits, typename T> bool fixed(T& out) {
    static_assert(sizeof(T) == sizeof(Bits), "unsupported scalar width");
    if (left_ < sizeof(T)) return false;
    Bits bits = 0;
    for (size_t i = 0; i < sizeof(bits); ++i) bits = (bits << 8) | *data_++;
    left_ -= sizeof(bits);
    memcpy(&out, &bits, sizeof(bits));
    return true;
  }
  const uint8_t* data_;
  size_t left_;
};

}  // namespace link
}  // namespace flova
