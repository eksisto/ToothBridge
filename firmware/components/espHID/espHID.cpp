#include <espHID.h>
#include <algorithm>
#include "esp_log.h"
#include "esp_timer.h"

#include "tinyusb.h"
#include "tudconfig.cpp"
#include "IDFHID.h"
#include "IDFHIDKeyboard.h"
#include "IDFHIDMouse.h"
#include "IDFHIDConsumerControl.h"
#include "IDFHIDSystemControl.h"
#include "mscSpike.h"

// Needed to enable CDC if defined
#if ARDUINO_USB_CDC_ON_BOOT
    #include <USBCDC.h>
    USBCDC USBSerial; 
#endif

// RTOS Queue for HID reports
#define MAX_QUEUE_STRING_LEN 256

typedef struct {
  char data[MAX_QUEUE_STRING_LEN];
  uint8_t length;
} QueueStringItem;

QueueHandle_t reportQueue = xQueueCreate(18, sizeof(QueueStringItem)); // Queue to manage HID inputs

// RTOS Task flags
bool mouseJiggleEnabled = false;
bool keyboardStarted = false;

// Task handle for jiggle task (NULL when not running)
TaskHandle_t jiggleTaskHandle = nullptr;
TaskHandle_t keyboardTaskHandle = nullptr;

// HID Instances
IDFHIDKeyboard keyboard0(0); // Boot Keyboard
IDFHIDMouse mouse(1); // Boot Mouse
IDFHIDConsumerControl control(2); // Consumer Control

void hidSetup()
{
#if CONFIG_TOOTHPASTE_MSC_SPIKE
  // Format/populate the read-only volume before USB enumeration so the host
  // never sees a half-initialized filesystem.
  mscSpikeInit();
#endif
  tudsetup();
#if CONFIG_TOOTHPASTE_MSC_SPIKE
  // Right after enumeration and before bleSetup(): the queue is tiny, so this
  // does not compete with the hwUI/BLE heap budget. Card events and formats are
  // serviced later from app_main's loop, on the existing 16 KiB stack.
  if (!mscSpikeStorageInit()) {
    ESP_LOGI("espHID", "storage polling not started; hot-plug unavailable");
  }
#endif
  // begin() creates the shared FreeRTOS semaphore used by all HID interfaces.
  // mouse and control share the same semaphore and don't need their own begin() calls,
  // but if they are ever moved to independent semaphores, call begin() on each here.
  keyboard0.begin();
  startKeyboardTask();
}

// Send a string with a delay between each character (crude implementation of alternative polling rates since ESPHID doesn't expose this)
size_t sendStringSlow(const char *str, int delayms) {
  size_t sentCount = 0;

  for (size_t i = 0; str[i] != '\0'; i++) {
    char ch = str[i];

    // The firmware layout maps one ASCII byte to one HID usage. A byte >= 0x80
    // lands outside that table and used to type an unrelated key (0xE4 became
    // 0x5C, UTF-8 continuation bytes became modifier bits). Clients filter
    // non-ASCII already; this is the last gate so no client can type garbage.
    if ((uint8_t)ch >= 0x80) continue;

    keyboard0.print(ch);  // Send single character
    //keyboard1.print(ch);  // Send single character

    vTaskDelay(pdMS_TO_TICKS(delayms)); // Delay between characters
    sentCount++;
    keyboard0.releaseAll(); // Release all keys to avoid sticky keys
  }

  return sentCount;
}

