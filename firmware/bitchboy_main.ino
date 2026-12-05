#include <Adafruit_TCA8418.h>
#include <Adafruit_TinyUSB.h>
#include <Adafruit_NeoPixel.h>
#include <CD74HC4067.h>
#include <MIDI.h>
#include <pio_usb.h>
#include <EEPROM.h>
#include "tusb.h"
#include "pico/unique_id.h"

// Persistent settings (EEPROM emulation in flash)
#define EEPROM_SIZE        128
#define EEPROM_MAGIC_ADDR   0
#define EEPROM_XYMODE_ADDR  1
#define EEPROM_MAGIC      0xA5

// Calibration block: lives alongside the settings above in the same EEPROM
// sector. Layout: magic, version, then 48 little-endian uint16s
// (12 slider mins, 12 slider maxes, 8 pot mins, 8 pot maxes, 8 pot centre
// detents), then an XOR checksum of the 96 data bytes. Version 1 blocks
// (no pot centres, checksum after 80 bytes) still load. The UF2 bootloader
// never erases this sector, so calibration survives firmware updates.
#define EEPROM_CAL_MAGIC_ADDR  2
#define EEPROM_CAL_VER_ADDR    3
#define EEPROM_CAL_DATA_ADDR   4
#define EEPROM_CAL_MAGIC     0xC5
#define EEPROM_CAL_VERSION   2
#define CAL_NUM_VALUES (NUM_SLIDERS * 2 + NUM_POTS * 3)
#define CAL_V1_NUM_VALUES (NUM_SLIDERS * 2 + NUM_POTS * 2)
#define EEPROM_CAL_CHECKSUM_ADDR (EEPROM_CAL_DATA_ADDR + CAL_NUM_VALUES * 2)

// LED brightness (set on the device, see BRIGHT_SEQ). Stored after the
// calibration block so neither moves.
#define EEPROM_BRIGHT_MAGIC_ADDR 110
#define EEPROM_BRIGHT_ADDR       111
#define EEPROM_BRIGHT_MAGIC     0xB7
#define CAL_CHECKSUM_SEED 0x5A

// USB Host pin for trackpad (D+ line)
#define HOST_PIN_DP 1

// Trackpad robustness settings
#define TRACKPAD_WATCHDOG_TIMEOUT_MS 5000  // Reset USB if no activity for 5s when connected
#define TRACKPAD_REPORT_QUEUE_SIZE 8       // Buffer for report queue between cores
#define ADC_OUTLIER_THRESHOLD 100          // Reject raw reads this far from smoothed (kills USB-correlated power-rail transients)
#define ADC_MAX_REJECTS 3                  // After this many consecutive rejections, accept (real fast motion escape hatch)

// USB serial number, filled in setup() from the RP2350's factory-burned
// unique board ID. Must be file-scope: setSerialDescriptor() keeps the
// pointer, it does not copy the string. Windows MIDI Services keys
// persistent device identity to this, so it must differ per unit.
static char usbSerial[2 * PICO_UNIQUE_BOARD_ID_SIZE_BYTES + 1];

// User variables
int MIDI_OUT_CH = 1;  // MIDI output channel

Adafruit_USBD_MIDI usb_midi;
Adafruit_USBH_Host USBHost;
Adafruit_USBD_HID usb_hid;
MIDI_CREATE_INSTANCE(Adafruit_USBD_MIDI, usb_midi, MIDI);

// Mouse HID descriptor with scroll wheel for trackpad
uint8_t const desc_hid_report[] = {
  0x05, 0x01,        // Usage Page (Generic Desktop)
  0x09, 0x02,        // Usage (Mouse)
  0xA1, 0x01,        // Collection (Application)
  0x09, 0x01,        //   Usage (Pointer)
  0xA1, 0x00,        //   Collection (Physical)
  0x05, 0x09,        //     Usage Page (Button)
  0x19, 0x01,        //     Usage Minimum (1)
  0x29, 0x05,        //     Usage Maximum (5)
  0x15, 0x00,        //     Logical Minimum (0)
  0x25, 0x01,        //     Logical Maximum (1)
  0x95, 0x05,        //     Report Count (5)
  0x75, 0x01,        //     Report Size (1)
  0x81, 0x02,        //     Input (Data,Var,Abs)
  0x95, 0x01,        //     Report Count (1)
  0x75, 0x03,        //     Report Size (3)
  0x81, 0x01,        //     Input (Const)
  0x05, 0x01,        //     Usage Page (Generic Desktop)
  0x09, 0x30,        //     Usage (X)
  0x09, 0x31,        //     Usage (Y)
  0x09, 0x38,        //     Usage (Wheel)
  0x15, 0x81,        //     Logical Minimum (-127)
  0x25, 0x7F,        //     Logical Maximum (127)
  0x75, 0x08,        //     Report Size (8)
  0x95, 0x03,        //     Report Count (3)
  0x81, 0x06,        //     Input (Data,Var,Rel)
  0x05, 0x0C,        //     Usage Page (Consumer)
  0x0A, 0x38, 0x02,  //     Usage (AC Pan)
  0x15, 0x81,        //     Logical Minimum (-127)
  0x25, 0x7F,        //     Logical Maximum (127)
  0x75, 0x08,        //     Report Size (8)
  0x95, 0x01,        //     Report Count (1)
  0x81, 0x06,        //     Input (Data,Var,Rel)
  0xC0,              //   End Collection
  0xC0               // End Collection
};

// Separate keyboard HID for zoom gestures
Adafruit_USBD_HID usb_keyboard;

uint8_t const desc_hid_keyboard[] = {
  0x05, 0x01,        // Usage Page (Generic Desktop)
  0x09, 0x06,        // Usage (Keyboard)
  0xA1, 0x01,        // Collection (Application)
  0x05, 0x07,        //   Usage Page (Key Codes)
  0x19, 0xE0,        //   Usage Minimum (224) - Left Control
  0x29, 0xE7,        //   Usage Maximum (231) - Right GUI
  0x15, 0x00,        //   Logical Minimum (0)
  0x25, 0x01,        //   Logical Maximum (1)
  0x75, 0x01,        //   Report Size (1)
  0x95, 0x08,        //   Report Count (8)
  0x81, 0x02,        //   Input (Data,Var,Abs) - Modifier byte
  0x95, 0x01,        //   Report Count (1)
  0x75, 0x08,        //   Report Size (8)
  0x81, 0x01,        //   Input (Const) - Reserved byte
  0x95, 0x06,        //   Report Count (6)
  0x75, 0x08,        //   Report Size (8)
  0x15, 0x00,        //   Logical Minimum (0)
  0x25, 0x65,        //   Logical Maximum (101)
  0x05, 0x07,        //   Usage Page (Key Codes)
  0x19, 0x00,        //   Usage Minimum (0)
  0x29, 0x65,        //   Usage Maximum (101)
  0x81, 0x00,        //   Input (Data,Array)
  0xC0               // End Collection
};

// HID Keyboard keycodes
#define KEY_MOD_LGUI   0x08  // Left GUI (Cmd on Mac)
#define KEY_MOD_LCTRL  0x01  // Left Control
#define KEY_MOD_LSHIFT 0x02  // Left Shift
#define KEY_M          0x10  // M key

// Define the number of rows and columns for the keypad
#define ROWS 8
#define COLS 8
#define NUMPIXELS ROWS* COLS

Adafruit_TCA8418 tca8418;
#define TCA8418_ADDR TCA8418_DEFAULT_ADDR

// New GPIO mappings from second file
CD74HC4067 mux(22, 21, 19, 20);

#define SLIDERS_PIN A0
#define POTS_PIN A1
#define NUM_SLIDERS 12
#define NUM_POTS 8

const int sliderMap[NUM_SLIDERS] = {12, 11, 10, 9, 8, 7, 6, 5, 1, 2, 3, 4};
const int potMap[NUM_POTS] = {2, 4, 6, 8, 1, 3, 5, 7};
static_assert(EEPROM_BRIGHT_MAGIC_ADDR > EEPROM_CAL_CHECKSUM_ADDR, "brightness overlaps calibration");
static_assert(EEPROM_BRIGHT_ADDR < EEPROM_SIZE, "brightness outside EEPROM");

// Calibration defaults — overridden at boot by per-unit values stored in
// EEPROM (see loadCalibrationFromEeprom / on-device calibration mode)
int sliderMinValues[NUM_SLIDERS] = {384, 393, 348, 348, 423, 375, 352, 389, 391, 355, 341, 421};
int sliderMaxValues[NUM_SLIDERS] = {4004, 3857, 4095, 4084, 3905, 3954, 4095, 3973, 3845, 4095, 4081, 3902};

int potMinValues[NUM_POTS] = {355, 352, 377, 379, 369, 390, 383, 384};
int potMaxValues[NUM_POTS] = {4095, 4095, 4095, 4095, 4095, 4095, 4095, 4095};
// Raw reading at each pot's centre detent; 0 = not calibrated (plain linear).
int potCenterValues[NUM_POTS] = {0, 0, 0, 0, 0, 0, 0, 0};
// Raw counts either side of the detent that still output exactly CC 64,
// absorbing the detent's mechanical play.
#define POT_CENTER_SNAP 40

int previousSliderValues[NUM_SLIDERS] = {-1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1};
int previousPotValues[NUM_POTS] = {-1, -1, -1, -1, -1, -1, -1, -1};

// Last movement direction per channel (-1, 0, +1) for direction-aware hysteresis.
// Reversing direction requires a delta of 2 to commit, killing ADC oscillation jitter.
int lastSliderDirection[NUM_SLIDERS] = {0,0,0,0,0,0,0,0,0,0,0,0};
int lastPotDirection[NUM_POTS] = {0,0,0,0,0,0,0,0};

// Outlier rejection counters per channel. USB-correlated power-rail transients
// produce 300+ LSB unidirectional jumps in raw that fool every other filter
// because all samples in a burst are uniformly shifted. Reject reads that
// differ from smoothed by more than ADC_OUTLIER_THRESHOLD; bounded by
// ADC_MAX_REJECTS so a real fast slider move still passes through.
int sliderRawRejects[NUM_SLIDERS] = {0,0,0,0,0,0,0,0,0,0,0,0};
int potRawRejects[NUM_POTS] = {0,0,0,0,0,0,0,0};

// Smoothed values for noise reduction
float smoothedSliderValues[NUM_SLIDERS] = {0,0,0,0,0,0,0,0,0,0,0,0};
float smoothedPotValues[NUM_POTS] = {0,0,0,0,0,0,0,0};

// Keypad mapping (your keypad's physical layout)
char keys[ROWS][COLS] = {
  { '0', '1', '2', '3', '4', '5', 'U', 'V' },
  { '6', '7', '8', '9', 'A', 'B', 'X', 'Y' },
  { 'C', 'D', 'E', 'F', 'G', 'H', 'a', 'b' },
  { 'I', 'J', 'K', 'L', 'M', 'N', 'd', 'e' },
  { 'O', 'P', 'Q', 'R', 'S', 'T', 'g', 'h' },
  { 'W', 'X', 'Y', 'Z', '1', '2', '3', '4' },  // New Row 6
  { '5', '6', '7', '8', '9', '0', '-', '=' },  // New Row 7
  { 'q', 'w', 'e', 'r', 't', 'y', 'u', 'i' }   // New Row 8
};


