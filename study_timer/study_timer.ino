/*
  STUDY TIMER  -  ESP32 + 1.3" I2C OLED + HW-504 joystick + buzzer

  Flow (all on the OLED, joystick only):
    1. Study length   (left/right, click = OK, down = stats)
    2. Break length   (left/right, click = OK, hold = back)
    3. Session goal   (left/right = number, up/down = unit, click = OK)
    4. 3-2-1 countdown with ticks, then the study timer
         click = pause / resume, hold = cancel
    5. Result: how many did you finish, then quality 1-3
    6. Score screen (completion + how far the plan was off), session saved
    7. Break timer, then back to step 1

  Every finished session is saved to flash (LittleFS) as one CSV line:
    epoch,study_min,goal,done,quality,unit_index
  Send 'd' over Serial (115200) to print the CSV, 'z' to delete it.

  Libraries to install (Library Manager): "U8g2" by olikraus.
  Board package: "esp32" by Espressif.  Board: "ESP32 Dev Module".
*/

#include <Wire.h>
#include <U8g2lib.h>
#include <Preferences.h>
#include <LittleFS.h>
#include <WiFi.h>
#include <time.h>

// Types must be declared before any function that uses them (Arduino auto-prototypes).
enum Input : uint8_t { IN_NONE, IN_LEFT, IN_RIGHT, IN_UP, IN_DOWN, IN_CLICK, IN_LONG };
struct Stats { int total; int todayN; int todayDonePct; int streak; int allDonePct; bool clock; };

// =====================================================
//  SETTINGS  (everything you might want to change)
// =====================================================

// ---- Pins ----
const int PIN_SDA    = 21;   // OLED SDA
const int PIN_SCL    = 22;   // OLED SCL
const int PIN_JOY_X  = 34;   // joystick VRx (input-only ADC1 pin)
const int PIN_JOY_Y  = 35;   // joystick VRy (input-only ADC1 pin)
const int PIN_JOY_SW = 32;   // joystick button
const int PIN_BUZZER = 25;   // buzzer +

// ---- OLED chip: 1 = SH1106 (most 1.3" modules), 0 = SSD1306 ----
// If the picture looks shifted by 2 pixels or has a noisy edge column, flip this.
#define OLED_IS_SH1106 1

// ---- Buzzer ----
const bool BUZZER_PASSIVE = false;   // true = passive (plays tones), false = active (plain beep)
const bool SOUND_ON       = true;

// ---- Joystick feel ----
const bool INVERT_X = false;   // flip if left/right feel backwards
const bool INVERT_Y = false;   // flip if up/down feel backwards
const int  JOY_THRESH        = 900;   // how far from centre counts as a push (of 4095)
const uint32_t REPEAT_DELAY_MS = 450; // hold time before auto-repeat starts
const uint32_t REPEAT_RATE_MS  = 130; // time between repeats
const uint32_t LONG_PRESS_MS   = 900; // hold the button this long for "back / cancel"
const uint32_t DEBOUNCE_MS     = 30;

// ---- Testing ----
// true = one "minute" lasts 3 seconds, so you can test the whole flow fast.
const bool TEST_MODE = false;
// true = print raw joystick values to Serial (to find the centre and the direction)
const bool DEBUG_JOY = false;

// ---- Options shown on screen ----
const int STUDY_OPTIONS[] = { 15, 20, 25, 30, 35, 40, 45, 50, 60 };
const int BREAK_OPTIONS[] = { 5, 6, 7, 10, 15 };
const char* UNITS[]       = { "pages", "problems", "cards", "tasks" };

// ---- Optional: WiFi only to get the date and time (needed for streak / today stats) ----
// Leave the SSID empty to skip. WiFi is switched off again right after the sync.
const char* WIFI_SSID = "";
const char* WIFI_PASS = "";
const long  TZ_OFFSET_SEC = 3 * 3600;   // Turkey = UTC+3

// ---- Storage ----
const char* CSV_PATH = "/sessions.csv";

// =====================================================
//  INTERNALS
// =====================================================

#if defined(ESP_ARDUINO_VERSION_MAJOR) && (ESP_ARDUINO_VERSION_MAJOR >= 3)
  #define LEDC_NEW_API 1
#else
  #define LEDC_NEW_API 0