// Queue a string to be sent via HID. The queue is bounded (18 entries), so a
// burst larger than the keyboard task can drain has to be reported: silently
// dropping reports is how a >~1800-character paste used to lose whole blocks
// of text without leaving a trace on either side. A second, short blocking
// attempt absorbs scheduling jitter; after that the report is dropped and
// counted per second, and the keyboard releases everything it may still hold
// so the host cannot stay stuck on a modifier.
static void enqueueString(const char* str, size_t len)
{
  QueueStringItem item;
  if (len > sizeof(item.data) - 1) {
    len = sizeof(item.data) - 1;
  }
  memcpy(item.data, str, len);
  item.data[len] = '\0';
  item.length = (uint8_t)len;

  if (xQueueSend(reportQueue, &item, 0) == pdTRUE) return;
  if (xQueueSend(reportQueue, &item, pdMS_TO_TICKS(5)) == pdTRUE) return;

  static uint32_t dropped = 0;
  static uint32_t logSecond = 0;
  dropped++;
  const uint32_t nowSecond = (uint32_t)(esp_timer_get_time() / 1000000);
  if (nowSecond != logSecond) {
    ESP_LOGW(TAG, "HID queue full: dropped %lu report(s)", (unsigned long)dropped);
    logSecond = nowSecond;
    dropped = 0;
  }
  keyboard0.releaseAll();
}

// Queue a string to be sent via HID
void sendString(const char *str, bool slowMode)
{
  (void)slowMode;
  enqueueString(str, strlen(str));
}

// Queue a string with specified length
void sendString(const char *str, uint8_t stringLen, bool slowMode)
{
  (void)slowMode;
  enqueueString(str, stringLen);
}

// Print a toothpaste_KeyboardPacket's message
void sendString(toothpaste_KeyboardPacket& packet, bool slowMode)
{
  sendString(packet.message, packet.length, slowMode);
}

void stringTest(){
  sendTestString();
}

// Press all the keys in the array together and release them after 50ms (max 6)
// void sendKeycode(uint8_t* keys, bool slowMode) {
//     for(int i=0; i<6; i++){
//       keyboard0.press(keys[i]);
//       // vTaskDelay(pdMS_TO_TICKS(5));
//       //keyboard1.press(keys[i]);
//     }
//     // vTaskDelay(pdMS_TO_TICKS(5));
//     keyboard0.releaseAll();
//     //keyboard1.releaseAll();
// }

void sendKeycode(uint8_t* encodedKeys, bool slowMode, bool autoRelease) {
  // autoRelease parameter is currently unused; releaseAll() always fires.
  keyboard0.sendKeycode(encodedKeys, 6);
  if (slowMode) {
    vTaskDelay(pdMS_TO_TICKS(SLOWMODE_DELAY_MS));
  }
  keyboard0.releaseAll();
}

namespace {
constexpr int32_t kMouseMaxStepPx = 127;
constexpr int32_t kMouseMaxFrameSteps = 16; // 2032 px per frame
constexpr int32_t kMouseMaxPacketSteps = 20; // shared by all frames in one MousePacket

// Move by up to the remaining report budget. Returns false when a report could
// not be queued (host suspended or not mounted); the caller must stop rather
// than wait out one 100 ms timeout per remaining step.
bool moveMouseDelta(int32_t x, int32_t y, int32_t wheel, int32_t &stepsLeft) {
  constexpr int32_t kMaxDelta = kMouseMaxStepPx * kMouseMaxFrameSteps;
  x = std::clamp<int32_t>(x, -kMaxDelta, kMaxDelta);
  y = std::clamp<int32_t>(y, -kMaxDelta, kMaxDelta);
  int32_t wheelLeft = std::clamp<int32_t>(wheel, -127, 127);
  do {
    if (stepsLeft <= 0) return true; // Budget exhausted: drop the remainder.
    int8_t stepX = (int8_t)std::clamp<int32_t>(x, -kMouseMaxStepPx, kMouseMaxStepPx);
    int8_t stepY = (int8_t)std::clamp<int32_t>(y, -kMouseMaxStepPx, kMouseMaxStepPx);
    --stepsLeft;
    const bool sent = mouse.move(stepX, stepY, (int8_t)wheelLeft, 0);
    x -= stepX;
    y -= stepY;
    wheelLeft = 0; // Wheel goes out once, with the first report
    if (!sent) return false;
  } while (x != 0 || y != 0);
  return true;
}
} // namespace