// Map your keypad to Launchpad's MIDI note numbers
int padToNote[NUMPIXELS] = {
  64, 65, 66, 67, 96, 97, 98, 99,  // Row 1
  60, 61, 62, 63, 92, 93, 94, 95,  // Row 2
  56, 57, 58, 59, 88, 89, 90, 91,  // Row 3
  52, 53, 54, 55, 84, 85, 86, 87,  // Row 4
  48, 49, 50, 51, 80, 81, 82, 83,  // Row 5
  44, 45, 46, -1, -1, -1, -1, -1,  // Row 6 (only 3 columns, rest are -1)
  40, 41, 42, -1, -1, -1, -1, -1,  // Row 7
  36, 37, 38, -1, -1, -1, -1, -1   // Row 8
};


int padToPixel[NUMPIXELS] = {
  0, 1, 2, 3, 4, 5, 6, 7,
  8, 9, 10, 11, 12, 13, 14, 15,
  16, 17, 18, 19, 20, 21, 22, 23,
  24, 25, 26, 27, 28, 29, 30, 31,
  32, 33, 34, 35, 36, 37, 38, 39,
  40, 41, 42, -1, -1, -1, -1, -1,
  43, 44, 45, -1, -1, -1, -1, -1,
  46, 47, 48, -1, -1, -1, -1, -1
};
int noteToPad[128];           // MIDI notes range from 0 to 127
int velocities[128];          // For flashing LEDs or state tracking
#define FLASHING_VELOCITY 40  // Flashing velocity value

// Variables for batch processing and flashing LEDs
unsigned long lastMessageTime = 0;
const unsigned long batchTimeout = 10;
bool inBatch = false;
bool keysUpdated[NUMPIXELS];
bool keyHeld[NUMPIXELS] = {false};  // Live press state per key, by keyIndex
unsigned int batchMessageCount = 0;
const unsigned int BATCH_MIN_MESSAGE_COUNT = 4;
const int VELOCITY_BUFFER_SIZE = 10;
int velocityBuffer[VELOCITY_BUFFER_SIZE];
int bufferIndex = 0;

#define NEO_PIN 14
Adafruit_NeoPixel keypadPixels(NUMPIXELS, NEO_PIN, NEO_GRB + NEO_KHZ800);  // Renamed from 'pixels' to 'keypadPixels'
unsigned long previousMillis = 0;
const long interval = 500;
bool flashState = false;

// Trackpad state tracking (volatile for cross-core access)
volatile bool trackpadConnected = false;
volatile unsigned long lastTrackpadActivity = 0;
volatile uint8_t trackpadDevAddr = 0;
volatile uint8_t trackpadInstance = 0;

// Lock-free queue for trackpad reports (Core 1 -> Core 0)
struct TrackpadReport {
  uint8_t data[5];  // buttons, x, y, wheel, pan
  bool valid;
};
volatile TrackpadReport reportQueue[TRACKPAD_REPORT_QUEUE_SIZE];
volatile uint8_t queueWriteIdx = 0;
volatile uint8_t queueReadIdx = 0;

// Trackpad EMA smoothing (tune ALPHA: 0.0 = max smooth, 1.0 = no smoothing)
const float TRACKPAD_ALPHA = 0.9;
float smoothX = 0, smoothY = 0;

// Pending keyboard report for pinch (non-blocking)
volatile bool pinchPending = false;
volatile uint8_t pinchState = 0;  // 0=idle, 1=win_press, 2=win_release, 3=mac_press, 4=mac_release
volatile unsigned long pinchStateTime = 0;

// Konami-style cheat code on the 3x3 grid (pixel indices).
// Grid layout as printed on the BitchBoy card (docs/3x3-grid-layout.png):
//   40 41 42       .   Up    A
//   43 44 45       Left  .   Right
//   46 47 48       .   Down  B
// Top-left (40) and bottom-left (46) are unlabelled.
// Sequence: Up Up Down Down Left Right Left Right A B
const int CHEAT_SEQ[] = {41, 41, 47, 47, 43, 45, 43, 45, 42, 48};
const int CHEAT_SEQ_LEN = sizeof(CHEAT_SEQ) / sizeof(CHEAT_SEQ[0]);
const unsigned long CHEAT_TIMEOUT_MS = 2000;
int cheatProgress = 0;
unsigned long cheatLastInputTime = 0;

// LED brightness. On the 3x3 grid: Up Up Up Down Down Down Left Right, and
// keep holding Right. Nothing shows yet: only once a knob is turned does
// every pad light signature orange, and that knob then sets the brightness
// live (knobs send no CC, host LED updates are held back). Let go of Right to
// save. Entering the code by accident changes nothing unless a knob is turned.
// Brightness is applied in showPixels(), not with setBrightness(): every lit
// LED stays at least 1/255 on, so dim palette colours never go dark.
// LED_LEVEL_MAX is the brightness every unit has always shipped with and
// keeps the LEDs inside the USB current budget: never raise it.
const int BRIGHT_SEQ[] = {41, 41, 41, 47, 47, 47, 43, 45};
const int BRIGHT_SEQ_LEN = sizeof(BRIGHT_SEQ) / sizeof(BRIGHT_SEQ[0]);
#define BRIGHT_HOLD_PIXEL  45   // Right: hold it while turning a knob
#define LED_LEVEL_MAX      50   // = the old setBrightness(50)
#define LED_LEVEL_MIN      10   // ~20% of max
#define BRIGHT_PICKUP_CC    4   // a knob must move this far before it takes over
static_assert(LED_LEVEL_MAX <= 50, "LED level above the USB current budget");
static_assert(LED_LEVEL_MIN >= 1 && LED_LEVEL_MIN < LED_LEVEL_MAX, "bad LED level range");
uint8_t ledLevel = LED_LEVEL_MAX;
int brightProgress = 0;
unsigned long brightLastInputTime = 0;
bool brightMode = false;
uint8_t brightLevelAtEntry = LED_LEVEL_MAX;
int brightPotStart[NUM_POTS];   // knob CC when the mode started
int brightActivePot = -1;       // the knob that moved first
unsigned long brightFlashStart = 0;
// Orange preview or saved flash on screen: host LED updates wait.
static bool brightPreviewing() { return (brightMode && brightActivePot >= 0) || brightFlashStart != 0; }
const unsigned long BRIGHT_FLASH_MS = 450;

// XY pad mode (trackpad sends MIDI CCs instead of HID mouse reports)
bool xyPadMode = false;
float xyPadX = 63.5f;
float xyPadY = 63.5f;
int lastXyCC_X = -1;
int lastXyCC_Y = -1;
uint8_t lastXyButtons = 0;
#define XY_CC_X       12
#define XY_CC_Y       13
#define XY_CC_BUTTON  14

// Cheat flash feedback state
unsigned long cheatFlashStart = 0;
const unsigned long CHEAT_FLASH_DURATION_MS = 600;
const int CHEAT_GRID_KEYIDX[9] = {40, 41, 42, 48, 49, 50, 56, 57, 58};

// On-device calibration mode. Entered by holding the entire bottom row of
// pads (keyIndex 32..39) and, while holding, circling the 3x3 grid corners
// clockwise twice: top-left(40) A(42) B(48) bottom-left(46), repeated. The held-row
// interlock makes accidental entry effectively impossible — a stray corner
// tap can never trigger it on its own.
// While active: normal MIDI output is suppressed and the mode runs two pages.
// Page 1 (key test): every pad starts dim red, turns green once pressed and
// shows white while held, so dead switches (stay red), dead LEDs (stay dark)
// and stuck keys (stay white) are all visible. When all 49 pads have been
// pressed it advances on its own; holding A(42) skips ahead if a key is dead.
// Page 2 (analog): the user sweeps every slider/pot through its full travel,
// per-channel LEDs go green once a healthy span has been seen, then B(48)
// moves on and A(42) cancels.
// Page 3 (centre): the user parks every pot in its centre detent; pots that
// are near mid-travel show green and get that reading stored as their CC 64
// point. B(48) saves everything to EEPROM, A(42) cancels.
// Defaults compiled into the firmware are only used when EEPROM holds no
// valid calibration, so one universal .uf2 works on every unit.
const int CAL_SEQ[] = {40, 42, 48, 46, 40, 42, 48, 46};
const int CAL_SEQ_LEN = sizeof(CAL_SEQ) / sizeof(CAL_SEQ[0]);
int calSeqProgress = 0;
unsigned long calSeqLastInputTime = 0;

// Safety interlock: the whole bottom row must be held down throughout the
// corner circle. Indices are keyIndex values (== padToPixel for this row).
const int CAL_GUARD_KEYS[] = {32, 33, 34, 35, 36, 37, 38, 39};
const int CAL_GUARD_LEN = sizeof(CAL_GUARD_KEYS) / sizeof(CAL_GUARD_KEYS[0]);

static bool calGuardHeld() {
  for (int i = 0; i < CAL_GUARD_LEN; i++) {
    if (!keyHeld[CAL_GUARD_KEYS[i]]) return false;
  }
  return true;
}

bool calMode = false;
int calMinSlider[NUM_SLIDERS], calMaxSlider[NUM_SLIDERS];
int calMinPot[NUM_POTS], calMaxPot[NUM_POTS];
int calCenterPot[NUM_POTS];        // live raw reading on the centre page
#define CAL_MIN_SPAN 1000          // raw span required to accept a channel
#define CAL_SAVE_PIXEL 48          // 'B' corner of the 3x3 grid (bottom-right)
#define CAL_CANCEL_PIXEL 42        // 'A' corner of the 3x3 grid (top-right)
const int CAL_POT_PIXEL_BASE = 16; // pots shown on row 3 (pixels 16..23)

enum CalPage { CAL_PAGE_KEYTEST, CAL_PAGE_ANALOG, CAL_PAGE_CENTER };
CalPage calPage = CAL_PAGE_KEYTEST;
bool keyTested[NUMPIXELS];                 // by keyIndex
unsigned long calSkipHoldStart = 0;        // B press time on the key test page
const unsigned long CAL_SKIP_HOLD_MS = 1500;
unsigned long calPageFlashStart = 0;       // full-pad flash on page change
uint32_t calPageFlashColor = 0;
const unsigned long CAL_PAGE_FLASH_MS = 400;

// Calibration exit flash feedback (green = saved, white = cancelled)
unsigned long calFlashStart = 0;
uint32_t calFlashColor = 0;
const unsigned long CAL_FLASH_DURATION_MS = 600;

// Deferred EEPROM save: flash erase stalls IRQs for ~10-20 ms, which can
// starve PIO-USB on Core 1. Flag it here and commit from loop() when quiet,
// but force the commit after SAVE_DEADLINE_MS so an unplug can't silently
// lose the staged write.
bool pendingEepromSave = false;
unsigned long pendingEepromSaveTime = 0;
const unsigned long SAVE_DEADLINE_MS = 1500;

