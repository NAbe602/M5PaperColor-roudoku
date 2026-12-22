// Roudoku Player v1 for M5Paper Color (PaperColor C151)
// Tales/fables shelf: cover jacket on EPD, WAV streaming from microSD,
// 3-button control, LED status, "noticed spot" marks to SD.
//
// Button scheme (agreed 2026-12-19, mark chord added 2026-12-22):
//   Top click        : play / pause
//   Up / Down        : volume up / down
//   Top+Up           : +30s (hold to repeat)
//   Top+Down         : -15s (hold to repeat)
//   Top long press   : next work
//   Top double click : previous work
//   Up+Down (playing): record a "noticed spot" mark
//   Up+Down (paused) : show the text page around the current position
// Top is judged on release; a 400ms window distinguishes double click.
// Volume steps are deferred up to 300ms so the first button of a chord
// (Up+Down, Top+Up/Down) does not also change the volume.
//
// Physical layout (confirmed 2026-12-22): the top button is BtnC
// (M5Stack factory-firmware guide), the left-side upper button is BtnA
// (it lit the green "playing" LED under the v1.6 mapping, where BtnA was
// play/pause), and the left-side lower button is therefore BtnB.

#include <M5Unified.h>
#include <M5PM1.h>
#include <Adafruit_NeoPixel.h>
#include <SPI.h>
#include <SD.h>

static auto& BtnTop  = M5.BtnC;   // top button: play/pause etc.
static auto& BtnUp   = M5.BtnA;   // left side, upper: volume up
static auto& BtnDown = M5.BtnB;   // left side, lower: volume down

// ---- shelf -------------------------------------------------------------
// Loaded from /roudoku/shelf.txt ("id<TAB>title" per line) so works can
// be added on the PC without rebuilding the firmware. Falls back to the
// built-in five when the file is missing.
struct Track { char id[16]; char title[64]; };
static Track kTracks[64] = {
    {"gon",      "Gon-gitsune"},
    {"kitakaze", "Kitakaze to Taiyo"},
    {"budo",     "Kitsune to Budo"},
    {"inu",      "Niku wo kuwaeta Inu"},
    {"jugemu",   "Jugemu (sawari)"},
};
static int kTrackCount = 5;

static constexpr uint32_t kSampleRate = 22050;   // WAV: mono 16bit
static constexpr size_t   kChunkSamples = 16384;  // ~0.74s per chunk

// ---- globals -----------------------------------------------------------
static M5PM1 pm1;
static Adafruit_NeoPixel leds(2, 21, NEO_GRB + NEO_KHZ800);

static int      g_track = 0;
static File     g_file;
static uint32_t g_dataOffset = 44;    // WAV data chunk start
static uint32_t g_dataBytes  = 0;     // WAV data chunk size
static uint32_t g_fedBytes   = 0;     // bytes handed to the speaker
static bool     g_playing    = false;
static bool     g_sdOk       = false;
static uint8_t  g_volume     = 180;
static int16_t* g_buf[4]     = {nullptr, nullptr, nullptr, nullptr};
static int      g_bufIdx     = 0;
static uint32_t g_lastSaveMs = 0;
static uint32_t g_pausedSinceMs = 0;  // for auto shutdown

// "Noticed spot" marks are queued in RAM while playing and flushed to
// marks.txt inside saveState() (pause / seek / track change), where the
// WAV is already closed and the card remounted. Opening marks.txt for
// append while the WAV is open failed silently in earlier versions
// (same failure as the old log.txt appends), and a remount mid-playback
// would cause an audible gap. Trade-off: marks queued since the last
// pause are lost if power is cut without pausing first.
struct Mark { int track; uint32_t sec; };
static Mark g_marks[32];
static int  g_markCount = 0;

static uint32_t positionSec() {
  return (g_fedBytes / 2) / kSampleRate;
}
static uint32_t durationSec() {
  return (g_dataBytes / 2) / kSampleRate;
}

static void setLed(uint8_t r, uint8_t g, uint8_t b) {
  leds.setBrightness(48);
  leds.setPixelColor(0, leds.Color(r, g, b));
  leds.setPixelColor(1, leds.Color(r, g, b));
  leds.show();
}
static void ledForState() {
  if (g_playing) setLed(0, 180, 60);        // green: playing
  else           setLed(0, 60, 200);        // blue: paused
}

