#pragma once

// Convenience macros for the typed datastream API.
#include <stdio.h>
#include "FlovaDevice.h"
#include "FlovaTimer.h"

namespace flova {

// A complete GPS fix travels as one ordinary text observation.
class Location {
 public:
  explicit Location(Datastream<Text> stream) {
    if (stream.tryBindSample()) stream_ = stream;
  }
  bool valid() const { return stream_.valid(); }

  WriteResult report(double latitude, double longitude) {
    // Test the inclusive bounds before rounding. NaN also fails these comparisons.
    if (!(latitude >= -90 && latitude <= 90 && longitude >= -180 && longitude <= 180))
      return WriteResult::reject("invalid_location");
    if (!stream_.valid()) return WriteResult::failure("registration_full");

    // Integer formatting keeps the decimal point independent of the locale
    // and works on embedded targets without floating-point printf.
    const unsigned long lat = microdegrees(latitude);
    const unsigned long lon = microdegrees(longitude);
    char fix[sizeof("-90.000000,-180.000000")];
    const int size = snprintf(fix, sizeof(fix), "%s%lu.%06lu,%s%lu.%06lu",
                              latitude < 0 && lat ? "-" : "", lat / kScale, lat % kScale,
                              longitude < 0 && lon ? "-" : "", lon / kScale, lon % kScale);
    if (size < 0 || static_cast<size_t>(size) >= sizeof(fix))
      return WriteResult::failure("location_encoding_failed");
    return stream_.report(Text(fix, static_cast<size_t>(size)));
  }

 private:
  static const unsigned long kScale = 1000000UL;
  static unsigned long microdegrees(double value) {
    return static_cast<unsigned long>((value < 0 ? -value : value) * kScale + 0.5);
  }
  Datastream<Text> stream_;
};

}  // namespace flova

#define FLOVA_LOCATION(client, key) (flova::Location((client).stream<flova::Text>(key)))
#define FLOVA_DATASTREAM(client, type, key) ((client).stream<type>(key))
#define FLOVA_WRITE(stream, value) ((stream).write(value))
#define FLOVA_READ(stream) ((stream).value())
#define FLOVA_REPORT(stream, ...) ((stream).report(__VA_ARGS__))
#define FLOVA_ON_WRITE(stream, ...) ((stream).onWrite(__VA_ARGS__))
#define FLOVA_HAS_VALUE(stream) ((stream).hasValue())
#define FLOVA_SETTING(client, type, key, default_value) ((client).setting<type>(key, default_value))
#define FLOVA_LOG_EVENT(client, ...) ((client).logEvent(__VA_ARGS__))