// Flags for Core 0 to print status messages (avoids mutex deadlock)
// See: https://github.com/adafruit/Adafruit_TinyUSB_Arduino/issues/238
volatile bool flagCore1Ready = false;
volatile bool flagTrackpadConnected = false;
volatile bool flagTrackpadDisconnected = false;

// Heartbeat to detect Core 1 freeze (known PIO-USB bug)
// See: https://github.com/sekigon-gonnoc/Pico-PIO-USB/issues/192
volatile unsigned long core1Heartbeat = 0;
volatile bool core1Frozen = false;
#define CORE1_TIMEOUT_MS 2000  // If no heartbeat for 2 seconds, Core 1 is frozen

// USB device connection stability tracking
bool usbWasMounted = false;
unsigned long usbReconnectTime = 0;
#define USB_SETTLE_MS 150  // Wait after reconnect before sending data


void setup() {
  // Set custom USB descriptors before anything else
  TinyUSBDevice.setManufacturerDescriptor("BLOCK SYSTEM");
  TinyUSBDevice.setProductDescriptor("BitchBoy");
  pico_get_unique_board_id_string(usbSerial, sizeof(usbSerial));
  TinyUSBDevice.setSerialDescriptor(usbSerial);
  Serial.begin(115200);  // Initialize Serial for debugging
  Wire.begin();
  Wire.setClock(400000); // TCA8418 max is 400kHz

  // Restore persisted xyPadMode
  EEPROM.begin(EEPROM_SIZE);
  if (EEPROM.read(EEPROM_BRIGHT_MAGIC_ADDR) == EEPROM_BRIGHT_MAGIC) {
    ledLevel = constrain(EEPROM.read(EEPROM_BRIGHT_ADDR), LED_LEVEL_MIN, LED_LEVEL_MAX);
  }
  if (EEPROM.read(EEPROM_MAGIC_ADDR) == EEPROM_MAGIC) {
    xyPadMode = EEPROM.read(EEPROM_XYMODE_ADDR) != 0;
  }

  // Restore per-unit slider/pot calibration (falls back to compiled defaults)
  if (loadCalibrationFromEeprom()) {
    Serial.println("Calibration loaded from EEPROM");
  } else {
    Serial.println("No stored calibration, using compiled defaults");
  }

  // Initialize USB HID for trackpad mouse output
  usb_hid.setReportDescriptor(desc_hid_report, sizeof(desc_hid_report));
  usb_hid.begin();

  // Initialize USB HID keyboard for zoom gestures
  usb_keyboard.setReportDescriptor(desc_hid_keyboard, sizeof(desc_hid_keyboard));
  usb_keyboard.begin();

  MIDI.begin(MIDI_OUT_CH);
  keypadPixels.begin();
  // No setBrightness(): showPixels() scales by ledLevel (see BRIGHT_SEQ)

  if (!tca8418.begin(TCA8418_ADDR)) {
    Serial.println("TCA8418 keypad not found, check wiring & pullups!");
    while (1);
  }

  tca8418.matrix(ROWS, COLS);

  for (int i = 0; i < 128; i++) {
    noteToPad[i] = -1;
    velocities[i] = 0;
  }
  for (int i = 0; i < NUMPIXELS; i++) {
    int note = padToNote[i];
    noteToPad[note] = i;
    keysUpdated[i] = false;
  }

  for (int i = 0; i < VELOCITY_BUFFER_SIZE; i++) {
    velocityBuffer[i] = 0;
  }

  keypadPixels.clear();
  showPixels();

  analogReadResolution(12);

  Serial.println("Setup complete!");
}

// Returns true if the device-side USB is connected and settled
bool usbDeviceReady() {
  if (!TinyUSBDevice.mounted()) return false;
  if (millis() - usbReconnectTime < USB_SETTLE_MS) return false;
  return true;
}

void loop() {
  // Track USB device mount/unmount transitions (cable wiggle recovery)
  bool mounted = TinyUSBDevice.mounted();
  if (mounted && !usbWasMounted) {
    // Just reconnected — record time so we can let USB settle
    usbReconnectTime = millis();
    Serial.println("USB device reconnected, settling...");

    // Flush stale trackpad queue
    queueReadIdx = queueWriteIdx;

    // Reset smoothing filters so we don't send stale deltas
    smoothX = 0;
    smoothY = 0;
  }
  if (!mounted && usbWasMounted) {
    Serial.println("USB device disconnected");
    // Last chance to persist any staged settings before we lose power.
    if (pendingEepromSave) {
      EEPROM.commit();
      pendingEepromSave = false;
    }
  }
  usbWasMounted = mounted;

  // Handle keypad events
  handleKeypad();

  // Handle incoming MIDI messages
  readMIDI();

  // Handle pots and sliders (or, in calibration mode, track raw min/max)
  if (calMode) {
    if (calPage == CAL_PAGE_KEYTEST) updateKeyTestPage();
    else updateCalibrationMode();
  } else {
    updatePotValues();
  }

  // Process queued trackpad reports (from Core 1)
  processTrackpadQueue();

  // Handle non-blocking pinch key sequence
  processPinchKeySequence();

  // Print status messages from Core 1 (avoids mutex deadlock)
  if (flagCore1Ready) {
    flagCore1Ready = false;
    Serial.println("USB Host ready on Core 1");
  }
  if (flagTrackpadConnected) {
    flagTrackpadConnected = false;
    Serial.println("Trackpad connected");
    core1Frozen = false;  // Reset frozen flag on new connection
  }
  if (flagTrackpadDisconnected) {
    flagTrackpadDisconnected = false;
    Serial.println("Trackpad disconnected");
  }

  // Check for Core 1 freeze (known PIO-USB bug)
  if (trackpadConnected && !core1Frozen) {
    unsigned long now = millis();
    if (now - core1Heartbeat > CORE1_TIMEOUT_MS) {
      core1Frozen = true;
      Serial.println("WARNING: Core 1 appears frozen (PIO-USB bug)");
      Serial.println("Unplug and replug trackpad to recover");
    }
  }

  unsigned long currentTime = millis();
  if (inBatch && (currentTime - lastMessageTime > batchTimeout)) {
    inBatch = false;
    if (batchMessageCount >= BATCH_MIN_MESSAGE_COUNT && !shouldSkipRefresh()) {
      // Remove the updateLEDs call since it's not defined
    }
    batchMessageCount = 0;
  }

  if (currentTime - previousMillis >= interval) {
    previousMillis = currentTime;
    flashState = !flashState;
    updateFlashingLEDs();
  }

  updateCheatFlash();
  updateCalFlash();
  updateBrightFlash();
  maybeCommitEeprom();

  // Throttle NeoPixel updates — bit-banging disables interrupts which can
  // cause USB to miss SOF packets and drop the connection
  static unsigned long lastPixelShow = 0;
  if (currentTime - lastPixelShow >= 8) {  // ~120 Hz max
    lastPixelShow = currentTime;
    showPixels();
  }
}

// Process trackpad reports from the queue (runs on Core 0)
void processTrackpadQueue() {
  if (!usbDeviceReady()) {
    // Drain the queue silently when USB is disconnected/settling
    while (queueReadIdx != queueWriteIdx) {
      reportQueue[queueReadIdx].valid = false;
      queueReadIdx = (queueReadIdx + 1) % TRACKPAD_REPORT_QUEUE_SIZE;
    }
    return;
  }

  while (queueReadIdx != queueWriteIdx) {
    uint8_t idx = queueReadIdx;
    if (reportQueue[idx].valid) {
      if (usb_hid.ready()) {
        uint8_t report[5];
        memcpy(report, (void*)reportQueue[idx].data, 5);

        // Scale + smooth cursor movement
        int8_t rawX = (int8_t)report[1];
        int8_t rawY = (int8_t)report[2];
        float scaledX = rawX * 2.5f;
        float scaledY = rawY * 2.5f;
        smoothX = TRACKPAD_ALPHA * scaledX + (1.0f - TRACKPAD_ALPHA) * smoothX;
        smoothY = TRACKPAD_ALPHA * scaledY + (1.0f - TRACKPAD_ALPHA) * smoothY;
        // Clamp to int8 range
        float outX = smoothX > 127 ? 127 : (smoothX < -127 ? -127 : smoothX);
        float outY = smoothY > 127 ? 127 : (smoothY < -127 ? -127 : smoothY);
        report[1] = (uint8_t)((int8_t)roundf(outX));
        report[2] = (uint8_t)((int8_t)roundf(outY));

        if (xyPadMode) {
          xyPadX += outX / 8.0f;
          xyPadY -= outY / 8.0f;  // invert: trackpad +Y is down, XY pad +Y is up
          if (xyPadX < 0) xyPadX = 0;
          if (xyPadX > 127) xyPadX = 127;
          if (xyPadY < 0) xyPadY = 0;
          if (xyPadY > 127) xyPadY = 127;

          int ccX = (int)xyPadX;
          int ccY = (int)xyPadY;
          if (ccX != lastXyCC_X) {
            MIDI.sendControlChange(XY_CC_X, ccX, MIDI_OUT_CH);
            lastXyCC_X = ccX;
          }
          if (ccY != lastXyCC_Y) {
            MIDI.sendControlChange(XY_CC_Y, ccY, MIDI_OUT_CH);
            lastXyCC_Y = ccY;
          }
          uint8_t buttons = report[0] & 0x07;
          if (buttons != lastXyButtons) {
            MIDI.sendControlChange(XY_CC_BUTTON, buttons ? 127 : 0, MIDI_OUT_CH);
            lastXyButtons = buttons;
          }
        } else {
          usb_hid.sendReport(0, report, 5);
        }
      }
      reportQueue[idx].valid = false;
    }
    queueReadIdx = (queueReadIdx + 1) % TRACKPAD_REPORT_QUEUE_SIZE;
  }
}

// Non-blocking pinch key sequence (runs on Core 0)
void processPinchKeySequence() {
  if (!pinchPending) return;
  if (!usbDeviceReady()) return;  // Don't send keys if USB isn't settled

  unsigned long now = millis();
  if (now - pinchStateTime < 10) return;  // 10ms between states

  uint8_t keyReport[8] = {0, 0, 0, 0, 0, 0, 0, 0};

  switch (pinchState) {
    case 0:  // Start: Ctrl+Shift+M press (Windows)
      keyReport[0] = KEY_MOD_LCTRL | KEY_MOD_LSHIFT;
      keyReport[2] = KEY_M;
      usb_keyboard.sendReport(0, keyReport, 8);
      pinchState = 1;
      pinchStateTime = now;
      break;

    case 1:  // Release Windows keys
      usb_keyboard.sendReport(0, keyReport, 8);
      pinchState = 2;
      pinchStateTime = now;
      break;

    case 2:  // Cmd+Shift+M press (Mac)
      keyReport[0] = KEY_MOD_LGUI | KEY_MOD_LSHIFT;
      keyReport[2] = KEY_M;
      usb_keyboard.sendReport(0, keyReport, 8);
      pinchState = 3;
      pinchStateTime = now;
      break;

    case 3:  // Release Mac keys, done
      usb_keyboard.sendReport(0, keyReport, 8);
      pinchState = 0;
      pinchPending = false;
      break;
  }
}

