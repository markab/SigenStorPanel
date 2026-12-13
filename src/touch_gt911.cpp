// GT911 capacitive touch over the shared I2C bus, wired to LVGL.
//
// The contract is touch.h, shared with SigenStorPuck. NOT YET SEEN ON HARDWARE:
// the address and the mirroring are the things to confirm in Phase 1.

#include "touch.h"

#include <Arduino.h>
#include <TouchDrv.hpp>
#include <Wire.h>
#include <math.h>

#include "board_config.h"
#include "display.h"

namespace {

TouchDrvGT911 s_touch;
uint8_t s_address = 0;

lv_indev_drv_t s_indev_drv;
lv_point_t s_last_point = {PUCK_LCD_WIDTH / 2, PUCK_LCD_HEIGHT / 2};
bool s_pressed = false;
// The touch that woke a dark panel, held back from LVGL until the finger lifts.
bool s_waking = false;
uint8_t s_rotation = 0;
// Cosine and sine of the *negative* fine angle, so the transform is the inverse of
// the one applied to the display. Precomputed: this runs on every touch report.
float s_fine_cos = 1.0f;
float s_fine_sin = 0.0f;
bool s_fine_active = false;

const char* i2c_device_name(uint8_t address) {
  switch (address) {
    case PUCK_TOUCH_ADDR_PRIMARY:
      return "GT911 touch";
    case PUCK_TOUCH_ADDR_ALT:
      return "GT911 touch (alternate address)";
    default:
      return "unrecognised";
  }
}

bool i2c_responds(uint8_t address) {
  Wire.beginTransmission(address);
  return Wire.endTransmission() == 0;
}

// The GT911 is silent on the bus until reset is released, so a scan before this
// reports no touch at all. Its address is latched from INT's level as reset
// rises: INT low gives 0x5D. Idempotent; SensorLib resets it again in begin().
void ensure_reset_released() {
  static bool done = false;
  if (done) {
    return;
  }
  pinMode(PUCK_TOUCH_INT, OUTPUT);
  digitalWrite(PUCK_TOUCH_INT, LOW);
  pinMode(PUCK_TOUCH_RST, OUTPUT);
  digitalWrite(PUCK_TOUCH_RST, LOW);
  delay(20);
  digitalWrite(PUCK_TOUCH_RST, HIGH);
  delay(10);
  pinMode(PUCK_TOUCH_INT, INPUT);
  delay(50);
  done = true;
}

void indev_read_cb(lv_indev_drv_t* /*drv*/, lv_indev_data_t* data) {
  const TouchPoints& points = s_touch.getTouchPoints();

  // A touch on a dark panel turns the backlight on and does nothing else: the
  // person touching cannot see what is under their finger, so it must not press a
  // button or swipe to another screen. The whole touch is held back, up to the
  // lift, and reported as no touch at all. Telling LVGL there was activity starts
  // the same inactivity clock that the idle dim and the overnight schedule read,
  // so the panel goes dark again once it has been left alone (main.cpp).
  if (points.hasPoints() && display_asleep()) {
    display_set_sleep(false);
    lv_disp_trig_activity(nullptr);
    s_waking = true;
  }
  if (s_waking) {
    s_waking = points.hasPoints();
    s_pressed = false;
    data->point = s_last_point;
    data->state = LV_INDEV_STATE_RELEASED;
    return;
  }

  if (points.hasPoints()) {
    const TouchPoint& point = points.getPoint(0);

    // Only the mounting correction belongs here. LVGL rotates pointer coordinates
    // itself from disp->driver->rotated (lv_indev.c).
    lv_coord_t x = static_cast<lv_coord_t>(point.x);
    lv_coord_t y = static_cast<lv_coord_t>(point.y);
    if (PUCK_TOUCH_MIRROR_X) {
      x = PUCK_LCD_WIDTH - 1 - x;
    }
    if (PUCK_TOUCH_MIRROR_Y) {
      y = PUCK_LCD_HEIGHT - 1 - y;
    }

    // Undo the fine rotation about the centre of the panel.
    if (s_fine_active) {
      const float cx = PUCK_LCD_WIDTH / 2.0f;
      const float cy = PUCK_LCD_HEIGHT / 2.0f;
      const float ox = x - cx;
      const float oy = y - cy;
      x = static_cast<lv_coord_t>(lroundf(cx + ox * s_fine_cos - oy * s_fine_sin));
      y = static_cast<lv_coord_t>(lroundf(cy + ox * s_fine_sin + oy * s_fine_cos));
    }

    s_last_point.x = x;
    s_last_point.y = y;
    s_pressed = true;
  } else {
    s_pressed = false;
  }

  // LVGL wants the last known position on release too, not a jump to 0,0.
  data->point = s_last_point;
  data->state = s_pressed ? LV_INDEV_STATE_PRESSED : LV_INDEV_STATE_RELEASED;
}

}  // namespace