// ---- SD ----------------------------------------------------------------
static bool mountSD() {
  if (pm1.begin(&M5.In_I2C, M5PM1_DEFAULT_ADDR, M5PM1_I2C_FREQ_100K) != M5PM1_OK)
    return false;
  pm1.setLdoEnable(true);                              // L3B rail on
  pm1.pinMode(M5PM1_GPIO_NUM_0, OUTPUT);
  pm1.digitalWrite(M5PM1_GPIO_NUM_0, HIGH);            // PY_EPD_EN
  pm1.pinMode(M5PM1_GPIO_NUM_4, OUTPUT);
  pm1.digitalWrite(M5PM1_GPIO_NUM_4, HIGH);            // PY_SD_DET_EN
  pm1.pinMode(M5PM1_GPIO_NUM_3, OUTPUT);
  // Power-cycle the card: after an EPD refresh the card stops answering
  // (sdCommand Card Failed), and only a power cycle revives it.
  pm1.digitalWrite(M5PM1_GPIO_NUM_3, LOW);             // PY_SD_PWR_EN off
  delay(100);
  pm1.digitalWrite(M5PM1_GPIO_NUM_3, HIGH);            // PY_SD_PWR_EN on
  delay(100);
  pm1.pinMode(M5PM1_GPIO_NUM_1, INPUT_PULLUP);         // CARD_DEC
  if (pm1.digitalRead(M5PM1_GPIO_NUM_1) != LOW) {
    Serial.println("SD: no card inserted");
    return false;
  }
  SPI.begin(15, 14, 13, 47);                           // SCK MISO MOSI CS
  if (!SD.begin(47, SPI, 20000000)) {  // 20MHz (v1.18)
    Serial.println("SD: init failed");
    return false;
  }
  return true;
}

// The EPD shares the SPI bus; after a display refresh the bus settings
// no longer suit the SD card, and later file opens fail silently.
// Re-initialise the bus + card before opening files.
static bool remountSD() {
  SD.end();
  delay(10);
  return mountSD();   // full power-pin sequence again, not just SPI
}

static bool openTrack(int idx, uint32_t startSec);  // forward

// ---- state file (resume position + volume) ------------------------------
static void saveState() {
  if (!g_sdOk) return;
  bool wasOpen = (bool)g_file;
  uint32_t sec = positionSec();
  if (wasOpen) g_file.close();
  remountSD();
  File f = SD.open("/roudoku/state.txt", FILE_WRITE);
  if (f) {
    f.printf("%d %u %u\n", g_track, sec, g_volume);
    f.close();
  }
  if (g_markCount > 0) {
    File mf = SD.open("/roudoku/marks.txt", FILE_APPEND);
    if (mf) {
      for (int i = 0; i < g_markCount; i++)
        mf.printf("%s %u\n", kTracks[g_marks[i].track].id, g_marks[i].sec);
      mf.close();
      g_markCount = 0;
    }
  }
  if (wasOpen) openTrack(g_track, sec);
  g_lastSaveMs = millis();
}
static bool loadState(int& track, uint32_t& sec) {
  track = 0; sec = 0;
  if (!g_sdOk) return false;
  File f = SD.open("/roudoku/state.txt", FILE_READ);
  if (!f) return false;
  String s = f.readString();
  f.close();
  int t = 0; unsigned p = 0, v = 0;
  if (sscanf(s.c_str(), "%d %u %u", &t, &p, &v) >= 2) {
    if (t >= 0 && t < kTrackCount) { track = t; sec = p; }
    if (v > 0 && v <= 255) g_volume = (uint8_t)v;
  }
  return true;
}

// ---- track open / seek ---------------------------------------------------
static bool openTrack(int idx, uint32_t startSec) {
  if (g_file) g_file.close();
  remountSD();
  g_track = (idx + kTrackCount) % kTrackCount;
  char path[64];
  snprintf(path, sizeof(path), "/roudoku/%s.wav", kTracks[g_track].id);
  g_file = SD.open(path, FILE_READ);
  if (!g_file) {
    Serial.printf("open failed: %s\n", path);
    return false;
  }
  // locate the WAV "data" chunk
  uint8_t hdr[256];
  size_t n = g_file.read(hdr, sizeof(hdr));
  g_dataOffset = 44;
  g_dataBytes = (uint32_t)g_file.size() - 44;
  for (size_t i = 0; i + 8 <= n; i++) {
    if (memcmp(hdr + i, "data", 4) == 0) {
      g_dataOffset = i + 8;
      g_dataBytes = hdr[i + 4] | (hdr[i + 5] << 8) |
                    (hdr[i + 6] << 16) | ((uint32_t)hdr[i + 7] << 24);
      break;
    }
  }
  uint32_t bytePos = startSec * kSampleRate * 2;
  if (bytePos >= g_dataBytes) bytePos = 0;
  g_fedBytes = bytePos;
  g_file.seek(g_dataOffset + bytePos);
  Serial.printf("track %s start %us / %us\n",
                kTracks[g_track].id, positionSec(), durationSec());
  return true;
}