// Move the mouse by dx and dy, with optional left/middle/right click states
void moveMouse(int32_t x, int32_t y, int32_t LClick, int32_t RClick, int32_t MClick, int32_t wheel){
  
  //Click before moving if the click is in the same report
  if(!(mouse.isPressed(MOUSE_LEFT)) && LClick == 1){
    mouse.press(MOUSE_LEFT);
    
  }
  if(!(mouse.isPressed(MOUSE_RIGHT)) && RClick == 1){
    mouse.press(MOUSE_RIGHT);
  }
  if(!(mouse.isPressed(MOUSE_MIDDLE)) && MClick == 1){
    mouse.press(MOUSE_MIDDLE);
  }
  
  // vTaskDelay(pdMS_TO_TICKS(5));
  //smoothMoveMouse(x, y, 20, 5); // Move the mouse by dx and dy over 20 steps and SLOWMODE_DELAY_MS ms between each step
  // A relative HID report carries int8 deltas: split larger moves into several
  // reports instead of letting the cast wrap (200 would become -56).
  int32_t stepsLeft = kMouseMaxFrameSteps;
  (void)moveMouseDelta(x, y, wheel, stepsLeft);
  // vTaskDelay(pdMS_TO_TICKS(5));

  // Release after moving the mouse
  if (mouse.isPressed(MOUSE_LEFT) && LClick == 2) {
      mouse.release(MOUSE_LEFT);
  }
  
  if (mouse.isPressed(MOUSE_RIGHT) && RClick == 2) {
      mouse.release(MOUSE_RIGHT);
  }

  if (mouse.isPressed(MOUSE_MIDDLE) && MClick == 2) {
      mouse.release(MOUSE_MIDDLE);
  }
}

// Press a consumer control key
void consumerControlPress(uint16_t key){
  control.press(key);
  vTaskDelay(pdMS_TO_TICKS(10));
  control.release();

}

// Press a consumer control key
void consumerControlPress(toothpaste_ConsumerControlPacket& controlPacket){
  // code_count is what nanopb decoded into code[10]; length is a separate
  // peer-controlled field and used to walk past the array. Bound the loop by
  // the array capacity as the second line of defence; ble_taskexec.cpp rejects
  // length != code_count before this is called.
  constexpr size_t kCodeCapacity =
      sizeof(controlPacket.code) / sizeof(controlPacket.code[0]);
  const size_t numCodes = controlPacket.code_count < kCodeCapacity
                              ? controlPacket.code_count
                              : kCodeCapacity;
  for (size_t i = 0; i < numCodes; i++) {
    consumerControlPress(static_cast<uint16_t>(controlPacket.code[i]));
  }
  vTaskDelay(pdMS_TO_TICKS(10));
  control.release();

}

// Unpack a toothpacket_MousePacket and move the mouse accordingly
void moveMouse(toothpaste_MousePacket& mousePacket) {
    // Bound the loop by frames_count (what nanopb actually decoded) and by the
    // array itself. num_frames is a uint32 the peer controls: as the loop bound
    // it read past frames[20], and at >= 256 an 8-bit counter wraps and stays
    // in range forever. ble_taskexec.cpp rejects mismatched counts before we
    // get here; this is the second line of defence so a future caller cannot
    // reintroduce the bug. Capacity comes from the declared array, not a copy
    // of the .options value.
    constexpr size_t kFrameCapacity =
        sizeof(mousePacket.frames) / sizeof(mousePacket.frames[0]);
    const size_t numFrames = mousePacket.frames_count < kFrameCapacity
                                 ? mousePacket.frames_count
                                 : kFrameCapacity;
    // The per-frame split below can turn a frame into up to 16 reports. Share
    // one budget across the whole packet (20 = the frame count limit) so a
    // peer cannot multiply 20 frames into 320 reports, and stop early when the
    // host stops accepting them.
    int32_t stepsLeft = kMouseMaxPacketSteps;
    for(size_t i = 0; i < numFrames && stepsLeft > 0; i++){
        int32_t x = mousePacket.frames[i].x;
        int32_t y = mousePacket.frames[i].y;
        if (!moveMouseDelta(x, y, 0, stepsLeft)) {
            return; // Host suspended or not mounted; skip the rest of the packet.
        }
    }

    // Left/middle/right click states come after the frames
    int32_t LClick = mousePacket.l_click;
    int32_t RClick = mousePacket.r_click;
    int32_t MClick = mousePacket.m_click;

    // Handle Click
    moveMouse(0, 0, LClick, RClick, MClick, mousePacket.wheel);
}