#endif
const int BUZZ_CH = 0;   // only used by the old ESP32 core API

#if OLED_IS_SH1106
U8G2_SH1106_128X64_NONAME_F_HW_I2C u8g2(U8G2_R0, U8X8_PIN_NONE);
#else
U8G2_SSD1306_128X64_NONAME_F_HW_I2C u8g2(U8G2_R0, U8X8_PIN_NONE);
#endif

Preferences prefs;

const int N_STUDY = sizeof(STUDY_OPTIONS) / sizeof(STUDY_OPTIONS[0]);
const int N_BREAK = sizeof(BREAK_OPTIONS) / sizeof(BREAK_OPTIONS[0]);
const int N_UNITS = sizeof(UNITS) / sizeof(UNITS[0]);
const uint32_t MS_PER_MIN = TEST_MODE ? 3000UL : 60000UL;

// ---------- state machine ----------
enum State : uint8_t {
  S_SET_STUDY, S_SET_BREAK, S_SET_GOAL, S_COUNTDOWN, S_STUDY,
  S_RES_DONE, S_RES_QUAL, S_SCORE, S_BREAK, S_BREAK_OVER,
  S_STATS, S_CANCELLED
};
State state = S_SET_STUDY;
bool dirty = true;
uint32_t lastRender = 0;

// settings (remembered in flash)
int studyIdx = 2, breakIdx = 0, goalVal = 5, unitIdx = 0;

// current session
int sessionStudyMin = 25;
int doneVal = 0;
int quality = 2;

// timers
uint32_t phaseStart = 0, phaseDur = 0, pausedAt = 0;
bool paused = false;
uint32_t cdStart = 0, cancelAt = 0;
int lastCdNum = 99;

// joystick
int centerX = 2048, centerY = 2048;

// =====================================================
//  BUZZER (non-blocking note sequences)
// =====================================================
struct Note { uint16_t freq; uint16_t ms; };   // freq 0 = silence

const Note SEQ_CLICK[]     = { {2200, 20} };
const Note SEQ_TICK[]      = { {1300, 70} };
const Note SEQ_GO[]        = { {1900, 300} };
const Note SEQ_SAVED[]     = { {1500, 70}, {0, 40}, {2000, 90} };
const Note SEQ_STUDY_END[] = { {1500, 150}, {0, 70}, {1500, 150}, {0, 70}, {2100, 450} };
const Note SEQ_BREAK_END[] = { {1000, 200}, {0, 80}, {1400, 200}, {0, 80}, {1800, 300} };

const Note* seqPtr = nullptr;
uint8_t seqLen = 0, seqIdx = 0;
uint32_t seqEnd = 0;

void buzzerInit() {
  if (BUZZER_PASSIVE) {
#if LEDC_NEW_API
    ledcAttach(PIN_BUZZER, 2000, 8);
#else
    ledcSetup(BUZZ_CH, 2000, 8);
    ledcAttachPin(PIN_BUZZER, BUZZ_CH);
#endif
  } else {
    pinMode(PIN_BUZZER, OUTPUT);
    digitalWrite(PIN_BUZZER, LOW);
  }
}

void buzzerTone(uint16_t f) {
  if (!SOUND_ON) return;
  if (BUZZER_PASSIVE) {
#if LEDC_NEW_API
    ledcWriteTone(PIN_BUZZER, f);
#else
    ledcWriteTone(BUZZ_CH, f);
#endif
  } else {
    digitalWrite(PIN_BUZZER, f ? HIGH : LOW);
  }
}

void startNote() {
  if (seqIdx >= seqLen) { buzzerTone(0); seqPtr = nullptr; return; }
  Note n = seqPtr[seqIdx];
  buzzerTone(n.freq);
  seqEnd = millis() + n.ms;
}

void playSeq(const Note* s, uint8_t n) {
  seqPtr = s; seqLen = n; seqIdx = 0;
  startNote();
}
#define PLAY(seq) playSeq(seq, sizeof(seq) / sizeof(seq[0]))

void updateBuzzer() {
  if (!seqPtr) return;
  if ((int32_t)(millis() - seqEnd) >= 0) { seqIdx++; startNote(); }
}

void click() { PLAY(SEQ_CLICK); }

// =====================================================
//  JOYSTICK + BUTTON
// =====================================================