static void showCover() {
  uint32_t resumeSec = positionSec();
  if (g_file) g_file.close();
  char path[64];
  snprintf(path, sizeof(path), "/roudoku/%s.png", kTracks[g_track].id);
  M5.Display.setEpdMode(epd_mode_t::epd_quality);

  bool ok = false;
  size_t len = 0;
  remountSD();
  File f = SD.open(path, FILE_READ);
  if (f) {
    len = f.size();
    uint8_t* buf = (uint8_t*)heap_caps_malloc(len, MALLOC_CAP_8BIT);
    if (buf) {
      if (f.read(buf, len) == len) {
        // Draw via a canvas sprite (official EPD pattern), then push.
        M5Canvas canvas(&M5.Display);
        canvas.setColorDepth(16);
        if (canvas.createSprite(M5.Display.width(), M5.Display.height())) {
          canvas.fillScreen(WHITE);
          ok = canvas.drawPng(buf, len, 0, 0);
          if (ok) canvas.pushSprite(0, 0);
          canvas.deleteSprite();
        }
      }
      free(buf);
    }
    f.close();
  }
  Serial.printf("cover %s len=%u draw=%s\n", path, (unsigned)len,
                ok ? "ok" : "FAILED");
  if (!ok) {
    // Fallback: title + diagnostic text so the screen is never blank.
    M5.Display.fillScreen(WHITE);
    M5.Display.setTextColor(BLACK);
    M5.Display.setTextDatum(middle_center);
    M5.Display.setTextFont(4);
    M5.Display.drawString(kTracks[g_track].title,
                          M5.Display.width() / 2,
                          M5.Display.height() / 2 - 40);
    M5.Display.setTextFont(2);
    char msg[80];
    snprintf(msg, sizeof(msg), "cover NG len=%u", (unsigned)len);
    M5.Display.drawString(msg, M5.Display.width() / 2,
                          M5.Display.height() / 2 + 10);
  }
  M5.Display.display();   // full refresh, 15-30s; audio starts after this
  openTrack(g_track, resumeSec);
}


static void loadShelf() {
  if (!g_sdOk) return;
  File f = SD.open("/roudoku/shelf.txt", FILE_READ);
  if (!f) return;
  int n = 0;
  while (f.available() && n < 64) {
    String line = f.readStringUntil('\n');
    line.trim();
    if (line.length() == 0 || line[0] == '#') continue;
    int tab = line.indexOf('\t');
    if (tab <= 0) continue;
    String id = line.substring(0, tab);
    String title = line.substring(tab + 1);
    id.trim(); title.trim();
    if (id.length() == 0 || id.length() >= 16) continue;
    strncpy(kTracks[n].id, id.c_str(), 15);
    kTracks[n].id[15] = '\0';
    strncpy(kTracks[n].title, title.c_str(), 63);
    kTracks[n].title[63] = '\0';
    n++;
  }
  f.close();
  if (n > 0) kTrackCount = n;
  Serial.printf("shelf: %d works\n", kTrackCount);
}

