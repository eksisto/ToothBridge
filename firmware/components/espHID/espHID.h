#include <Arduino.h>
#include "toothpacket.pb.h"

// #define CFG_TUD_CDC        
// #define CONFIG_TINYUSB_CDC_ENABLED
#define USB_MANUFACTURER   "ToothBridge"
#define USB_PRODUCT        "ToothBridge Receiver"
#define USB_SERIAL         "" // Empty string for MAC adddress

#define SLOWMODE_DELAY_MS 5

#ifndef HID_H
#define HID_H


void hidSetup();

// Keyboard String Functions
void sendString(const char* str, bool slowMode = true);
void sendString(const char *str, uint8_t stringLen, bool slowMode);
void sendStringDelay(void *arg, int delay);

// Keycode Functions
void sendKeycode(uint8_t* keys, bool slowMode, bool autoRelease);
bool keycodePacketCallback(pb_istream_t *stream, const pb_field_t *field, void **arg);

void stringTest();
void genericInput();
void startKeyboardTask();

//Mouse functions
void moveMouse(int32_t x, int32_t y, int32_t LClick, int32_t RClick, int32_t MClick, int32_t wheel);
void moveMouse(toothpaste_MousePacket&);
// Release everything HID is holding. The host keeps mouse buttons pressed
// until it sees a release report, so a session that ends mid-drag (link loss,
// app crash, remote button never released) leaves the target stuck.
void espHIDReleaseAll();
void smoothMoveMouse(int dx, int dy, int steps, int interval);
void startJiggle();
void stopJiggle();
void jiggleMouse();

//Consumer Control functions
void consumerControlPress(uint16_t key);
void consumerControlPress(toothpaste_ConsumerControlPacket& controlPacket);

#endif