int readAxis(int pin) {
  long s = 0;
  for (int i = 0; i < 4; i++) s += analogRead(pin);
  return s / 4;
}

void calibrateJoystick() {
  long sx = 0, sy = 0;
  for (int i = 0; i < 40; i++) {
    sx += analogRead(PIN_JOY_X);
    sy += analogRead(PIN_JOY_Y);
    delay(5);
  }
  centerX = sx / 40;
  centerY = sy / 40;
  Serial.printf("Joystick centre: X=%d  Y=%d\n", centerX, centerY);
}

Input readDirection() {
  int dx = readAxis(PIN_JOY_X) - centerX;
  int dy = readAxis(PIN_JOY_Y) - centerY;
  if (INVERT_X) dx = -dx;
  if (INVERT_Y) dy = -dy;
  if (abs(dx) > JOY_THRESH && abs(dx) >= abs(dy)) return dx > 0 ? IN_RIGHT : IN_LEFT;
  if (abs(dy) > JOY_THRESH) return dy > 0 ? IN_DOWN : IN_UP;
  return IN_NONE;
}

Input lastDir = IN_NONE;
uint32_t dirSince = 0, lastRepeat = 0;

Input pollDirection() {
  Input d = readDirection();
  uint32_t now = millis();
  if (d == IN_NONE) { lastDir = IN_NONE; return IN_NONE; }
  if (d != lastDir) { lastDir = d; dirSince = now; lastRepeat = now; return d; }
  if (now - dirSince > REPEAT_DELAY_MS && now - lastRepeat > REPEAT_RATE_MS) {
    lastRepeat = now;
    return d;
  }
  return IN_NONE;
}

bool btnDown = false, longFired = false;
uint32_t btnPressT = 0, btnChangeT = 0;

Input pollButton() {
  bool pressed = (digitalRead(PIN_JOY_SW) == LOW);
  uint32_t now = millis();
  if (pressed && !btnDown && now - btnChangeT > DEBOUNCE_MS) {
    btnDown = true; longFired = false; btnPressT = now; btnChangeT = now;
  } else if (pressed && btnDown && !longFired && now - btnPressT >= LONG_PRESS_MS) {
    longFired = true;
    return IN_LONG;
  } else if (!pressed && btnDown && now - btnChangeT > DEBOUNCE_MS) {
    btnDown = false; btnChangeT = now;
    if (!longFired) return IN_CLICK;
  }
  return IN_NONE;
}

Input readInput() {
  Input b = pollButton();
  if (b != IN_NONE) return b;
  return pollDirection();
}

void debugJoystick() {
  if (!DEBUG_JOY) return;
  static uint32_t t = 0;
  if (millis() - t < 200) return;
  t = millis();
  Serial.printf("X=%d Y=%d SW=%d\n", analogRead(PIN_JOY_X), analogRead(PIN_JOY_Y), digitalRead(PIN_JOY_SW));
}

// =====================================================
//  CLOCK (optional, only for dates)
// =====================================================
bool clockOk() { return time(nullptr) > 1700000000L; }

void showMessage(const char* a, const char* b);

bool syncClock() {
  if (strlen(WIFI_SSID) == 0) return false;
  showMessage("Syncing clock", "WiFi...");
  WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_SSID, WIFI_PASS);
  uint32_t t0 = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - t0 < 10000) delay(200);
  if (WiFi.status() == WL_CONNECTED) {
    configTime(0, 0, "pool.ntp.org", "time.google.com");
    t0 = millis();
    while (!clockOk() && millis() - t0 < 6000) delay(200);
  }
  WiFi.disconnect(true);
  WiFi.mode(WIFI_OFF);
  return clockOk();
}

// =====================================================
//  SAVING + STATS
// =====================================================
void saveSession() {
  long ep = clockOk() ? (long)time(nullptr) : 0;
  File f = LittleFS.open(CSV_PATH, "a");
  if (!f) { Serial.println("Could not save the session."); return; }
  f.printf("%ld,%d,%d,%d,%d,%d\n", ep, sessionStudyMin, goalVal, doneVal, quality, unitIdx);
  f.close();
}

Stats stats = {0, 0, 0, 0, 0, false};

