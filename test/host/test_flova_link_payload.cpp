#include <assert.h>
#include <FlovaLinkPayload.h>
#include "flova_link_vectors.h"

using namespace flova::link;

int main() {
  for (const auto& fixture : flova_link_vectors) {
    FrameView frame = {};
    assert(decodeFrame(fixture.frame, fixture.frame_size, frame) == FrameResult::Complete);
    assert(frame.messageId == fixture.message_id && frame.messageType == fixture.message_type);
    for (size_t n = 0; n < fixture.frame_size; ++n)
      assert(decodeFrame(fixture.frame, n, frame) != FrameResult::Complete);
  }
  uint8_t bytes[64];
  Writer w(bytes, sizeof(bytes));
  assert(w.number(1) && w.number(2));
  FlovaLinkValue v = {};
  v.kind = FlovaLinkValueKind::Bool;
  v.data.boolean = true;
  assert(w.number(4) && w.text("relay") && w.scalar(v) && w.number(9));
  v.kind = FlovaLinkValueKind::Float32;
  v.data.float32 = 21.5f;
  assert(w.number(4) && w.text("temperature") && w.scalar(v) && w.number(10));
  assert(w.size() == sizeof(flova_link_vector_state) - kHeaderBytes);
  assert(!memcmp(bytes, flova_link_vector_state + kHeaderBytes, w.size()));
  const int64_t integers[] = {INT64_MIN, -65, -64, -1, 0, 1, 63, 64, INT64_MAX};
  for (auto number : integers) {
    Writer encoded(bytes, sizeof(bytes));
    v.kind = FlovaLinkValueKind::Int64;
    v.data.integer = number;
    assert(encoded.scalar(v));
    if (number >= -64 && number <= 63) assert(encoded.size() == 2);
    FrameView sample = {0, 0, bytes, static_cast<uint16_t>(encoded.size())};
    Reader reader(sample);
    FlovaLinkValue decoded = {};
    assert(reader.scalar(decoded) && reader.done() && decoded.data.integer == number);
  }
  uint8_t payload[kMaximumPayloadBytes];
  char label[300];
  memset(label, 'x', sizeof(label));
  v.kind = FlovaLinkValueKind::Text;
  v.data.text = {label, sizeof(label)};
  Writer longText(payload, sizeof(payload));
  assert(longText.scalar(v));
  FlovaLinkValue decoded = {};
  Reader input(payload, longText.size());
  assert(input.scalar(decoded) && input.done());
  assert(decoded.data.text.length == sizeof(label));
  assert(!memcmp(decoded.data.text.bytes, label, sizeof(label)));
  assert(!Reader(payload, longText.size() - 1).scalar(decoded));
  assert(!Writer(payload, longText.size() - 1).scalar(v));
  payload[longText.size() - 1] = 0;
  assert(!Reader(payload, longText.size()).scalar(decoded));
  label[0] = char(0xff);
  assert(!Writer(payload, sizeof(payload)).scalar(v));
  const uint64_t ids[] = {0, 65535, 65536, UINT64_MAX};
  for (auto id : ids) {
    assert(encodeFrameHeader(bytes, sizeof(bytes), 4, id, 0));
    FrameView decoded = {};
    assert(decodeFrame(bytes, headerBytes(id), decoded) == FrameResult::Complete);
    assert(decoded.messageId == id);
  }
  memset(bytes, 0, 12);
  bytes[0] = 4;
  bytes[1] = 0x83;
  FrameView invalid = {};
  assert(decodeFrame(bytes, 12, invalid) == FrameResult::Invalid);
  Writer limit(bytes, 10);
  assert(limit.number(UINT64_MAX) && !limit.number(0));
  FrameView frame = {0, 0, bytes, 10};
  assert(Reader(frame).expect(UINT64_MAX));
  bytes[9] = 2;
  uint64_t n;
  assert(!Reader(frame).number(n));
  bytes[0] = 128; bytes[1] = 0;
  assert(!Reader(frame).number(n));
  bytes[0] = 1; bytes[1] = 255;
  char text[8];
  assert(!Reader(frame).text(text));
  bytes[1] = 0;
  assert(!Reader(frame).text(text));
  bytes[0] = 0; bytes[1] = 2;
  assert(!Reader(frame).scalar(v));
  // Regression: null buffers and empty text must not dereference/UB.
  assert(!Writer(nullptr, 16).number(1));
  assert(!Reader(nullptr, 16).number(n));
  uint8_t emptyTextPayload[2] = {static_cast<uint8_t>(FlovaLinkValueKind::Text), 0};
  FlovaLinkValue emptyDecoded = {};
  assert(Reader(emptyTextPayload, sizeof(emptyTextPayload)).scalar(emptyDecoded));
  assert(emptyDecoded.data.text.length == 0);
  uint8_t emptyLen[1] = {0};
  char out[4] = {'x', 'x', 'x', 'x'};
  assert(Reader(emptyLen, 1).text(out, 4, true) && out[0] == '\0');
}