// Text page on demand (Up+Down while paused): shows the paragraph around the
// current position, estimated by character proportion. The page stays
// on screen while playback resumes; the cover returns on track change.
static void showTextPage() {
  uint32_t resumeSec = positionSec();
  uint32_t dur = durationSec();
  if (g_file) g_file.close();
  char path[64];
  snprintf(path, sizeof(path), "/roudoku/%s.txt", kTracks[g_track].id);
  remountSD();
  String text;
  File f = SD.open(path, FILE_READ);
  if (f) { text = f.readString(); f.close(); }

  M5Canvas canvas(&M5.Display);
  canvas.setColorDepth(16);
  if (!canvas.createSprite(M5.Display.width(), M5.Display.height())) {
    openTrack(g_track, resumeSec);
    return;
  }
  canvas.fillScreen(WHITE);
  canvas.setTextColor(BLACK);
  canvas.setFont(&fonts::efontJA_24);
  canvas.setCursor(16, 16);
  canvas.print(kTracks[g_track].title);
  canvas.drawFastHLine(16, 52, M5.Display.width() - 32, BLACK);

  if (text.length() == 0) {
    canvas.setCursor(16, 80);
    canvas.print("(no text file)");
  } else {
    // paragraph around the current position (char-proportion estimate)
    size_t target = dur ? (size_t)((uint64_t)text.length() * resumeSec / dur) : 0;
    int start = text.lastIndexOf("\n\n", target);
    start = (start < 0) ? 0 : start + 2;
    int end = text.indexOf("\n\n", target);
    if (end < 0) end = text.length();
    String para = text.substring(start, end);
    para.replace("\n", "");
    // A long paragraph (half of Gon-gitsune's exceed one page) would
    // push the current spot off-screen if shown from its start, so
    // window roughly 200 chars around the estimated position.
    if (para.length() > 600) {
      int offset = (int)target - start;
      if (offset < 0) offset = 0;
      int winStart = (offset > 180) ? offset - 180 : 0;
      while (winStart < (int)para.length() &&
             ((uint8_t)para[winStart] & 0xC0) == 0x80) winStart++;
      para = para.substring(winStart, winStart + 600);
      while (para.length() > 0 &&
             ((uint8_t)para[para.length() - 1] & 0xC0) == 0x80)
        para.remove(para.length() - 1);
      if (para.length() > 0 &&
          ((uint8_t)para[para.length() - 1] & 0xC0) == 0xC0)
        para.remove(para.length() - 1);
    }
    // wrap by codepoints, 15 chars per line
    int x = 16, y = 80, col = 0;
    for (size_t i = 0; i < para.length() && y < M5.Display.height() - 40;) {
      uint8_t c = para[i];
      size_t clen = (c < 0x80) ? 1 : (c < 0xE0) ? 2 : (c < 0xF0) ? 3 : 4;
      if (i + clen > para.length()) break;
      String ch = para.substring(i, i + clen);
      canvas.setCursor(x, y);
      canvas.print(ch);
      x += 24; col++;
      if (col >= 15) { col = 0; x = 16; y += 34; }
      i += clen;
    }
    char pos[32];
    snprintf(pos, sizeof(pos), "%u:%02u / %u:%02u", resumeSec / 60,
             resumeSec % 60, dur / 60, dur % 60);
    canvas.setFont(&fonts::efontJA_16);
    canvas.setCursor(16, M5.Display.height() - 32);
    canvas.print(pos);
  }
  M5.Display.setEpdMode(epd_mode_t::epd_quality);
  canvas.pushSprite(0, 0);
  canvas.deleteSprite();
  M5.Display.display();
  openTrack(g_track, resumeSec);
  g_pausedSinceMs = millis();  // reading the page counts as activity
}

static void seekBy(int32_t deltaSec) {
  int64_t pos = (int64_t)positionSec() + deltaSec;
  if (pos < 0) pos = 0;
  if (pos > (int64_t)durationSec()) pos = durationSec();
  M5.Speaker.stop();
  openTrack(g_track, (uint32_t)pos);
  saveState();
}

// ---- playback feeding ----------------------------------------------------
static void feedAudio() {
  if (!g_playing || !g_file) return;
  // Keep the speaker queue fed but not overfilled. NOTE: isPlaying()
  // with no argument returns bool (0/1), so "< 2" was always true and
  // chunks were pushed endlessly, overwriting buffers still queued.
  // isPlaying(channel) returns 0=idle, 1=playing with queue room,
  // 2=playing with a full queue.
  while (M5.Speaker.isPlaying(0) < 2) {
    if (g_fedBytes >= g_dataBytes) {
      // end of work: advance to next, stay paused on its cover
      g_playing = false;
      openTrack(g_track + 1, 0);
      saveState();
      showCover();
      ledForState();
      return;
    }
    size_t want = kChunkSamples * 2;
    if (want > g_dataBytes - g_fedBytes) want = g_dataBytes - g_fedBytes;
    size_t got = g_file.read((uint8_t*)g_buf[g_bufIdx], want);
    if (got == 0) { g_playing = false; ledForState(); return; }
    if (!M5.Speaker.playRaw(g_buf[g_bufIdx], got / 2, kSampleRate,
                            false, 1, 0)) {
      // queue full: rewind the file to retry this chunk next loop
      g_file.seek(g_dataOffset + g_fedBytes);
      return;
    }
    g_fedBytes += got;
    g_bufIdx = (g_bufIdx + 1) & 3;  // 4 rotating buffers
  }
}