void processCheatCode(int pixel) {
  if (pixel < 40 || pixel > 48) return;

  unsigned long now = millis();
  if (cheatProgress > 0 && now - cheatLastInputTime > CHEAT_TIMEOUT_MS) {
    cheatProgress = 0;
  }
  cheatLastInputTime = now;

  if (pixel == CHEAT_SEQ[cheatProgress]) {
    cheatProgress++;
    if (cheatProgress >= CHEAT_SEQ_LEN) {
      cheatProgress = 0;
      xyPadMode = !xyPadMode;
      xyPadX = 63.5f;
      xyPadY = 63.5f;
      lastXyCC_X = -1;
      lastXyCC_Y = -1;
      lastXyButtons = 0;
      cheatFlashStart = millis();
      EEPROM.write(EEPROM_MAGIC_ADDR, EEPROM_MAGIC);
      EEPROM.write(EEPROM_XYMODE_ADDR, xyPadMode ? 1 : 0);
      pendingEepromSave = true;
      pendingEepromSaveTime = millis();
      Serial.print("Cheat code! xyPadMode = ");
      Serial.println(xyPadMode ? "ON" : "OFF");
    }
  } else if (pixel == CHEAT_SEQ[0]) {
    cheatProgress = 1;
  } else {
    cheatProgress = 0;
  }
}

// Commit EEPROM only when it's safe: flash is finished, trackpad queue drained.
// The erase stalls interrupts for ~10-20 ms and can glitch PIO-USB otherwise.
void maybeCommitEeprom() {
  if (!pendingEepromSave) return;

  unsigned long now = millis();
  bool deadline = (now - pendingEepromSaveTime) >= SAVE_DEADLINE_MS;

  if (!deadline) {
    if (cheatFlashStart != 0) return;                  // flash still running
    if (calFlashStart != 0) return;                    // cal feedback flash running
    if (brightFlashStart != 0) return;                 // brightness saved flash running
    if (queueReadIdx != queueWriteIdx) return;         // trackpad reports pending
    if (now - lastTrackpadActivity < 50) return;       // recent trackpad traffic
  }

  EEPROM.commit();
  pendingEepromSave = false;
  Serial.println(deadline ? "EEPROM committed (deadline)" : "EEPROM committed");
}

void updateCheatFlash() {
  if (cheatFlashStart == 0) return;

  unsigned long elapsed = millis() - cheatFlashStart;
  if (elapsed >= CHEAT_FLASH_DURATION_MS) {
    for (int i = 0; i < 9; i++) {
      int keyIndex = CHEAT_GRID_KEYIDX[i];
      int pixel = padToPixel[keyIndex];
      int midiNote = padToNote[keyIndex];
      if (pixel >= 0 && midiNote >= 0) {
        keypadPixels.setPixelColor(pixel, velocityToColor(velocities[midiNote]));
      }
    }
    cheatFlashStart = 0;
    return;
  }

  bool on = (elapsed / 75) % 2 == 0;
  uint32_t color = on
    ? (xyPadMode ? keypadPixels.Color(0x00, 0x55, 0xFF)   // blue = XY pad
                 : keypadPixels.Color(0xD6, 0x35, 0x00))  // orange = trackpad
    : keypadPixels.Color(0xFF, 0xFF, 0xFF);                // white
  for (int i = 0; i < 9; i++) {
    int pixel = padToPixel[CHEAT_GRID_KEYIDX[i]];
    if (pixel >= 0) {
      keypadPixels.setPixelColor(pixel, color);
    }
  }
}

// ============================================================================
// LED brightness (see BRIGHT_SEQ)
// ============================================================================

// Show the LEDs at ledLevel. The pixel buffer keeps full colours; a scaled
// copy is shown and the full colours put back. Same maths as the old
// setBrightness(50) at max, except a lit channel never rounds down to 0.
void showPixels() {
  static uint8_t full[NUMPIXELS * 3];
  uint8_t *px = keypadPixels.getPixels();
  size_t n = (size_t)keypadPixels.numPixels() * 3;
  if (n > sizeof(full)) n = sizeof(full);
  memcpy(full, px, n);
  for (size_t i = 0; i < n; i++) {
    if (px[i]) {
      uint8_t v = (uint8_t)((px[i] * (ledLevel + 1)) >> 8);
      px[i] = v ? v : 1;
    }
  }
  keypadPixels.show();
  memcpy(px, full, n);
}

// Put every pad back to the colours the host asked for (as exitCalMode does).
void restoreAllLeds() {
  keypadPixels.clear();
  for (int i = 0; i < NUMPIXELS; i++) {
    int note = padToNote[i];
    int pixel = padToPixel[i];
    if (note >= 0 && pixel >= 0 && velocities[note] > 0) {
      keypadPixels.setPixelColor(pixel, velocityToColor(velocities[note]));
    }
  }
}

// The 3x3 grid only (CHEAT_GRID_KEYIDX), host colours back.
void restoreGridLeds() {
  for (int i = 0; i < 9; i++) {
    int keyIndex = CHEAT_GRID_KEYIDX[i];
    int note = padToNote[keyIndex];
    int pixel = padToPixel[keyIndex];
    if (pixel < 0) continue;
    keypadPixels.setPixelColor(pixel, (note >= 0 && velocities[note] > 0) ? velocityToColor(velocities[note]) : 0);
  }
}

void setGridLeds(uint32_t color) {
  for (int i = 0; i < 9; i++) {
    int pixel = padToPixel[CHEAT_GRID_KEYIDX[i]];
    if (pixel >= 0) keypadPixels.setPixelColor(pixel, color);
  }
}

void setAllLeds(uint32_t color) {
  for (int i = 0; i < NUMPIXELS; i++) {
    int pixel = padToPixel[i];
    if (pixel >= 0) keypadPixels.setPixelColor(pixel, color);
  }
}

void processBrightSequence(int pixel) {
  if (pixel < 40 || pixel > 48) return;

  unsigned long now = millis();
  if (brightProgress > 0 && now - brightLastInputTime > CHEAT_TIMEOUT_MS) {
    brightProgress = 0;
  }
  brightLastInputTime = now;

  if (pixel == BRIGHT_SEQ[brightProgress]) {
    brightProgress++;
    if (brightProgress >= BRIGHT_SEQ_LEN) {
      brightProgress = 0;
      enterBrightMode();   // the final Right is being held right now
    }
  } else if (pixel == BRIGHT_SEQ[0]) {
    // A fourth Up keeps the last three: Up Up Up Up Down... still counts
    brightProgress = (brightProgress == 3) ? 3 : 1;
  } else {
    brightProgress = 0;
  }
}

void enterBrightMode() {
  brightMode = true;
  brightLevelAtEntry = ledLevel;
  brightActivePot = -1;
  for (int i = 0; i < NUM_POTS; i++) brightPotStart[i] = previousPotValues[i];
  brightFlashStart = 0;
  Serial.print("Brightness armed: turn a knob, let go of Right to save (level ");
  Serial.print(ledLevel);
  Serial.println(")");
}

// Called for every knob reading while Right is held. The knob that first moves
// BRIGHT_PICKUP_CC takes over, so the level doesn't jump on entry.
void brightKnob(int channel, int cc) {
  if (brightPotStart[channel] < 0) brightPotStart[channel] = cc;
  if (brightActivePot < 0) {
    if (abs(cc - brightPotStart[channel]) < BRIGHT_PICKUP_CC) return;
    brightActivePot = channel;
    setAllLeds(keypadPixels.Color(0xD6, 0x35, 0x00));   // signature orange at the live level = preview
  }
  if (channel != brightActivePot) return;
  ledLevel = LED_LEVEL_MIN + (cc * (LED_LEVEL_MAX - LED_LEVEL_MIN) + 63) / 127;
}

void exitBrightMode() {
  brightMode = false;
  if (brightActivePot >= 0) restoreAllLeds();
  if (ledLevel == brightLevelAtEntry) {
    Serial.println("Brightness unchanged");
    return;
  }
  EEPROM.write(EEPROM_BRIGHT_MAGIC_ADDR, EEPROM_BRIGHT_MAGIC);
  EEPROM.write(EEPROM_BRIGHT_ADDR, ledLevel);
  pendingEepromSave = true;
  pendingEepromSaveTime = millis();
  brightFlashStart = millis();
  Serial.print("Brightness saved: level ");
  Serial.println(ledLevel);
}

// Saved: the 3x3 grid blinks green (the rest already shows the host's
// colours), then everything is refreshed from the host's colours.
void updateBrightFlash() {
  if (brightFlashStart == 0) return;
  unsigned long elapsed = millis() - brightFlashStart;
  bool on = elapsed < BRIGHT_FLASH_MS && (elapsed / 75) % 2 == 0;
  static bool wasOn = false;
  if (on != wasOn) {
    if (on) setGridLeds(keypadPixels.Color(0x00, 0xFF, 0x00));
    else restoreGridLeds();
    wasOn = on;
  }
  if (elapsed >= BRIGHT_FLASH_MS) {
    brightFlashStart = 0;
    wasOn = false;
    restoreAllLeds();   // picks up host updates held back during the flash
  }
}

// ============================================================================
// Slider/pot calibration: EEPROM persistence + on-device calibration mode
// ============================================================================

static void eepromWrite16(int addr, int value) {
  EEPROM.write(addr, value & 0xFF);
  EEPROM.write(addr + 1, (value >> 8) & 0xFF);
}

static int eepromRead16(int addr) {
  return EEPROM.read(addr) | (EEPROM.read(addr + 1) << 8);
}

// Restore calibration saved by a previous run. Returns false (leaving the
// compiled-in defaults untouched) if the block is missing or corrupt.
bool loadCalibrationFromEeprom() {
  if (EEPROM.read(EEPROM_CAL_MAGIC_ADDR) != EEPROM_CAL_MAGIC) return false;
  uint8_t version = EEPROM.read(EEPROM_CAL_VER_ADDR);
  int numValues;
  if (version == 1) numValues = CAL_V1_NUM_VALUES;  // pre-centre-detent layout
  else if (version == EEPROM_CAL_VERSION) numValues = CAL_NUM_VALUES;
  else return false;

  uint8_t checksum = CAL_CHECKSUM_SEED;
  for (int i = 0; i < numValues * 2; i++) {
    checksum ^= EEPROM.read(EEPROM_CAL_DATA_ADDR + i);
  }
  if (checksum != EEPROM.read(EEPROM_CAL_DATA_ADDR + numValues * 2)) {
    Serial.println("Calibration block checksum mismatch, using defaults");
    return false;
  }

  int addr = EEPROM_CAL_DATA_ADDR;
  for (int i = 0; i < NUM_SLIDERS; i++, addr += 2) sliderMinValues[i] = eepromRead16(addr);
  for (int i = 0; i < NUM_SLIDERS; i++, addr += 2) sliderMaxValues[i] = eepromRead16(addr);
  for (int i = 0; i < NUM_POTS; i++, addr += 2) potMinValues[i] = eepromRead16(addr);
  for (int i = 0; i < NUM_POTS; i++, addr += 2) potMaxValues[i] = eepromRead16(addr);
  if (version >= 2) {
    for (int i = 0; i < NUM_POTS; i++, addr += 2) potCenterValues[i] = eepromRead16(addr);
  }
  return true;
}