Stats computeStats() {
  Stats s = {0, 0, 0, 0, 0, false};
  s.clock = clockOk();
  long today = s.clock ? ((long)time(nullptr) + TZ_OFFSET_SEC) / 86400L : -1;
  File f = LittleFS.open(CSV_PATH, "r");
  if (!f) return s;
  long prevDay = -10, sumAll = 0, sumToday = 0;
  int streak = 0;
  while (f.available()) {
    String line = f.readStringUntil('\n');
    long ep; int sm, g, d, q, u;
    if (sscanf(line.c_str(), "%ld,%d,%d,%d,%d,%d", &ep, &sm, &g, &d, &q, &u) != 6) continue;
    int pct = (g > 0) ? constrain(d * 100 / g, 0, 100) : 0;
    s.total++;
    sumAll += pct;
    if (ep > 1700000000L) {
      long day = (ep + TZ_OFFSET_SEC) / 86400L;
      if (day != prevDay) {
        if (day == prevDay + 1) streak++; else streak = 1;
        prevDay = day;
      }
      if (day == today) { s.todayN++; sumToday += pct; }
    }
  }
  f.close();
  s.allDonePct   = s.total  ? (int)(sumAll / s.total)    : 0;
  s.todayDonePct = s.todayN ? (int)(sumToday / s.todayN) : 0;
  s.streak = (s.clock && prevDay > 0 && today - prevDay <= 1) ? streak : 0;
  return s;
}

void handleSerial() {
  while (Serial.available()) {
    char c = Serial.read();
    if (c == 'd') {
      Serial.println("epoch,study_min,goal,done,quality,unit_index");
      File f = LittleFS.open(CSV_PATH, "r");
      if (f) { while (f.available()) Serial.write(f.read()); f.close(); }
      Serial.println("-- end --");
    } else if (c == 'z') {
      LittleFS.remove(CSV_PATH);
      Serial.println("Sessions file deleted.");
    }
  }
}

// =====================================================
//  DRAWING HELPERS
// =====================================================
void drawCentered(const char* s, int y) {
  int w = u8g2.getStrWidth(s);
  u8g2.drawStr((128 - w) / 2, y, s);
}

void drawTitle(const char* t) {
  u8g2.setDrawColor(1);
  u8g2.drawBox(0, 0, 128, 13);
  u8g2.setDrawColor(0);
  u8g2.setFont(u8g2_font_helvB08_tr);
  drawCentered(t, 10);
  u8g2.setDrawColor(1);
}

void drawHint(const char* s) {
  u8g2.setFont(u8g2_font_5x7_tr);
  drawCentered(s, 63);
}

void showMessage(const char* a, const char* b) {
  u8g2.clearBuffer();
  u8g2.setFont(u8g2_font_helvB10_tr);
  drawCentered(a, 28);
  u8g2.setFont(u8g2_font_6x10_tr);
  drawCentered(b, 46);
  u8g2.sendBuffer();
}

// Big value in the middle with a small unit next to it and arrows on both sides.
void drawValueScreen(const char* title, const char* big, const char* unit, const char* hint) {
  u8g2.clearBuffer();
  drawTitle(title);
  u8g2.setFont(u8g2_font_logisoso28_tr);
  int bw = u8g2.getStrWidth(big);
  u8g2.setFont(u8g2_font_helvB10_tr);
  int uw = unit[0] ? u8g2.getStrWidth(unit) : 0;
  int total = bw + (uw ? 6 + uw : 0);
  int x = (128 - total) / 2;
  u8g2.setFont(u8g2_font_logisoso28_tr);
  u8g2.drawStr(x, 52, big);
  if (uw) {
    u8g2.setFont(u8g2_font_helvB10_tr);
    u8g2.drawStr(x + bw + 6, 52, unit);
  }
  u8g2.drawTriangle(3, 38, 9, 33, 9, 43);
  u8g2.drawTriangle(124, 38, 118, 33, 118, 43);
  drawHint(hint);
}

// =====================================================
//  SESSION TIMER MATH
// =====================================================
uint32_t elapsedMs() {
  uint32_t now = paused ? pausedAt : millis();
  return now - phaseStart;
}
uint32_t remainingMs() {
  uint32_t e = elapsedMs();
  return e >= phaseDur ? 0 : phaseDur - e;
}

