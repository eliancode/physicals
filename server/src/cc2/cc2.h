// The Elegoo Centauri Carbon 2: MQTT for control, HTTP for uploads, MJPEG for the camera. LAN only.
// The protocol is written down in tests/golden/cc2/README.md.
#pragma once
#include "device/device.h"

Driver *cc2_driver_new(void); // id "elegoo-cc2"
// Ports for tests against a fake printer on 127.0.0.1; 0 keeps the printer's own.
Driver *cc2_driver_new_for_test(uint16_t mqtt_port, uint16_t http_port, uint16_t camera_port, uint16_t discovery_port);