// Stage the current calibration arrays into EEPROM. The actual flash commit
// is deferred via pendingEepromSave (see maybeCommitEeprom).
void saveCalibrationToEeprom() {
  int addr = EEPROM_CAL_DATA_ADDR;
  for (int i = 0; i < NUM_SLIDERS; i++, addr += 2) eepromWrite16(addr, sliderMinValues[i]);
  for (int i = 0; i < NUM_SLIDERS; i++, addr += 2) eepromWrite16(addr, sliderMaxValues[i]);
  for (int i = 0; i < NUM_POTS; i++, addr += 2) eepromWrite16(addr, potMinValues[i]);
  for (int i = 0; i < NUM_POTS; i++, addr += 2) eepromWrite16(addr, potMaxValues[i]);
  for (int i = 0; i < NUM_POTS; i++, addr += 2) eepromWrite16(addr, potCenterValues[i]);

  uint8_t checksum = CAL_CHECKSUM_SEED;
  for (int i = 0; i < CAL_NUM_VALUES * 2; i++) {
    checksum ^= EEPROM.read(EEPROM_CAL_DATA_ADDR + i);
  }
  EEPROM.write(EEPROM_CAL_MAGIC_ADDR, EEPROM_CAL_MAGIC);
  EEPROM.write(EEPROM_CAL_VER_ADDR, EEPROM_CAL_VERSION);
  EEPROM.write(EEPROM_CAL_CHECKSUM_ADDR, checksum);

  pendingEepromSave = true;
  pendingEepromSaveTime = millis();
}

void enterCalMode() {
  calMode = true;
  calPage = CAL_PAGE_KEYTEST;
  cheatProgress = 0;
  calSeqProgress = 0;
  calSkipHoldStart = 0;
  calPageFlashStart = 0;
  for (int i = 0; i < NUMPIXELS; i++) keyTested[i] = false;
  for (int i = 0; i < NUM_SLIDERS; i++) {
    calMinSlider[i] = 4095;
    calMaxSlider[i] = 0;
  }
  for (int i = 0; i < NUM_POTS; i++) {
    calMinPot[i] = 4095;
    calMaxPot[i] = 0;
    calCenterPot[i] = -1;
  }
  keypadPixels.clear();
  Serial.println("Calibration mode: key test - press every pad (hold B to skip)");
}

// Leave the key test page for the analog page. Green flash = every pad
// passed, amber = skipped with at least one pad untested.
void enterCalAnalogPage(bool allPassed) {
  calPage = CAL_PAGE_ANALOG;
  calSkipHoldStart = 0;
  calPageFlashColor = allPassed ? keypadPixels.Color(0x00, 0x80, 0x00)
                                : keypadPixels.Color(0x80, 0x40, 0x00);
  calPageFlashStart = millis();
  if (allPassed) {
    Serial.println("Key test passed: all pads OK");
  } else {
    Serial.print("Key test skipped, untested keyIndex:");
    for (int i = 0; i < NUMPIXELS; i++) {
      if (padToPixel[i] >= 0 && !keyTested[i]) {
        Serial.print(" ");
        Serial.print(i);
      }
    }
    Serial.println();
  }
  Serial.println("Calibration mode: sweep all sliders/pots full travel, then A=save B=cancel");
}

// Leave the analog page for the centre-detent page (blue flash).
void enterCalCenterPage() {
  calPage = CAL_PAGE_CENTER;
  calPageFlashColor = keypadPixels.Color(0x00, 0x20, 0x80);
  calPageFlashStart = millis();
  for (int i = 0; i < NUM_POTS; i++) calCenterPot[i] = -1;
  Serial.println("Calibration mode: set all pots to their centre notch, then A=save B=cancel");
}

// The range a pot will have after saving: the freshly swept one if it was
// accepted on the analog page, otherwise its current calibration.
static void calPotRange(int ch, int &lo, int &hi) {
  if (calMaxPot[ch] - calMinPot[ch] >= CAL_MIN_SPAN) {
    lo = calMinPot[ch];
    hi = calMaxPot[ch];
  } else {
    lo = potMinValues[ch];
    hi = potMaxValues[ch];
  }
}

// A centre reading is only taken if the pot sits in the middle 40% of its
// travel, so a knob left at an end can't be stored as its centre.
static bool calCenterValid(int ch) {
  int lo, hi;
  calPotRange(ch, lo, hi);
  int raw = calCenterPot[ch];
  return raw >= 0 && raw > lo + (hi - lo) * 3 / 10 && raw < hi - (hi - lo) * 3 / 10;
}

// Key test page: dim red = not pressed yet, green = pressed at least once,
// white = currently held. Also handles the long-press-B skip.
void updateKeyTestPage() {
  if (calSkipHoldStart != 0 && millis() - calSkipHoldStart >= CAL_SKIP_HOLD_MS) {
    enterCalAnalogPage(false);
    return;
  }

  bool allTested = true;
  for (int i = 0; i < NUMPIXELS; i++) {
    int pixel = padToPixel[i];
    if (pixel < 0) continue;
    uint32_t color;
    if (keyHeld[i]) color = keypadPixels.Color(0x40, 0x40, 0x40);
    else if (keyTested[i]) color = keypadPixels.Color(0x00, 0x30, 0x00);
    else color = keypadPixels.Color(0x08, 0x00, 0x00);
    keypadPixels.setPixelColor(pixel, color);
    if (!keyTested[i]) allTested = false;
  }

  // Wait for release so the last pad's press doesn't carry into page 2
  if (allTested) {
    bool anyHeld = false;
    for (int i = 0; i < NUMPIXELS; i++) {
      if (padToPixel[i] >= 0 && keyHeld[i]) anyHeld = true;
    }
    if (!anyHeld) enterCalAnalogPage(true);
  }
}

void exitCalMode(bool save) {
  calMode = false;

  if (save) {
    int accepted = 0;
    // Only channels that were swept through a healthy span are updated, so
    // a partial calibration (e.g. one replaced slider) leaves the rest alone.
    for (int i = 0; i < NUM_SLIDERS; i++) {
      if (calMaxSlider[i] - calMinSlider[i] >= CAL_MIN_SPAN) {
        sliderMinValues[i] = calMinSlider[i];
        sliderMaxValues[i] = calMaxSlider[i];
        accepted++;
      }
    }
    for (int i = 0; i < NUM_POTS; i++) {
      // Checked before the range is applied; calPotRange already accounts
      // for the newly swept range.
      bool centerOk = calCenterValid(i);
      if (calMaxPot[i] - calMinPot[i] >= CAL_MIN_SPAN) {
        potMinValues[i] = calMinPot[i];
        potMaxValues[i] = calMaxPot[i];
        accepted++;
      }
      if (centerOk) {
        potCenterValues[i] = calCenterPot[i];
        accepted++;
      }
    }
    saveCalibrationToEeprom();
    Serial.print("Calibration saved, channels updated: ");
    Serial.println(accepted);
  } else {
    Serial.println("Calibration cancelled");
  }

  // Force re-init of the filtering pipeline so new ranges apply immediately
  for (int i = 0; i < NUM_SLIDERS; i++) {
    previousSliderValues[i] = -1;
    smoothedSliderValues[i] = 0;
    lastSliderDirection[i] = 0;
    sliderRawRejects[i] = 0;
  }
  for (int i = 0; i < NUM_POTS; i++) {
    previousPotValues[i] = -1;
    smoothedPotValues[i] = 0;
    lastPotDirection[i] = 0;
    potRawRejects[i] = 0;
  }

  // Restore normal LED state from MIDI velocities
  keypadPixels.clear();
  for (int i = 0; i < NUMPIXELS; i++) {
    int note = padToNote[i];
    int pixel = padToPixel[i];
    if (note >= 0 && pixel >= 0 && velocities[note] > 0) {
      keypadPixels.setPixelColor(pixel, velocityToColor(velocities[note]));
    }
  }

  calFlashColor = save ? keypadPixels.Color(0x00, 0x80, 0x00)   // green = saved
                       : keypadPixels.Color(0x40, 0x40, 0x40);  // white = cancelled
  calFlashStart = millis();
}

// Sample every channel, track min/max, and paint per-channel progress LEDs:
// sliders on pixels 0..11, pots on pixels 16..23. Red = not enough travel
// seen yet, green = channel will be accepted on save.
void updateCalibrationMode() {
  static unsigned long lastCalUpdate = 0;
  if (millis() - lastCalUpdate < 5) return;
  lastCalUpdate = millis();

  // Page-change flash from the key test page, then start from a blank pad
  if (calPageFlashStart != 0) {
    if (millis() - calPageFlashStart < CAL_PAGE_FLASH_MS) {
      keypadPixels.fill(calPageFlashColor);
      return;
    }
    calPageFlashStart = 0;
    keypadPixels.clear();
  }

  if (calPage == CAL_PAGE_CENTER) {
    updateCalCenterPage();
    return;
  }

  for (int ch = 0; ch < NUM_SLIDERS; ch++) {
    mux.channel(ch);
    delayMicroseconds(100);
    int raw = readBurstTrimmedMean(SLIDERS_PIN);
    if (raw < calMinSlider[ch]) calMinSlider[ch] = raw;
    if (raw > calMaxSlider[ch]) calMaxSlider[ch] = raw;
    bool ok = (calMaxSlider[ch] - calMinSlider[ch]) >= CAL_MIN_SPAN;
    keypadPixels.setPixelColor(ch, ok ? keypadPixels.Color(0x00, 0x30, 0x00)
                                      : keypadPixels.Color(0x30, 0x00, 0x00));
  }

  for (int ch = 0; ch < NUM_POTS; ch++) {
    mux.channel(ch);
    delayMicroseconds(100);
    int raw = readBurstTrimmedMean(POTS_PIN);
    if (raw < calMinPot[ch]) calMinPot[ch] = raw;
    if (raw > calMaxPot[ch]) calMaxPot[ch] = raw;
    bool ok = (calMaxPot[ch] - calMinPot[ch]) >= CAL_MIN_SPAN;
    keypadPixels.setPixelColor(CAL_POT_PIXEL_BASE + ch,
                               ok ? keypadPixels.Color(0x00, 0x30, 0x00)
                                  : keypadPixels.Color(0x30, 0x00, 0x00));
  }

  // Hint keys: A = save (green), B = cancel (white)
  keypadPixels.setPixelColor(CAL_SAVE_PIXEL, keypadPixels.Color(0x00, 0x80, 0x00));
  keypadPixels.setPixelColor(CAL_CANCEL_PIXEL, keypadPixels.Color(0x40, 0x40, 0x40));
}