// Release every key and mouse button HID is holding. Called on BLE disconnect
// so the target does not keep a modifier or a drag pressed after the link is
// gone; the app also sends explicit releases when its capture surface loses
// focus (both paths are idempotent).
void espHIDReleaseAll(){
  keyboard0.releaseAll();
  mouse.release(MOUSE_LEFT);
  mouse.release(MOUSE_RIGHT);
  mouse.release(MOUSE_MIDDLE);
}


// Simple mouse jiggle function to prevent screen sleep
void jiggleMouse(){

  // Use CPU timer ticks for efficient pseudo-random values (no malloc/heavy RNG overhead)
  uint64_t ticks = esp_timer_get_time();
  
  // Generate random offsets from timer ticks: range -3 to 3
  int32_t x = (int32_t)((ticks % 7) - 3);
  int32_t y = (int32_t)(((ticks >> 16) % 7) - 3);
  
  moveMouse(x, y, 0, 0, 0, 0);
  vTaskDelay(pdMS_TO_TICKS(1000));
  moveMouse(-x, -y, 0, 0, 0, 0);
  vTaskDelay(pdMS_TO_TICKS(1000));
}

// ##################### RTOS Tasks + Helpers #################### //

void keyboardTask(void* params)
{
  QueueStringItem item;
  
  while (keyboardStarted) {
    if(xQueueReceive(reportQueue, &item, portMAX_DELAY) == pdTRUE){
      sendStringSlow(item.data, SLOWMODE_DELAY_MS);
    }
  }
  // Task exits gracefully when flag is set to false
  vTaskDelete(NULL);  // Delete self
}

// Start the persistent keyboard queue task
void startKeyboardTask()
{
  if (keyboardTaskHandle == nullptr) {
    keyboardStarted = true;  // Set flag before creating task
    xTaskCreatePinnedToCore(
      keyboardTask,
      "KeyboardWorker",
      8096,
      nullptr,
      1,
      &keyboardTaskHandle,
      1
    );
  }
}

// Persistent RTOS task for mouse jiggle
void jiggleTask(void* params)
{
  while (mouseJiggleEnabled) {
    jiggleMouse();
  }
  // Task exits gracefully when flag is set to false
  vTaskDelete(NULL);  // Delete self
}

// Start the jiggle task
void startJiggle()
{
  if (jiggleTaskHandle == nullptr) {
    mouseJiggleEnabled = true;  // Set flag before creating task
    xTaskCreatePinnedToCore(
      jiggleTask,
      "JiggleWorker",
      3072,
      nullptr,
      1,
      &jiggleTaskHandle,
      1
    );
  }
}

// Stop the jiggle task (graceful shutdown)
void stopJiggle()
{
  if (jiggleTaskHandle != nullptr) {
    mouseJiggleEnabled = false;  // Signal task to exit
    // Task will delete itself when it sees the flag is false
    jiggleTaskHandle = nullptr;
  }
}

// ##################### Delay Functions #################### //
// Timer callback must match `void (*)(void *)`
void sendStringCallback(void *arg)
{
  const char *str = static_cast<const char *>(arg);
  sendString(str, true);
}

// Delayed send function to wait before sending a string
void sendStringDelay(void *arg, int delayms){
  esp_timer_create_args_t timer_args = {
      .callback = &sendStringCallback,
      .arg = arg,
      .dispatch_method = ESP_TIMER_TASK,
      .name = "delayedFn"
    };
    esp_timer_handle_t oneShotTimer;
    esp_timer_create(&timer_args, &oneShotTimer);
    esp_timer_start_once(oneShotTimer, delayms*1000); // Delay uses ms
}
