#pragma once
#include <Arduino.h>
#include <FlovaSdkVersion.h>

inline void flovaPrintStartup() {
#ifndef FLOVA_NO_DEFAULT_BANNER
  // Keep the identity banner independent from diagnostic logging policy so
  // production profiles still identify themselves at boot.
  Serial.println(F("\n███████╗ ██╗      ██████╗  ██╗   ██╗  █████╗\n"
                   "██╔════╝ ██║     ██╔═══██╗ ██║   ██║ ██╔══██╗\n"
                   "█████╗   ██║     ██║   ██║ ██║   ██║ ███████║\n"
                   "██╔══╝   ██║     ██║   ██║ ╚██╗ ██╔╝ ██╔══██║\n"
                   "██║      ███████╗╚██████╔╝  ╚████╔╝  ██║  ██║\n"
                   "╚═╝      ╚══════╝ ╚═════╝    ╚═══╝   ╚═╝  ╚═╝\n"
                   " FlovaSDK " FLOVA_SDK_VERSION " on "
#ifdef FLOVA_BOARD_NAME
                   FLOVA_BOARD_NAME
#else
                   "Arduino"
#endif
#ifdef FLOVA_FIRMWARE_VERSION
                   "\n Firmware: " FLOVA_FIRMWARE_VERSION
#endif
                   ));
#endif
}