// Centre page: pots on pixels 16..23, green = near mid-travel and will be
// stored as the CC 64 point on save, red = not near the middle (keeps its
// previous centre). Readings are lightly smoothed so the stored value isn't
// one noisy sample.
void updateCalCenterPage() {
  for (int ch = 0; ch < NUM_POTS; ch++) {
    mux.channel(ch);
    delayMicroseconds(100);
    int raw = readBurstTrimmedMean(POTS_PIN);
    if (calCenterPot[ch] < 0 || abs(raw - calCenterPot[ch]) > ADC_OUTLIER_THRESHOLD) {
      calCenterPot[ch] = raw;  // first reading, or the knob was moved
    } else {
      calCenterPot[ch] = (calCenterPot[ch] * 3 + raw) / 4;
    }
    keypadPixels.setPixelColor(CAL_POT_PIXEL_BASE + ch,
                               calCenterValid(ch) ? keypadPixels.Color(0x00, 0x30, 0x00)
                                                  : keypadPixels.Color(0x30, 0x00, 0x00));
  }

  keypadPixels.setPixelColor(CAL_SAVE_PIXEL, keypadPixels.Color(0x00, 0x80, 0x00));
  keypadPixels.setPixelColor(CAL_CANCEL_PIXEL, keypadPixels.Color(0x40, 0x40, 0x40));
}

void updateCalFlash() {
  if (calFlashStart == 0) return;

  unsigned long elapsed = millis() - calFlashStart;
  if (elapsed >= CAL_FLASH_DURATION_MS) {
    for (int i = 0; i < 9; i++) {
      int keyIndex = CHEAT_GRID_KEYIDX[i];
      int pixel = padToPixel[keyIndex];
      int midiNote = padToNote[keyIndex];
      if (pixel >= 0 && midiNote >= 0) {
        keypadPixels.setPixelColor(pixel, velocityToColor(velocities[midiNote]));
      }
    }
    calFlashStart = 0;
    return;
  }

  bool on = (elapsed / 75) % 2 == 0;
  for (int i = 0; i < 9; i++) {
    int pixel = padToPixel[CHEAT_GRID_KEYIDX[i]];
    if (pixel >= 0) {
      keypadPixels.setPixelColor(pixel, on ? calFlashColor : 0);
    }
  }
}

// Track progress through the calibration entry sequence (corner circles).
// Mirrors processCheatCode's timeout behaviour with its own counter.
void processCalSequence(int pixel) {
  if (pixel < 40 || pixel > 48) return;

  unsigned long now = millis();
  if (calSeqProgress > 0 && now - calSeqLastInputTime > CHEAT_TIMEOUT_MS) {
    calSeqProgress = 0;
  }
  calSeqLastInputTime = now;

  // Bottom row must be held the whole time; otherwise the circle doesn't count.
  if (!calGuardHeld()) {
    calSeqProgress = 0;
    return;
  }

  if (pixel == CAL_SEQ[calSeqProgress]) {
    calSeqProgress++;
    if (calSeqProgress >= CAL_SEQ_LEN) {
      calSeqProgress = 0;
      enterCalMode();
    }
  } else if (pixel == CAL_SEQ[0]) {
    calSeqProgress = 1;
  } else {
    calSeqProgress = 0;
  }
}

void handleKeypad() {
  if (tca8418.available() > 0) {
    int k = tca8418.getEvent();
    bool pressed = k & 0x80;
    k &= 0x7F;
    k--;
    uint8_t row = k / 10;
    uint8_t col = k % 10;

    int keyIndex = (row * COLS) + col;
    if (keyIndex >= 0 && keyIndex < NUMPIXELS) {
      int midiNote = padToNote[keyIndex];

      if (pressed) {
        keyHeld[keyIndex] = true;
        if (calMode) {
          // Calibration mode swallows key presses. Key test page: record the
          // press (holding B skips ahead). Analog page: A moves on to the
          // centre page, B cancels. Centre page: A saves, B cancels.
          int pixel = padToPixel[keyIndex];
          if (calPage == CAL_PAGE_KEYTEST) {
            keyTested[keyIndex] = true;
            if (pixel == CAL_CANCEL_PIXEL) calSkipHoldStart = millis();
            return;
          }
          if (pixel == CAL_SAVE_PIXEL) {
            if (calPage == CAL_PAGE_ANALOG) enterCalCenterPage();
            else exitCalMode(true);
          } else if (pixel == CAL_CANCEL_PIXEL) {
            exitCalMode(false);
          }
          return;
        }
        processCheatCode(padToPixel[keyIndex]);
        processCalSequence(padToPixel[keyIndex]);
        processBrightSequence(padToPixel[keyIndex]);

        if (usbDeviceReady()) {
          MIDI.sendNoteOn(midiNote, 127, MIDI_OUT_CH);
        }

        Serial.print("Button pressed -> Row:");
        Serial.print(row);
        Serial.print(" Col:");
        Serial.print(col);
        Serial.print(" KeyIndex:");
        Serial.print(keyIndex);
        Serial.print(" MIDI Note:");
        Serial.print(midiNote);
        Serial.println(" ON");
      } else {
        keyHeld[keyIndex] = false;
        if (calMode && padToPixel[keyIndex] == CAL_CANCEL_PIXEL) calSkipHoldStart = 0;
        if (brightMode && padToPixel[keyIndex] == BRIGHT_HOLD_PIXEL) exitBrightMode();
        if (usbDeviceReady()) {
          MIDI.sendNoteOff(midiNote, 0, MIDI_OUT_CH);
        }

        Serial.print("Button released -> Row:");
        Serial.print(row);
        Serial.print(" Col:");
        Serial.print(col);
        Serial.print(" KeyIndex:");
        Serial.print(keyIndex);
        Serial.print(" MIDI Note:");
        Serial.print(midiNote);
        Serial.println(" OFF");
      }
    }
  }
}

int findChannelForSlider(int sliderNum) {
  for (int i = 0; i < NUM_SLIDERS; i++) {
    if (sliderMap[i] == sliderNum) return i;
  }
  return -1;
}

int findChannelForPot(int potNum) {
  for (int i = 0; i < NUM_POTS; i++) {
    if (potMap[i] == potNum) return i;
  }
  return -1;
}

// CC bins are 10 internal units wide. Require this many extra units past
// the bin boundary before flipping CC. Absorbs residual smoothed-value
// jitter at the quantization step. Larger CC moves (>=2) bypass hysteresis
// so real movement is unaffected.
#define CC_BOUNDARY_HYST 4

// Quantize a 0..1270 internal value to a 0..127 CC, with sticky boundaries
// against prevCC. prevCC < 0 means uninitialized — take whatever rounds.
static inline int quantizeWithHysteresis(int internal, int prevCC) {
  int candidate = (internal + 5) / 10;
  if (prevCC < 0 || abs(candidate - prevCC) >= 2) return candidate;
  if (candidate == prevCC) return prevCC;
  if (candidate > prevCC) {
    int upperEdge = prevCC * 10 + 5 + CC_BOUNDARY_HYST;
    return (internal >= upperEdge) ? candidate : prevCC;
  }
  int lowerEdge = prevCC * 10 - 5 - CC_BOUNDARY_HYST;
  return (internal < lowerEdge) ? candidate : prevCC;
}

// Read 10 samples, sort, return trimmed mean (drop 2 lowest + 2 highest,
// average the middle 6). Rejects EMI-burst outliers without averaging
// them in like a plain mean would.
static inline int readBurstTrimmedMean(int adcPin) {
  int samples[10];
  for (int i = 0; i < 10; i++) {
    samples[i] = analogRead(adcPin);
    delayMicroseconds(10);
  }
  for (int i = 1; i < 10; i++) {
    int key = samples[i];
    int j = i - 1;
    while (j >= 0 && samples[j] > key) {
      samples[j + 1] = samples[j];
      j--;
    }
    samples[j + 1] = key;
  }
  long sum = 0;
  for (int i = 2; i < 8; i++) sum += samples[i];
  return (int)(sum / 6);
}

int readCalibratedSlider(int channel, int prevCC) {
  mux.channel(channel);
  delayMicroseconds(100);

  int rawValue = readBurstTrimmedMean(SLIDERS_PIN);

  if (smoothedSliderValues[channel] == 0) {
    smoothedSliderValues[channel] = rawValue;
  } else {
    int rawDelta = abs(rawValue - (int)smoothedSliderValues[channel]);
    if (rawDelta > ADC_OUTLIER_THRESHOLD && sliderRawRejects[channel] < ADC_MAX_REJECTS) {
      sliderRawRejects[channel]++;
      // Drop this sample on the floor; smoothed unchanged.
    } else {
      sliderRawRejects[channel] = 0;
      smoothedSliderValues[channel] = (smoothedSliderValues[channel] * 0.6) + (rawValue * 0.4);
    }
  }

  int internal = map((int)smoothedSliderValues[channel], sliderMinValues[channel], sliderMaxValues[channel], 0, 1270);
  int cc = quantizeWithHysteresis(internal, prevCC);

  if (cc <= 2) cc = 0;
  else if (cc >= 125) cc = 127;

  return constrain(cc, 0, 127);
}

// Raw pot reading -> 0..1270. With a calibrated centre detent each half is
// mapped separately, so the notch lands on CC 64 whatever the pot's taper,
// and anything within POT_CENTER_SNAP of it outputs exactly CC 64.
static int potToInternal(int ch, int raw) {
  int lo = potMinValues[ch], hi = potMaxValues[ch], c = potCenterValues[ch];
  if (c - POT_CENTER_SNAP <= lo || c + POT_CENTER_SNAP >= hi) {
    return map(raw, lo, hi, 0, 1270);
  }
  if (raw < c - POT_CENTER_SNAP) return map(raw, lo, c - POT_CENTER_SNAP, 0, 640);
  if (raw > c + POT_CENTER_SNAP) return map(raw, c + POT_CENTER_SNAP, hi, 640, 1270);
  return 640;
}

int readCalibratedPot(int channel, int prevCC) {
  mux.channel(channel);
  delayMicroseconds(100);

  int rawValue = readBurstTrimmedMean(POTS_PIN);

  if (smoothedPotValues[channel] == 0) {
    smoothedPotValues[channel] = rawValue;
  } else {
    int rawDelta = abs(rawValue - (int)smoothedPotValues[channel]);
    if (rawDelta > ADC_OUTLIER_THRESHOLD && potRawRejects[channel] < ADC_MAX_REJECTS) {
      potRawRejects[channel]++;
    } else {
      potRawRejects[channel] = 0;
      smoothedPotValues[channel] = (smoothedPotValues[channel] * 0.6) + (rawValue * 0.4);
    }
  }

  int internal = potToInternal(channel, (int)smoothedPotValues[channel]);
  int cc = quantizeWithHysteresis(internal, prevCC);

  if (cc <= 2) cc = 0;
  else if (cc >= 125) cc = 127;

  return constrain(cc, 0, 127);
}