void drawTimerScreen(const char* label, bool showGoal) {
  uint32_t rem = remainingMs();
  int secs = (rem + 999) / 1000;
  char t[8];
  snprintf(t, sizeof t, "%02d:%02d", secs / 60, secs % 60);

  u8g2.clearBuffer();
  u8g2.setFont(u8g2_font_helvB08_tr);
  u8g2.drawStr(2, 10, label);
  if (showGoal) {
    char g[28];
    snprintf(g, sizeof g, "goal: %d %s", goalVal, UNITS[unitIdx]);
    u8g2.drawStr(126 - u8g2.getStrWidth(g), 10, g);
  }
  u8g2.setFont(u8g2_font_logisoso28_tr);
  drawCentered(t, 44);

  int w = 0;
  if (phaseDur > 0) w = (int)((uint64_t)(phaseDur - rem) * 124 / phaseDur);
  w = constrain(w, 0, 124);
  u8g2.drawFrame(0, 49, 128, 8);
  u8g2.drawBox(2, 51, w, 4);
  drawHint(showGoal ? "click=pause  hold=cancel" : "click=skip  hold=back");
}

// =====================================================
//  RENDER (one function per screen)
// =====================================================
void render() {
  char buf[24];
  switch (state) {

    case S_SET_STUDY:
      snprintf(buf, sizeof buf, "%d", STUDY_OPTIONS[studyIdx]);
      drawValueScreen("STUDY LENGTH", buf, "min", "click=OK  down=stats");
      break;

    case S_SET_BREAK:
      snprintf(buf, sizeof buf, "%d", BREAK_OPTIONS[breakIdx]);
      drawValueScreen("BREAK LENGTH", buf, "min", "click=OK  hold=back");
      break;

    case S_SET_GOAL:
      snprintf(buf, sizeof buf, "%d", goalVal);
      drawValueScreen("SESSION GOAL", buf, UNITS[unitIdx], "L/R: goal  U/D: unit");
      break;

    case S_COUNTDOWN: {
      int n = 3 - (int)((millis() - cdStart) / 1000);
      if (n < 1) n = 1;
      snprintf(buf, sizeof buf, "%d", n);
      u8g2.clearBuffer();
      drawTitle("GET READY");
      u8g2.setFont(u8g2_font_logisoso28_tr);
      drawCentered(buf, 52);
      break;
    }

    case S_STUDY:
      drawTimerScreen(paused ? "PAUSED" : "STUDY", true);
      break;

    case S_RES_DONE:
      snprintf(buf, sizeof buf, "%d", doneVal);
      drawValueScreen("RESULT: DONE", buf, UNITS[unitIdx], "L/R: +-1   U/D: +-5");
      break;

    case S_RES_QUAL: {
      const char* q = (quality == 1) ? "skimmed" : (quality == 2) ? "okay" : "deep";
      snprintf(buf, sizeof buf, "%d", quality);
      drawValueScreen("QUALITY", buf, q, "L/R: choose  click=OK");
      break;
    }

    case S_SCORE: {
      int comp = (goalVal > 0) ? (doneVal * 100 / goalVal) : 0;
      int off  = (goalVal > 0) ? (abs(doneVal - goalVal) * 100 / goalVal) : 0;
      u8g2.clearBuffer();
      drawTitle("SESSION SAVED");
      u8g2.setFont(u8g2_font_helvB10_tr);
      snprintf(buf, sizeof buf, "%d of %d %s", doneVal, goalVal, UNITS[unitIdx]);
      drawCentered(buf, 28);
      u8g2.setFont(u8g2_font_helvB12_tr);
      snprintf(buf, sizeof buf, "Done %d%%", comp);
      drawCentered(buf, 43);
      u8g2.setFont(u8g2_font_6x10_tr);
      if (doneVal > goalVal)      snprintf(buf, sizeof buf, "Beat plan by %d%%", off);
      else if (doneVal < goalVal) snprintf(buf, sizeof buf, "Short of plan by %d%%", off);
      else                        snprintf(buf, sizeof buf, "Right on plan");
      drawCentered(buf, 54);
      drawHint("click=break  hold=skip");
      break;
    }

    case S_BREAK:
      drawTimerScreen("BREAK", false);
      break;

    case S_BREAK_OVER:
      u8g2.clearBuffer();
      drawTitle("BREAK OVER");
      u8g2.setFont(u8g2_font_helvB12_tr);
      drawCentered("Ready for the", 34);
      drawCentered("next session?", 50);
      drawHint("click = continue");
      break;

    case S_STATS: {
      u8g2.clearBuffer();
      drawTitle("STATS");
      u8g2.setFont(u8g2_font_6x10_tr);
      if (stats.clock) {
        snprintf(buf, sizeof buf, "Today: %d sessions", stats.todayN);
        u8g2.drawStr(4, 26, buf);
        snprintf(buf, sizeof buf, "Today done: %d%%", stats.todayDonePct);
        u8g2.drawStr(4, 38, buf);
        snprintf(buf, sizeof buf, "Streak: %d days", stats.streak);
        u8g2.drawStr(4, 50, buf);
      } else {
        u8g2.drawStr(4, 26, "No clock: set WiFi");
        u8g2.drawStr(4, 38, "in the code for");
        u8g2.drawStr(4, 50, "today + streak");
      }
      snprintf(buf, sizeof buf, "All: %d, avg %d%%", stats.total, stats.allDonePct);
      u8g2.drawStr(4, 62, buf);
      break;
    }

    case S_CANCELLED:
      u8g2.clearBuffer();
      u8g2.setFont(u8g2_font_helvB12_tr);
      drawCentered("Cancelled", 36);
      break;
  }
  u8g2.sendBuffer();
}

