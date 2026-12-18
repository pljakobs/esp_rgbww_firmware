#pragma once

#include <BootHealth/BootHealth.h>

// Firmware-facing composition of the BootHealth library with the platform
// crash/boot-state stores, OTA boot-partition selector and system rebooter.
boothealth::BootHealth& firmwareBootHealth();