void updatePotValues() {
  static unsigned long lastUpdate = 0;
  if (millis() - lastUpdate > 5) {
    lastUpdate = millis();

    // Handle sliders (CC 0-11)
    for (int sliderNum = 1; sliderNum <= NUM_SLIDERS; sliderNum++) {
      int channel = findChannelForSlider(sliderNum);
      if (channel >= 0) {
        int value = readCalibratedSlider(channel, previousSliderValues[channel]);

        int sDelta = value - previousSliderValues[channel];
        int sDeadband = (sDelta * lastSliderDirection[channel] >= 0) ? 1 : 2;
        if (previousSliderValues[channel] < 0 || abs(sDelta) >= sDeadband) {
          if (usbDeviceReady()) {
            MIDI.sendControlChange(sliderNum - 1, value, MIDI_OUT_CH);
          }
          previousSliderValues[channel] = value;
          if (sDelta > 0) lastSliderDirection[channel] = 1;
          else if (sDelta < 0) lastSliderDirection[channel] = -1;

          // Console log for slider
          Serial.print("Slider #");
          Serial.print(sliderNum);
          Serial.print(" (Channel ");
          Serial.print(channel);
          Serial.print(") -> CC");
          Serial.print(sliderNum - 1);
          Serial.print(" = ");
          Serial.println(value);
        }
      }
    }

    // Handle pots (CC 20-27)
    for (int potNum = 1; potNum <= NUM_POTS; potNum++) {
      int channel = findChannelForPot(potNum);
      if (channel >= 0) {
        int value = readCalibratedPot(channel, previousPotValues[channel]);

        if (brightMode) {
          // Knob sets brightness; no CC. The value is adopted silently so
          // letting go of B doesn't send a jump to the host.
          brightKnob(channel, value);
          previousPotValues[channel] = value;
          continue;
        }

        int pDelta = value - previousPotValues[channel];
        int pDeadband = (pDelta * lastPotDirection[channel] >= 0) ? 1 : 2;
        if (previousPotValues[channel] < 0 || abs(pDelta) >= pDeadband) {
          if (usbDeviceReady()) {
            MIDI.sendControlChange(20 + potNum - 1, value, MIDI_OUT_CH);
          }
          previousPotValues[channel] = value;
          if (pDelta > 0) lastPotDirection[channel] = 1;
          else if (pDelta < 0) lastPotDirection[channel] = -1;

          // Console log for pot
          Serial.print("Pot #");
          Serial.print(potNum);
          Serial.print(" (Channel ");
          Serial.print(channel);
          Serial.print(") -> CC");
          Serial.print(20 + potNum - 1);
          Serial.print(" = ");
          Serial.println(value);
        }
      }
    }
  }
}

void readMIDI() {
  if (!usbDeviceReady()) return;
  while (usb_midi.available()) {
    uint8_t statusByte = usb_midi.read();
    uint8_t dataByte1 = usb_midi.read();
    uint8_t dataByte2 = usb_midi.read();

    unsigned long currentTime = millis();

    if (currentTime - lastMessageTime > batchTimeout) {
      inBatch = true;
      batchMessageCount = 0;
      for (int i = 0; i < NUMPIXELS; i++) {
        keysUpdated[i] = false;
      }
    }
    lastMessageTime = currentTime;

    batchMessageCount++;  // Increment the message count for this batch

    updateVelocityBuffer(dataByte2);

    uint8_t messageType = statusByte & 0xF0;
    uint8_t channel = statusByte & 0x0F;

    if (messageType == 0x90) {  // Note On message
      int midiNote = dataByte1;
      int velocity = dataByte2;

      int padIndex = noteToPad[midiNote];
      if (padIndex != -1) {
        keysUpdated[padIndex] = true;
        velocities[midiNote] = velocity;
        uint32_t color = velocityToColor(velocity);

        if (velocity == FLASHING_VELOCITY) {
          // Flashing LEDs handled in updateFlashingLEDs
        } else if (!calMode && !brightPreviewing()) {  // velocities still tracked; LEDs restored on exit
          keypadPixels.setPixelColor(padToPixel[padIndex], color);
        }
      }
    } else if (messageType == 0x80) {  // Note Off message
      int midiNote = dataByte1;
      int padIndex = noteToPad[midiNote];
      if (padIndex != -1) {
        velocities[midiNote] = 0;
        keysUpdated[padIndex] = true;
        if (!calMode && !brightPreviewing()) {
          keypadPixels.setPixelColor(padToPixel[padIndex], 0);
        }
      }
    }
  }
}

void updateVelocityBuffer(int velocity) {
  velocityBuffer[bufferIndex] = velocity;
  bufferIndex = (bufferIndex + 1) % VELOCITY_BUFFER_SIZE;
}

bool shouldSkipRefresh() {
  int consecutiveCount = 0;
  for (int i = 0; i < VELOCITY_BUFFER_SIZE; i++) {
    if (velocityBuffer[i] == 95) {
      consecutiveCount++;
      if (consecutiveCount >= 4) {
        return true;
      }
    } else {
      consecutiveCount = 0;
    }
  }
  return false;
}

void updateFlashingLEDs() {
  if (calMode || brightPreviewing()) return;
  for (int i = 0; i < NUMPIXELS; i++) {
    int midiNote = padToNote[i];
    int velocity = velocities[midiNote];
    if (velocity == FLASHING_VELOCITY) {
      if (flashState) {
        uint32_t color = velocityToColor(velocity);
        keypadPixels.setPixelColor(padToPixel[i], color);
      } else {
        keypadPixels.setPixelColor(padToPixel[i], 0);  // Turn off LED
      }
    }
  }
}

uint32_t velocityToColor(int velocity) {
  // Convert velocity to RGB color based on the provided table
  // Format: case velocity: return keypadPixels.Color(R, G, B);
  // Note: The table values are in hex, we'll convert them to decimal RGB components (0-255)

  switch (velocity) {
    case 0: return keypadPixels.Color(0x06, 0x06, 0x06);    // #BBOY GRAY
    case 1: return keypadPixels.Color(0x1E, 0x1E, 0x1E);    // #1E1E1E
    case 2: return keypadPixels.Color(0x7F, 0x7F, 0x7F);    // #7F7F7F
    case 3: return keypadPixels.Color(0xFF, 0xFF, 0xFF);    // #FFFFFF
    case 4: return keypadPixels.Color(0xFF, 0x4C, 0x4C);    // #FF4C4C
    case 5: return keypadPixels.Color(0xFF, 0x00, 0x00);    // #FF0000
    case 6: return keypadPixels.Color(0x59, 0x00, 0x00);    // #590000
    case 7: return keypadPixels.Color(0x19, 0x00, 0x00);    // #190000
    case 8: return keypadPixels.Color(0xFF, 0xBD, 0x6C);    // #FFBD6C
    case 9: return keypadPixels.Color(0xFF, 0x54, 0x00);    // #FF5400
    case 10: return keypadPixels.Color(0x59, 0x1D, 0x00);   // #591D00
    case 11: return keypadPixels.Color(0x27, 0x1B, 0x00);   // #271B00
    case 12: return keypadPixels.Color(0xFF, 0xFF, 0x4C);   // #FFFF4C
    case 13: return keypadPixels.Color(0xFF, 0xFF, 0x00);   // #FFFF00
    case 14: return keypadPixels.Color(0x59, 0x59, 0x00);   // #595900
    case 15: return keypadPixels.Color(0x19, 0x19, 0x00);   // #191900
    case 16: return keypadPixels.Color(0x88, 0xFF, 0x4C);   // #88FF4C
    case 17: return keypadPixels.Color(0x54, 0xFF, 0x00);   // #54FF00
    case 18: return keypadPixels.Color(0x1D, 0x59, 0x00);   // #1D5900
    case 19: return keypadPixels.Color(0x14, 0x2B, 0x00);   // #142B00
    case 20: return keypadPixels.Color(0x4C, 0xFF, 0x4C);   // #4CFF4C
    case 21: return keypadPixels.Color(0x00, 0xFF, 0x00);   // #00FF00
    case 22: return keypadPixels.Color(0x00, 0x59, 0x00);   // #005900
    case 23: return keypadPixels.Color(0x00, 0x19, 0x00);   // #001900
    case 24: return keypadPixels.Color(0x4C, 0xFF, 0x5E);   // #4CFF5E
    case 25: return keypadPixels.Color(0x00, 0xFF, 0x19);   // #00FF19
    case 26: return keypadPixels.Color(0x00, 0x59, 0x0D);   // #00590D
    case 27: return keypadPixels.Color(0x00, 0x19, 0x02);   // #001902
    case 28: return keypadPixels.Color(0x4C, 0xFF, 0x88);   // #4CFF88
    case 29: return keypadPixels.Color(0x00, 0xFF, 0x55);   // #00FF55
    case 30: return keypadPixels.Color(0x00, 0x59, 0x1D);   // #00591D
    case 31: return keypadPixels.Color(0x00, 0x1F, 0x12);   // #001F12
    case 32: return keypadPixels.Color(0xD6, 0x35, 0x00);   // #BBOY ORANGE
    case 33: return keypadPixels.Color(0x00, 0xFF, 0x99);   // #00FF99
    case 34: return keypadPixels.Color(0x00, 0x59, 0x35);   // #005935
    case 35: return keypadPixels.Color(0x00, 0x19, 0x12);   // #001912
    case 36: return keypadPixels.Color(0x4C, 0xC3, 0xFF);   // #4CC3FF
    case 37: return keypadPixels.Color(0x00, 0xA9, 0xFF);   // #00A9FF
    case 38: return keypadPixels.Color(0x00, 0x41, 0x52);   // #004152
    case 39: return keypadPixels.Color(0x00, 0x10, 0x19);   // #001019
    case 40: return keypadPixels.Color(0x4C, 0x88, 0xFF);   // #4C88FF
    case 41: return keypadPixels.Color(0x00, 0x55, 0xFF);   // #0055FF
    case 42: return keypadPixels.Color(0x00, 0x1D, 0x59);   // #001D59
    case 43: return keypadPixels.Color(0x00, 0x08, 0x19);   // #000819
    case 44: return keypadPixels.Color(0x4C, 0x4C, 0xFF);   // #4C4CFF
    case 45: return keypadPixels.Color(0x00, 0x00, 0xFF);   // #0000FF
    case 46: return keypadPixels.Color(0x00, 0x00, 0x59);   // #000059
    case 47: return keypadPixels.Color(0x00, 0x00, 0x19);   // #000019
    case 48: return keypadPixels.Color(0x87, 0x4C, 0xFF);   // #874CFF
    case 49: return keypadPixels.Color(0x54, 0x00, 0xFF);   // #5400FF
    case 50: return keypadPixels.Color(0x19, 0x00, 0x64);   // #190064
    case 51: return keypadPixels.Color(0x0F, 0x00, 0x30);   // #0F0030
    case 52: return keypadPixels.Color(0xFF, 0x4C, 0xFF);   // #FF4CFF
    case 53: return keypadPixels.Color(0xFF, 0x00, 0xFF);   // #FF00FF
    case 54: return keypadPixels.Color(0x59, 0x00, 0x59);   // #590059
    case 55: return keypadPixels.Color(0x19, 0x00, 0x19);   // #190019
    case 56: return keypadPixels.Color(0xFF, 0x4C, 0x87);   // #FF4C87
    case 57: return keypadPixels.Color(0xFF, 0x00, 0x54);   // #FF0054
    case 58: return keypadPixels.Color(0x59, 0x00, 0x1D);   // #59001D
    case 59: return keypadPixels.Color(0x22, 0x00, 0x13);   // #220013
    case 60: return keypadPixels.Color(0xFF, 0x15, 0x00);   // #FF1500
    case 61: return keypadPixels.Color(0x99, 0x35, 0x00);   // #993500
    case 62: return keypadPixels.Color(0x79, 0x51, 0x00);   // #795100
    case 63: return keypadPixels.Color(0x43, 0x64, 0x00);   // #436400
    case 64: return keypadPixels.Color(0x18, 0x18, 0x00);   // BBOY YELLOW
    case 65: return keypadPixels.Color(0x00, 0x57, 0x35);   // #005735
    case 66: return keypadPixels.Color(0x00, 0x54, 0x7F);   // #00547F
    case 67: return keypadPixels.Color(0x00, 0x00, 0xFF);   // #0000FF
    case 68: return keypadPixels.Color(0x00, 0x45, 0x4F);   // #00454F
    case 69: return keypadPixels.Color(0x25, 0x00, 0xCC);   // #2500CC
    case 70: return keypadPixels.Color(0x7F, 0x7F, 0x7F);   // #7F7F7F
    case 71: return keypadPixels.Color(0x20, 0x20, 0x20);   // #202020
    case 72: return keypadPixels.Color(0xFF, 0x00, 0x00);   // #FF0000
    case 73: return keypadPixels.Color(0xBD, 0xFF, 0x2D);   // #BDFF2D
    case 74: return keypadPixels.Color(0xAF, 0xED, 0x06);   // #AFED06
    case 75: return keypadPixels.Color(0x64, 0xFF, 0x09);   // #64FF09
    case 76: return keypadPixels.Color(0x10, 0x8B, 0x00);   // #108B00
    case 77: return keypadPixels.Color(0x00, 0xFF, 0x87);   // #00FF87
    case 78: return keypadPixels.Color(0x00, 0xA9, 0xFF);   // #00A9FF
    case 79: return keypadPixels.Color(0x00, 0x2A, 0xFF);   // #002AFF
    case 80: return keypadPixels.Color(0x3F, 0x00, 0xFF);   // #3F00FF
    case 81: return keypadPixels.Color(0x7A, 0x00, 0xFF);   // #7A00FF
    case 82: return keypadPixels.Color(0xB2, 0x1A, 0x7D);   // #B21A7D
    case 83: return keypadPixels.Color(0x40, 0x21, 0x00);   // #402100
    case 84: return keypadPixels.Color(0xFF, 0x4A, 0x00);   // #FF4A00
    case 85: return keypadPixels.Color(0x88, 0xE1, 0x06);   // #88E106
    case 86: return keypadPixels.Color(0x72, 0xFF, 0x15);   // #72FF15
    case 87: return keypadPixels.Color(0x00, 0xFF, 0x00);   // #00FF00
    case 88: return keypadPixels.Color(0x3B, 0xFF, 0x26);   // #3BFF26
    case 89: return keypadPixels.Color(0x59, 0xFF, 0x71);   // #59FF71
    case 90: return keypadPixels.Color(0x38, 0xFF, 0xCC);   // #38FFCC
    case 91: return keypadPixels.Color(0x5B, 0x8A, 0xFF);   // #5B8AFF
    case 92: return keypadPixels.Color(0x31, 0x51, 0xC6);   // #3151C6
    case 93: return keypadPixels.Color(0x87, 0x7F, 0xE9);   // #877FE9
    case 94: return keypadPixels.Color(0xD3, 0x1D, 0xFF);   // #D31DFF
    case 95: return keypadPixels.Color(0x00, 0x20, 0x00);   // #BBOY GREEN
    case 96: return keypadPixels.Color(0xFF, 0x7F, 0x00);   // #FF7F00
    case 97: return keypadPixels.Color(0xB9, 0xB0, 0x00);   // #B9B000
    case 98: return keypadPixels.Color(0x90, 0xFF, 0x00);   // #90FF00
    case 99: return keypadPixels.Color(0x83, 0x5D, 0x07);   // #835D07
    case 100: return keypadPixels.Color(0x39, 0x2B, 0x00);  // #392b00
    case 101: return keypadPixels.Color(0x14, 0x4C, 0x10);  // #144C10
    case 102: return keypadPixels.Color(0x0D, 0x50, 0x38);  // #0D5038
    case 103: return keypadPixels.Color(0x15, 0x15, 0x2A);  // #15152A
    case 104: return keypadPixels.Color(0x16, 0x20, 0x5A);  // #16205A
    case 105: return keypadPixels.Color(0x69, 0x3C, 0x1C);  // #693C1C
    case 106: return keypadPixels.Color(0xA8, 0x00, 0x0A);  // #A8000A
    case 107: return keypadPixels.Color(0xDE, 0x51, 0x3D);  // #DE513D
    case 108: return keypadPixels.Color(0xD8, 0x6A, 0x1C);  // #D86A1C
    case 109: return keypadPixels.Color(0xFF, 0xE1, 0x26);  // #FFE126
    case 110: return keypadPixels.Color(0x9E, 0xE1, 0x2F);  // #9EE12F
    case 111: return keypadPixels.Color(0x67, 0xB5, 0x0F);  // #67B50F
    case 112: return keypadPixels.Color(0x1E, 0x1E, 0x30);  // #1E1E30
    case 113: return keypadPixels.Color(0xDC, 0xFF, 0x6B);  // #DCFF6B
    case 114: return keypadPixels.Color(0x80, 0xFF, 0xBD);  // #80FFBD
    case 115: return keypadPixels.Color(0x9A, 0x99, 0xFF); // #9A99FF
    case 116: return keypadPixels.Color(0x8E, 0x66, 0xFF); // #8E66FF
    case 117: return keypadPixels.Color(0x40, 0x40, 0x40); // #404040
    case 118: return keypadPixels.Color(0x75, 0x75, 0x75);  // #757575
    case 119: return keypadPixels.Color(0xE0, 0xFF, 0xFF);  // #E0FFFF
    case 120: return keypadPixels.Color(0xA0, 0x00, 0x00);  // #A00000
    case 121: return keypadPixels.Color(0x35, 0x00, 0x00);  // #350000
    case 122: return keypadPixels.Color(0x1A, 0xD0, 0x00);  // #1AD000
    case 123: return keypadPixels.Color(0x07, 0x42, 0x00);  // #074200
    case 124: return keypadPixels.Color(0xB9, 0xB0, 0x00);  // #B9B000
    case 125: return keypadPixels.Color(0x3F, 0x31, 0x00);  // #3F3100
    case 126: return keypadPixels.Color(0xB3, 0x5F, 0x00);  // #B35F00
    case 127: return keypadPixels.Color(0x00, 0x20, 0x00);  // #BBOY GREEN

    default: return keypadPixels.Color(0x1E, 0x1E, 0x1E);   // Off (default)
  }
}