// =====================================================
//  STATE CHANGES
// =====================================================
void enter(State s) {
  state = s;
  dirty = true;
  uint32_t now = millis();
  switch (s) {
    case S_COUNTDOWN:
      sessionStudyMin = STUDY_OPTIONS[studyIdx];
      cdStart = now;
      lastCdNum = 99;
      break;
    case S_STUDY:
      phaseStart = now;
      phaseDur = (uint32_t)sessionStudyMin * MS_PER_MIN;
      paused = false;
      break;
    case S_BREAK:
      phaseStart = now;
      phaseDur = (uint32_t)BREAK_OPTIONS[breakIdx] * MS_PER_MIN;
      paused = false;
      break;
    case S_RES_DONE:
      doneVal = goalVal;
      break;
    case S_RES_QUAL:
      quality = 2;
      break;
    case S_STATS:
      stats = computeStats();
      break;
    case S_CANCELLED:
      cancelAt = now;
      break;
    default:
      break;
  }
}

void loadPrefs() {
  prefs.begin("studytimer", false);
  studyIdx = constrain((int)prefs.getUChar("study", 2), 0, N_STUDY - 1);
  breakIdx = constrain((int)prefs.getUChar("brk", 0), 0, N_BREAK - 1);
  goalVal  = constrain((int)prefs.getUChar("goal", 5), 1, 99);
  unitIdx  = constrain((int)prefs.getUChar("unit", 0), 0, N_UNITS - 1);
}

// =====================================================
//  SETUP + LOOP
// =====================================================
void setup() {
  Serial.begin(115200);
  pinMode(PIN_JOY_SW, INPUT_PULLUP);
  analogReadResolution(12);
  buzzerInit();

  Wire.begin(PIN_SDA, PIN_SCL);
  u8g2.begin();
  u8g2.setBusClock(400000);

  showMessage("STUDY TIMER", "starting...");
  delay(700);

  showMessage("Joystick", "don't touch it");
  delay(500);
  calibrateJoystick();

  if (!LittleFS.begin(true)) Serial.println("LittleFS failed to start.");
  loadPrefs();

  bool ok = syncClock();
  Serial.println(ok ? "Clock synced." : "No clock (dates will not be saved).");

  PLAY(SEQ_SAVED);
  enter(S_SET_STUDY);
}