uint8_t touch_scan_i2c() {
  ensure_reset_released();

  uint8_t found = 0;
  Serial.printf("[i2c] scanning SDA=%d SCL=%d\n", PUCK_I2C_SDA, PUCK_I2C_SCL);
  for (uint8_t address = 0x08; address < 0x78; ++address) {
    if (i2c_responds(address)) {
      Serial.printf("[i2c]   0x%02X  %s\n", address, i2c_device_name(address));
      ++found;
    }
  }
  if (found == 0) {
    Serial.println("[i2c]   nothing responded — check the bus pins");
  }
  return found;
}

bool touch_begin() {
  ensure_reset_released();

  const uint8_t candidates[] = {PUCK_TOUCH_ADDR_PRIMARY, PUCK_TOUCH_ADDR_ALT};
  s_touch.setPins(PUCK_TOUCH_RST, PUCK_TOUCH_INT);

  for (uint8_t address : candidates) {
    if (!i2c_responds(address)) {
      continue;
    }
    // No pins passed: main() already called Wire.begin(), and handing SensorLib
    // the pins again makes it call Wire.setPins() on a live bus.
    if (!s_touch.begin(Wire, address)) {
      Serial.printf("[touch] 0x%02X answered the bus but would not initialise\n", address);
      continue;
    }
    s_address = address;
    break;
  }

  if (s_address == 0) {
    Serial.printf("[touch] no GT911 found at 0x%02X or 0x%02X — display only\n",
                  PUCK_TOUCH_ADDR_PRIMARY, PUCK_TOUCH_ADDR_ALT);
    return false;
  }

  s_touch.setMaxCoordinates(PUCK_LCD_WIDTH, PUCK_LCD_HEIGHT);
  // Mirroring is applied in indev_read_cb from the board profile instead.
  s_touch.setMirrorXY(false, false);

  lv_indev_drv_init(&s_indev_drv);
  s_indev_drv.type = LV_INDEV_TYPE_POINTER;
  s_indev_drv.read_cb = indev_read_cb;
  lv_indev_drv_register(&s_indev_drv);

  Serial.printf("[touch] %s at 0x%02X, %u points\n", s_touch.getModelName(), s_address,
                static_cast<unsigned>(s_touch.getSupportTouchPoint()));
  return true;
}

uint8_t touch_address() {
  return s_address;
}

bool touch_pressed(lv_point_t* point) {
  if (point != nullptr) {
    *point = s_last_point;
  }
  return s_pressed;
}

void touch_set_orientation(uint8_t rotation) {
  s_rotation = rotation & 0x03;
}

void touch_set_fine_rotation(int16_t tenths_of_a_degree) {
  s_fine_active = tenths_of_a_degree != 0;
  const float radians = -static_cast<float>(tenths_of_a_degree) / 10.0f * 3.14159265f / 180.0f;
  s_fine_cos = cosf(radians);
  s_fine_sin = sinf(radians);
}