// ============================================================================
// Core 1: USB Host for Trackpad
// ============================================================================

// Queue a report for Core 0 to send (lock-free single producer)
bool queueTrackpadReport(const uint8_t* data) {
  uint8_t nextIdx = (queueWriteIdx + 1) % TRACKPAD_REPORT_QUEUE_SIZE;
  if (nextIdx == queueReadIdx) {
    return false;  // Queue full, drop report
  }
  memcpy((void*)reportQueue[queueWriteIdx].data, data, 5);
  reportQueue[queueWriteIdx].valid = true;
  queueWriteIdx = nextIdx;
  return true;
}

void setup1() {
  delay(1000);  // Wait for Core 0 to initialize

  // Initialize queue
  for (int i = 0; i < TRACKPAD_REPORT_QUEUE_SIZE; i++) {
    reportQueue[i].valid = false;
  }

  pio_usb_configuration_t pio_cfg = PIO_USB_DEFAULT_CONFIG;
  pio_cfg.pin_dp = HOST_PIN_DP;
  pio_cfg.pinout = PIO_USB_PINOUT_DMDP;
  USBHost.configure_pio_usb(1, &pio_cfg);
  USBHost.begin(1);

  // Signal Core 0 instead of Serial.println (avoids potential mutex issues)
  flagCore1Ready = true;
}

void loop1() {
  USBHost.task();

  // Update heartbeat so Core 0 knows we're alive
  core1Heartbeat = millis();
}

// TinyUSB Host HID callbacks
// CRITICAL: NO Serial.println() here! It causes mutex deadlock with Core 0 USB
// See: https://github.com/adafruit/Adafruit_TinyUSB_Arduino/issues/238
void tuh_hid_mount_cb(uint8_t dev_addr, uint8_t instance, uint8_t const* desc_report, uint16_t desc_len) {
  // NO Serial here - causes deadlock!
  trackpadDevAddr = dev_addr;
  trackpadInstance = instance;
  trackpadConnected = true;
  lastTrackpadActivity = millis();
  flagTrackpadConnected = true;  // Signal Core 0 to print

  tuh_hid_set_protocol(dev_addr, instance, HID_PROTOCOL_REPORT);
  tuh_hid_receive_report(dev_addr, instance);
}

void tuh_hid_umount_cb(uint8_t dev_addr, uint8_t instance) {
  // NO Serial here - causes deadlock!
  trackpadConnected = false;
  trackpadDevAddr = 0;
  trackpadInstance = 0;
  flagTrackpadDisconnected = true;  // Signal Core 0 to print
}

// Trigger pinch key sequence (non-blocking, processed on Core 0)
void triggerPinchKey() {
  if (!pinchPending) {
    pinchPending = true;
    pinchState = 0;
    pinchStateTime = millis();
  }
}

void tuh_hid_report_received_cb(uint8_t dev_addr, uint8_t instance, uint8_t const* report, uint16_t len) {
  // Update activity timestamp
  lastTrackpadActivity = millis();

  // Validate report
  if (report == nullptr || len == 0) {
    tuh_hid_receive_report(dev_addr, instance);
    return;
  }

  if (len == 6 && report[0] == 0x06) {
    // Normal movement + scroll
    // Format: [ID=06] [buttons] [X] [Y] [V-scroll] [H-scroll]
    uint8_t report_out[5];
    report_out[0] = report[1];           // buttons
    report_out[1] = report[2];           // X
    report_out[2] = report[3];           // Y
    report_out[3] = report[4];           // vertical scroll
    report_out[4] = report[5];           // horizontal scroll (pan)

    // Queue for Core 0 to send (non-blocking)
    if (!queueTrackpadReport(report_out)) {
      // Queue full - this is rare, just drop the report
      // Could add a counter here for diagnostics
    }
  }
  else if (len == 4 && report[0] == 0x08) {
    // Pinch gesture - send Cmd+Shift+M for either direction
    // Format: [ID=08] [flags] [unused] [gesture_type]
    // flags: 0x08 = gesture active, 0x00 = idle
    // gesture_type: 0x56 = pinch out, 0x57 = pinch in
    static unsigned long lastPinchTime = 0;
    const unsigned long PINCH_RATE_LIMIT_MS = 500;  // Only send every 500ms

    uint8_t flags = report[1];
    uint8_t gestureType = report[3];

    if (flags & 0x08) {
      unsigned long now = millis();
      if (now - lastPinchTime >= PINCH_RATE_LIMIT_MS) {
        if (gestureType == 0x56 || gestureType == 0x57) {
          triggerPinchKey();  // Non-blocking, processed on Core 0
          lastPinchTime = now;
        }
      }
    }
  }

  // Request next report - check for errors
  if (!tuh_hid_receive_report(dev_addr, instance)) {
    // Failed to request next report - device may have disconnected
    // The umount callback will handle cleanup
  }
}