void loop() {
  updateBuzzer();
  handleSerial();
  debugJoystick();

  Input in = readInput();
  uint32_t now = millis();

  switch (state) {

    case S_SET_STUDY:
      if (in == IN_RIGHT)      { studyIdx = (studyIdx + 1) % N_STUDY; dirty = true; }
      else if (in == IN_LEFT)  { studyIdx = (studyIdx + N_STUDY - 1) % N_STUDY; dirty = true; }
      else if (in == IN_DOWN)  { click(); enter(S_STATS); }
      else if (in == IN_CLICK) { click(); prefs.putUChar("study", studyIdx); enter(S_SET_BREAK); }
      break;

    case S_SET_BREAK:
      if (in == IN_RIGHT)      { breakIdx = (breakIdx + 1) % N_BREAK; dirty = true; }
      else if (in == IN_LEFT)  { breakIdx = (breakIdx + N_BREAK - 1) % N_BREAK; dirty = true; }
      else if (in == IN_CLICK) { click(); prefs.putUChar("brk", breakIdx); enter(S_SET_GOAL); }
      else if (in == IN_LONG)  { click(); enter(S_SET_STUDY); }
      break;

    case S_SET_GOAL:
      if (in == IN_RIGHT)      { goalVal = constrain(goalVal + 1, 1, 99); dirty = true; }
      else if (in == IN_LEFT)  { goalVal = constrain(goalVal - 1, 1, 99); dirty = true; }
      else if (in == IN_DOWN)  { unitIdx = (unitIdx + 1) % N_UNITS; dirty = true; }
      else if (in == IN_UP)    { unitIdx = (unitIdx + N_UNITS - 1) % N_UNITS; dirty = true; }
      else if (in == IN_CLICK) {
        click();
        prefs.putUChar("goal", goalVal);
        prefs.putUChar("unit", unitIdx);
        enter(S_COUNTDOWN);
      }
      else if (in == IN_LONG)  { click(); enter(S_SET_BREAK); }
      break;

    case S_COUNTDOWN: {
      int n = 3 - (int)((now - cdStart) / 1000);
      if (in == IN_LONG) { enter(S_CANCELLED); break; }
      if (n != lastCdNum) {
        lastCdNum = n;
        dirty = true;
        if (n > 0) {
          PLAY(SEQ_TICK);
        } else {
          PLAY(SEQ_GO);
          enter(S_STUDY);
        }
      }
      break;
    }

    case S_STUDY:
      if (in == IN_LONG) { enter(S_CANCELLED); break; }
      if (in == IN_CLICK) {
        click();
        if (!paused) { paused = true; pausedAt = now; }
        else         { phaseStart += now - pausedAt; paused = false; }
        dirty = true;
      }
      if (!paused && elapsedMs() >= phaseDur) {
        PLAY(SEQ_STUDY_END);
        enter(S_RES_DONE);
      } else if (now - lastRender > 250) {
        dirty = true;
      }
      break;

    case S_RES_DONE:
      if (in == IN_RIGHT)      { doneVal = constrain(doneVal + 1, 0, 99); dirty = true; }
      else if (in == IN_LEFT)  { doneVal = constrain(doneVal - 1, 0, 99); dirty = true; }
      else if (in == IN_UP)    { doneVal = constrain(doneVal + 5, 0, 99); dirty = true; }
      else if (in == IN_DOWN)  { doneVal = constrain(doneVal - 5, 0, 99); dirty = true; }
      else if (in == IN_CLICK) { click(); enter(S_RES_QUAL); }
      break;

    case S_RES_QUAL:
      if (in == IN_RIGHT)      { quality = constrain(quality + 1, 1, 3); dirty = true; }
      else if (in == IN_LEFT)  { quality = constrain(quality - 1, 1, 3); dirty = true; }
      else if (in == IN_CLICK) { saveSession(); PLAY(SEQ_SAVED); enter(S_SCORE); }
      break;

    case S_SCORE:
      if (in == IN_CLICK)     { click(); enter(S_BREAK); }
      else if (in == IN_LONG) { click(); enter(S_SET_STUDY); }
      break;

    case S_BREAK:
      if (in == IN_CLICK || in == IN_LONG) { click(); enter(S_SET_STUDY); break; }
      if (elapsedMs() >= phaseDur) {
        PLAY(SEQ_BREAK_END);
        enter(S_BREAK_OVER);
      } else if (now - lastRender > 250) {
        dirty = true;
      }
      break;

    case S_BREAK_OVER:
      if (in == IN_CLICK || in == IN_LONG) { click(); enter(S_SET_STUDY); }
      break;

    case S_STATS:
      if (in == IN_CLICK || in == IN_LONG || in == IN_UP) { click(); enter(S_SET_STUDY); }
      break;

    case S_CANCELLED:
      if (now - cancelAt > 1200) enter(S_SET_STUDY);
      break;
  }

  if (dirty) {
    render();
    dirty = false;
    lastRender = now;
  }
}