static void setPlaying(bool play) {
  if (play == g_playing) return;
  g_playing = play;
  if (!play) g_pausedSinceMs = millis();
  if (play) {
    // Reopen the WAV on every resume (with SD power-cycle remount),
    // so the card can be removed while paused, checked on a PC,
    // reinserted, and playback resumes from the same position.
    openTrack(g_track, positionSec());
  }
  if (!play) {
    M5.Speaker.stop();
    // rewind to what was actually heard (approx: drop queued chunks)
    uint32_t heard = positionSec();
    openTrack(g_track, heard > 1 ? heard - 1 : 0);
    saveState();
  }
  ledForState();
  // Serial only: logEvent() here closed the WAV and power-cycled the SD
  // card (remount) on every play/pause, delaying the start of audio.
  Serial.printf("%s %s at %us\n", play ? "play" : "pause",
                kTracks[g_track].id, positionSec());
}

static void recordMark() {
  // positionSec() counts bytes handed to the speaker, up to ~1.5s ahead
  // of what is heard; step back 1s so the mark lands near the heard spot.
  uint32_t sec = positionSec();
  if (sec > 1) sec -= 1;
  if (g_markCount < (int)(sizeof(g_marks) / sizeof(g_marks[0]))) {
    g_marks[g_markCount++] = {g_track, sec};
  }
  Serial.printf("mark queued %s %us (%d pending)\n",
                kTracks[g_track].id, positionSec(), g_markCount);
  setLed(255, 180, 0);            // amber blink = recorded
  delay(250);
  ledForState();
}

// ---- buttons --------------------------------------------------------------
static void handleButtons() {
  static uint32_t topDownMs = 0;
  static bool     topChord = false;      // Top used with Up/Down
  static uint32_t pendingClickMs = 0;    // waiting to rule out double click
  static bool     secondPress = false;   // Top pressed again within window
  static uint32_t lastSkipMs = 0;
  static bool     markChordDone = false;
  static bool     upPrev = false, downPrev = false;
  static int      pendingVolume = 0;    // +1 / -1, deferred (see below)
  static uint32_t pendingVolumeMs = 0;
  uint32_t now = millis();

  bool top = BtnTop.isPressed();
  bool up = BtnUp.isPressed();
  bool down = BtnDown.isPressed();
  bool upEdge = up && !upPrev;
  bool downEdge = down && !downPrev;
  // Any button activity restarts the auto-shutdown clock; previously
  // only pausing did, so browsing covers or reading the text page for
  // 10 minutes after pausing still shut the device down.
  if (upEdge || downEdge) g_pausedSinceMs = now;

  // Up+Down chord: while playing, record a noticed-spot mark;
  // while paused, show the text page around the current position
  // (resume keeps the text page; the cover returns on track change).
  if (up && down && !top) {
    if (!markChordDone) {
      markChordDone = true;
      if (g_playing) recordMark();
      else showTextPage();
    }
  } else {
    markChordDone = false;
  }

  // Top+Up / Top+Down: skip, repeat while held
  if (top && (up || down)) {
    topChord = true;
    if (now - lastSkipMs > 600) {
      seekBy(up ? 30 : -15);
      lastSkipMs = now;
    }
  }

  static bool topPrev = false;
  if (top && !topPrev) g_pausedSinceMs = now;
  if (top && !topPrev) {
    topDownMs = now;
    // If Up/Down are already held this press is part of a chord;
    // do not clear topChord (the text-page chord sets it before
    // this edge check runs when Top is pressed last, and clearing
    // it made the release look like a long press -> next work).
    topChord = (up || down);
    // A second press inside the double-click window cancels the pending
    // single-click toggle. Previously the toggle fired 400ms after the
    // first release regardless, so a double click only registered if
    // both releases landed within 400ms.
    if (pendingClickMs) { secondPress = true; pendingClickMs = 0; }
  }
  bool topReleased = !top && topPrev;
  topPrev = top;

  if (topReleased && topChord) secondPress = false;
  if (topReleased && !topChord && topDownMs != 0) {
    uint32_t held = now - topDownMs;
    bool wasSecond = secondPress;
    secondPress = false;
    if (held >= 2000) {
      // long press: next work
      bool wasPlaying = g_playing;
      g_playing = false; M5.Speaker.stop();
      openTrack(g_track + 1, 0);
      saveState();
      showCover();
      setPlaying(wasPlaying);
      ledForState();
    } else if (wasSecond) {
      // double click: previous work
      bool wasPlaying = g_playing;
      g_playing = false; M5.Speaker.stop();
      openTrack(g_track - 1, 0);
      saveState();
      showCover();
      setPlaying(wasPlaying);
      ledForState();
    } else {
      pendingClickMs = now;   // decide after the double-click window
    }
  }
  if (pendingClickMs && now - pendingClickMs > 400) {
    pendingClickMs = 0;
    setPlaying(!g_playing);
  }

  // Volume, deferred: the first button of an Up+Down or Top+Up/Down
  // chord used to step the volume before the second button joined.
  // Hold the step for up to 300ms; cancel it if a chord forms, apply
  // it on release (short tap) or when the window expires (held alone).
  if ((up && down) || (top && (up || down))) {
    pendingVolume = 0;
  } else if (!top) {
    if (upEdge)   { pendingVolume = 1;  pendingVolumeMs = now; }
    if (downEdge) { pendingVolume = -1; pendingVolumeMs = now; }
  }
  if (pendingVolume != 0) {
    bool released = (pendingVolume > 0 && !up) ||
                    (pendingVolume < 0 && !down);
    if (released || now - pendingVolumeMs > 300) {
      if (pendingVolume > 0) g_volume = min(255, g_volume + 16);
      else g_volume = (g_volume > 16) ? g_volume - 16 : 0;
      M5.Speaker.setVolume(g_volume);
      Serial.printf("volume %u\n", g_volume);
      pendingVolume = 0;
    }
  }
  upPrev = up;
  downPrev = down;
}

// ---- setup / loop ----------------------------------------------------------
void setup() {
  auto cfg = M5.config();
  cfg.clear_display = false;   // EPD: do not blank on boot
  M5.begin(cfg);
  Serial.begin(115200);
  M5.Display.setRotation(0);   // native 400x600 portrait (rotation 1 was landscape)
  Serial.printf("display %dx%d\n", M5.Display.width(), M5.Display.height());

  leds.begin();
  setLed(200, 0, 0);           // red while booting

  for (int i = 0; i < 4; i++)
    g_buf[i] = (int16_t*)heap_caps_malloc(kChunkSamples * 2, MALLOC_CAP_8BIT);

  g_sdOk = mountSD();
  Serial.printf("SD %s\n", g_sdOk ? "ok" : "FAILED");
  M5.Speaker.begin();
  loadShelf();
  int track; uint32_t sec;
  bool hadState = loadState(track, sec);
  M5.Speaker.setVolume(g_volume);
  g_pausedSinceMs = millis();

  if (g_sdOk && openTrack(track, sec)) {
    // The EPD keeps its image while powered off, so on a resume boot
    // the cover is already on screen: skip the 15-30s redraw.
    if (!hadState) showCover();
  } else {
    M5.Display.setEpdMode(epd_mode_t::epd_quality);
    M5.Display.fillScreen(WHITE);
    M5.Display.setTextColor(BLACK);
    M5.Display.setTextFont(4);
    M5.Display.setTextDatum(middle_center);
    M5.Display.drawString("SD /roudoku not found",
                          M5.Display.width() / 2, M5.Display.height() / 2);
    M5.Display.display();
  }
  ledForState();
  M5.Speaker.tone(880, 150);   // boot beep: verifies the speaker chain
  Serial.println("ready: Top=play/pause Up/Down=volume");
}

void loop() {
  M5.update();
  handleButtons();
  feedAudio();
  // No periodic saveState while playing: the SD remount/power-cycle
  // it needs causes an audible gap. Position is saved on pause,
  // track change and seek instead.
  // Auto shutdown after 10 minutes paused (PMIC full shutdown,
  // ~92uA standby; wake with the power button, cover already shown).
  if (!g_playing && g_sdOk && millis() - g_pausedSinceMs > 600000) {
    saveState();
    setLed(0, 0, 0);
    pm1.shutdown();
  }
  delay(5);
}
