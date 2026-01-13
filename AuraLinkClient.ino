// AuraLink ESP32 UI Node — 320x240 Landscape (ST7789 240x320 panel)
// Pages: Dashboard / Chat / Mail / Settings

#include <WiFi.h>
#include <HTTPClient.h>
#include <ArduinoJson.h>
#include <Adafruit_GFX.h>
#include <Adafruit_ST7789.h>
#include <SPI.h>
#include <math.h>

// ─────────────────────────────────────────────────────────────────────────────
// User config
const char* WIFI_SSID = "MY_WIFI";
const char* WIFI_PASS = "PASS_123";

// Put your most-likely server first. Add/remove as needed.
const char* SERVER_CANDIDATES[] = {
  "http://server.auralink.com"
};
const int SERVER_CANDIDATE_COUNT = sizeof(SERVER_CANDIDATES)/sizeof(SERVER_CANDIDATES[0]);

String CHAT_SESSION_ID = "display";

// Pins (off strap pins)
#define TFT_CS   14
#define TFT_DC   16
#define TFT_RST  17
#define TFT_BL   32
#define BTN_PIN        27 
#define BTN_VOICE_PIN  26

// Display
Adafruit_ST7789 tft = Adafruit_ST7789(TFT_CS, TFT_DC, TFT_RST);

// Palette (16-bit RGB565)
#define COL_BG          0x0841  // deep blue-gray
#define COL_PANEL       0x19AF  // cyan
#define COL_PANEL_DARK  0x118D
#define COL_TEXT        0xFFFF
#define COL_MUTED       0xAD55  // light gray
#define COL_GOOD        0x07E0  // green
#define COL_WARN        0xFFE0  // yellow
#define COL_BAD         0xF800  // red
// Sensor accents
#define COL_TEMP        0xFD20  // orange
#define COL_HUM         0x4E3F  // blue
#define COL_GAS         0xB81F  // purple/magenta
#define COL_LIGHT       0xFFE0  // yellow
#define COL_MOTION      0x07E0  // green

// State
enum Page { PAGE_DASH=0, PAGE_CHAT=1, PAGE_MAIL=2, PAGE_SETTINGS=3 };
volatile Page currentPage = PAGE_DASH;

// Button debounce
unsigned long lastBtnMs = 0;
const unsigned long debounceMs = 100;
const unsigned long longPressMs = 700;

// Voice button debounce (separate) ⟵ NEW
unsigned long lastBtnVoiceMs = 0;
const unsigned long debounceVoiceMs = 100;

// Refresh timers
unsigned long lastPollMs = 0;
unsigned long pollIntervalMs = 1000; // dashboard (1s)
unsigned long lastSlowPollMs = 0;
unsigned long slowPollIntervalMs = 10000; // chat & mail

// Cached data
struct SensorVal { float avg=NAN; String unit=""; bool present=false; };
SensorVal sTemp, sHum, sGas, sLight, sMotion;
String serverStatus = "?";

// Voice status ⟵ NEW
bool voiceEnabled = false;

// Chat cache
String chatLines[12];
int chatCount = 0;

// Email cache (latest 2 only, unread-focused)
struct EmailItem { String id; String summary; bool isUnread; };
EmailItem emails[2];
int emailCount = 0;

// Mail notification state
String lastTopEmailId = "";
int unreadCountLatest2 = 0;
int lastUnreadCount = 0;
bool mailHasNewFlag = false;
unsigned long mailHighlightUntilMs = 0;

// Effective server (auto-selected)
String gServerBase = "";
int gServerIndex = -1;
uint8_t consecutiveHttpFails = 0;
const uint8_t FAILS_BEFORE_FAILOVER = 3;

// ─────────────────────────────────────────────────────────────────────────────
// Forward declarations
void bootSplash(uint16_t duration_ms = 2000);
void wifiConnectWithDots();
String tidyClamp(const String& in, int maxChars);
int drawWrappedClamped(const String& text, int16_t x, int16_t y, int16_t w,
                       int16_t lineH, uint16_t color, int maxLines);
void drawWrapped(const String& text, int16_t x, int16_t y, int16_t w, int16_t lineH);

void pollHealth();
void pollMetrics();
void pollChat();
void pollMail();
void pollVoiceStatus();    
bool voiceEnable();      
bool voiceDisable();      

void handleButton();
void handleVoiceButton();   

// ─────────────────────────────────────────────────────────────────────────────
// HTTP helpers
String buildUrl(const String& path) {
  if (gServerBase.length() == 0) return String("");
  if (path.length() && path[0] == '/') return gServerBase + path;
  return gServerBase + "/" + path;
}

bool httpGetJson(const String& fullUrl, DynamicJsonDocument& doc) {
  if (fullUrl.length() == 0) return false;
  HTTPClient http;
  http.setTimeout(6000);
  if (!http.begin(fullUrl)) return false;
  int code = http.GET();
  if (code != 200) { http.end(); return false; }
  WiFiClient* stream = http.getStreamPtr();
  DeserializationError err = deserializeJson(doc, *stream);
  http.end();
  return !err;
}

// Simple JSON POST helper ⟵ NEW
bool httpPostJson(const String& fullUrl, const String& body, DynamicJsonDocument& doc) {
  if (fullUrl.length() == 0) return false;
  HTTPClient http;
  http.setTimeout(6000);
  if (!http.begin(fullUrl)) return false;
  http.addHeader("Content-Type", "application/json");
  int code = http.POST(body);
  if (code != 200) { http.end(); return false; }
  WiFiClient* stream = http.getStreamPtr();
  DeserializationError err = deserializeJson(doc, *stream);
  http.end();
  return !err;
}

bool tryPickServerBase() {
  for (int i=0; i<SERVER_CANDIDATE_COUNT; ++i) {
    String candidate = SERVER_CANDIDATES[i];
    DynamicJsonDocument doc(256);
    HTTPClient http;
    http.setTimeout(2500);
    String url = candidate + "/health";
    if (!http.begin(url)) continue;
    int code = http.GET();
    if (code == 200) {
      DeserializationError err = deserializeJson(doc, http.getStream());
      http.end();
      if (!err) {
        bool ok = false;
        if (doc.containsKey("ok")) ok = doc["ok"].as<bool>();
        if (ok) {
          gServerBase = candidate;
          gServerIndex = i;
          serverStatus = "OK";
          Serial.print("[UI] Selected server base: "); Serial.println(gServerBase);
          return true;
        }
      }
    } else {
      http.end();
    }
  }
  // No server found
  gServerBase = "";
  gServerIndex = -1;
  serverStatus = "OFF";
  Serial.println("[UI] No server candidates responded to /health.");
  return false;
}

void maybeFailoverServer() {
  if (consecutiveHttpFails < FAILS_BEFORE_FAILOVER) return;
  consecutiveHttpFails = 0;
  // Try current first
  if (gServerBase.length()) {
    DynamicJsonDocument doc(128);
    if (httpGetJson(gServerBase + "/health", doc) && doc["ok"].as<bool>()) {
      serverStatus = "OK";
      return;
    }
  }
  // Try all candidates
  tryPickServerBase();
}

// ─────────────────────────────────────────────────────────────────────────────
// Data polling
void pollHealth() {
  if (gServerBase.length() == 0) {
    if (!tryPickServerBase()) { serverStatus = "OFF"; return; }
  }
  DynamicJsonDocument doc(256);
  if (httpGetJson(buildUrl("/health"), doc)) {
    serverStatus = (doc["ok"].is<bool>() && doc["ok"].as<bool>()) ? "OK" : "ERR";
    consecutiveHttpFails = 0;
  } else {
    serverStatus = "OFF";
    if (++consecutiveHttpFails >= FAILS_BEFORE_FAILOVER) maybeFailoverServer();
  }
}

void pollMetrics() {
  if (gServerBase.length() == 0) return;
  DynamicJsonDocument doc(4096);
  if (!httpGetJson(buildUrl("/metrics/latest"), doc)) {
    if (++consecutiveHttpFails >= FAILS_BEFORE_FAILOVER) maybeFailoverServer();
    return;
  }
  consecutiveHttpFails = 0;

  // Reset presence each poll
  sTemp.present = sHum.present = sGas.present = sLight.present = sMotion.present = false;

  if (!doc.containsKey("stats")) return;
  JsonObject stats = doc["stats"].as<JsonObject>();

  auto readOne = [&](const char* key, SensorVal &dst){
    if (!stats.containsKey(key)) { dst.present=false; return; }
    JsonObject o = stats[key];
    float val = NAN;
    if (o.containsKey("last")) val = o["last"].as<float>();
    if (!isnan(val)) { dst.avg = val; dst.present = true; }
    if (o.containsKey("unit")) dst.unit = String(o["unit"].as<const char*>());
  };

  // accept either "temp" or "temperature"
  readOne("temp", sTemp);
  readOne("temperature", sTemp);
  readOne("humidity", sHum);
  readOne("gas", sGas);
  readOne("light", sLight);
  readOne("motion", sMotion);
}

void pollChat() {
  if (gServerBase.length() == 0) { chatCount = 0; return; }
  DynamicJsonDocument doc(8192);
  String url = buildUrl("/chat/history?session_id=" + CHAT_SESSION_ID + "&limit_pairs=6");
  if (!httpGetJson(url, doc)) { chatCount = 0; if(++consecutiveHttpFails>=FAILS_BEFORE_FAILOVER) maybeFailoverServer(); return; }
  consecutiveHttpFails = 0;

  chatCount = 0;
  if (!doc.is<JsonArray>()) return;
  for (JsonObject m : doc.as<JsonArray>()) {
    String role = m["role"].as<const char*>();
    String content = m["content"].as<const char*>();
    String line = (role == "user" ? "You: " : "AI: ") + content;
    line.replace('\n', ' ');
    if (line.length() > 180) line = line.substring(0, 177) + "...";
    if (chatCount < 12) chatLines[chatCount++] = line;
  }
}

void pollMail() {
  if (gServerBase.length() == 0) { emailCount = 0; unreadCountLatest2 = 0; return; }
  DynamicJsonDocument doc(8192);
  String url = buildUrl("/emails/summaries?limit=2&include_unread=1");
  if (!httpGetJson(url, doc)) { emailCount = 0; unreadCountLatest2 = 0; if(++consecutiveHttpFails>=FAILS_BEFORE_FAILOVER) maybeFailoverServer(); return; }
  consecutiveHttpFails = 0;

  JsonArray arr;
  bool gotObject = doc.is<JsonObject>();
  if (gotObject && doc.as<JsonObject>().containsKey("items")) {
    arr = doc["items"].as<JsonArray>();
  } else if (doc.is<JsonArray>()) {
    arr = doc.as<JsonArray>();
  } else {
    emailCount = 0;
    unreadCountLatest2 = 0;
    return;
  }

  int serverUnread = -1;
  if (gotObject && doc.as<JsonObject>().containsKey("unread_count")) {
    serverUnread = doc["unread_count"].as<int>();
  }

  String newTopId = "";
  emailCount = 0;

  for (JsonObject m : arr) {
    if (emailCount >= 2) break;

    const char* sid = m.containsKey("message_id") ? m["message_id"].as<const char*>() : "";
    if (emailCount == 0) newTopId = String(sid);

    String summary = "";
    if (m.containsKey("summary"))      summary = m["summary"].as<const char*>();
    else if (m.containsKey("snippet")) summary = m["snippet"].as<const char*>();
    else if (m.containsKey("subject")) summary = m["subject"].as<const char*>();

    bool isUnread = true;
    if (m.containsKey("is_unread"))    isUnread = m["is_unread"].as<bool>();

    if (isUnread) {
      emails[emailCount].id       = String(sid);
      emails[emailCount].summary  = tidyClamp(summary, 75);
      emails[emailCount].isUnread = true;
      emailCount++;
    }
  }

  int computedUnread = emailCount;
  if (serverUnread >= 0) unreadCountLatest2 = serverUnread;
  else unreadCountLatest2 = computedUnread;

  if ((unreadCountLatest2 > lastUnreadCount) ||
      (newTopId.length() && newTopId != lastTopEmailId && emailCount > 0 && emails[0].id == newTopId)) {
    mailHasNewFlag = true;
    mailHighlightUntilMs = millis() + 8000;
  }

  lastUnreadCount = unreadCountLatest2;
  if (newTopId.length()) lastTopEmailId = newTopId;
}

// Voice status poll ⟵ NEW
void pollVoiceStatus() {
  if (gServerBase.length() == 0) return;
  DynamicJsonDocument doc(256);
  if (!httpGetJson(buildUrl("/voice/status"), doc)) {
    if (++consecutiveHttpFails >= FAILS_BEFORE_FAILOVER) maybeFailoverServer();
    return;
  }
  consecutiveHttpFails = 0;
  if (doc.containsKey("enabled")) voiceEnabled = doc["enabled"].as<bool>();
}

// Voice enable/disable ⟵ NEW
bool voiceEnable() {
  if (gServerBase.length() == 0) return false;
  DynamicJsonDocument doc(256);
  // Use defaults; adjust if you want a different session_id for voice
  String body = String("{\"session_id\":\"voice\",\"mode\":\"casual\",\"stt_model_size\":\"base\",\"stt_device\":\"cpu\",\"tts_rate\":170}");
  bool ok = httpPostJson(buildUrl("/voice/enable"), body, doc);
  if (ok && doc.containsKey("enabled")) voiceEnabled = doc["enabled"].as<bool>();
  else pollVoiceStatus(); // verify
  return voiceEnabled;
}

bool voiceDisable() {
  if (gServerBase.length() == 0) return false;
  DynamicJsonDocument doc(128);
  bool ok = httpPostJson(buildUrl("/voice/disable"), "{}", doc);
  if (ok && doc.containsKey("enabled")) voiceEnabled = doc["enabled"].as<bool>();
  else pollVoiceStatus(); // verify
  return !voiceEnabled ? true : false;
}

// ─────────────────────────────────────────────────────────────────────────────
// Drawing helpers (landscape-aware)
void clearScreen() { tft.fillScreen(COL_BG); }

// tiny envelope icon + count
void drawEnvelopeIcon(int x, int y, uint16_t color) {
  tft.drawRect(x, y, 18, 12, color);
  tft.drawLine(x, y, x+9, y+6, color);
  tft.drawLine(x+18, y, x+9, y+6, color);
  tft.drawLine(x, y+12, x+18, y+12, color);
  tft.drawLine(x, y, x, y+12, color);
  tft.drawLine(x+18, y, x+18, y+12, color);
}

void drawHeader(const char* title) {
  int16_t W = tft.width();
  tft.fillRect(0, 0, W, 22, COL_PANEL);
  tft.fillRect(0, 22, W, 3, COL_PANEL_DARK);
  tft.setCursor(8, 6);
  tft.setTextColor(COL_TEXT);
  tft.setTextSize(1);
  tft.print(title);

  // Mail badge (left of server pill)
  bool flash = mailHasNewFlag && (millis() < mailHighlightUntilMs) && ((millis()/300)%2==0);
  uint16_t mailCol = flash ? COL_WARN : COL_LIGHT;
  int mailX = W - 110;
  int mailY = 5;
  drawEnvelopeIcon(mailX, mailY, mailCol);

  // show UNREAD among latest 2
  int displayCount = unreadCountLatest2; // 0..2
  int pillW = (displayCount >= 10) ? 28 : 24;
  tft.fillRoundRect(mailX+22, mailY-1, pillW, 14, 6, mailCol);
  tft.setTextColor(COL_BG);
  tft.setCursor(mailX + 26, mailY+3);
  tft.print(displayCount);

  // Server pill (status)
  tft.fillRoundRect(W-54, 4, 46, 14, 6,
    serverStatus=="OK" ? COL_GOOD : (serverStatus=="OFF" ? COL_BAD : COL_WARN));
  tft.setCursor(W-50, 8);
  tft.setTextColor(COL_BG);
  tft.print(serverStatus);
}

void drawPageDots(uint8_t active) {
  int16_t W = tft.width();
  int y = tft.height() - 10;
  for (int i=0;i<4;i++){
    uint16_t c = (i==active)? COL_TEXT : COL_MUTED;
    tft.fillCircle((W/2 - 24) + i*16, y, (i==active)?3:2, c);
  }
}

void card(int x, int y, int w, int h, uint16_t fill, uint16_t outline) {
  tft.fillRoundRect(x, y, w, h, 8, fill);
  tft.drawRoundRect(x, y, w, h, 8, outline);
}

void labelValueCard(int x, int y, int w, int h,
                    const char* label, const String& value,
                    uint16_t accentFill, uint16_t textColor=COL_TEXT) {
  card(x, y, w, h, accentFill, COL_BG);
  tft.setTextColor(COL_BG);
  tft.setTextSize(1);
  tft.setCursor(x+8, y+6);
  tft.print(label);
  tft.setTextColor(textColor);
  tft.setTextSize(2);
  tft.setCursor(x+8, y+26);
  tft.print(value);
}

String fmtVal(SensorVal s, int decimals=1) {
  if (!s.present || isnan(s.avg)) return String("--");
  String v = String(s.avg, decimals);
  if (s.unit.length()) v += " " + s.unit;
  return v;
}

void drawWrapped(const String& text, int16_t x, int16_t y, int16_t w, int16_t lineH) {
  tft.setCursor(x,y);
  int16_t cx=x, cy=y;
  String word=""; String line="";
  for (size_t i=0;i<text.length();i++){
    char c=text[i];
    if (c==' '||c=='\n'){
      String test=line + (line.length()?" ":"") + word;
      int16_t bx,by; uint16_t bw,bh;
      tft.getTextBounds(test, cx, cy, &bx, &by, &bw, &bh);
      if (bw > w || c=='\n'){
        tft.setCursor(cx, cy); tft.print(line);
        line = word; cy += lineH;
      } else { line = test; }
      word="";
    } else { word += c; }
  }
  String last = line + (line.length()?" ":"") + word;
  tft.setCursor(cx, cy); tft.print(last);
}

// Draw wrapped text and return the height used (in pixels).
int drawWrappedBlock(const String& text,
                     int16_t x, int16_t y, int16_t w,
                     int16_t lineH, uint16_t color,
                     int maxLines = -1, bool addBullet = false) {
  tft.setTextColor(color);
  tft.setTextSize(1);

  String word = "", line = "";
  int usedLines = 0;
  int16_t cx = x, cy = y;

  const int16_t prefixPx = addBullet ? 10 : 0;
  const int16_t widthAvail = w - prefixPx;

  auto flushLine = [&](const String& L, bool firstLine) {
    if (addBullet && firstLine) {
      tft.setCursor(cx, cy);
      tft.print("- ");
      tft.setCursor(cx + prefixPx, cy);
      tft.print(L);
    } else {
      tft.setCursor(cx + prefixPx, cy);
      tft.print(L);
    }
  };

  bool first = true;
  for (size_t i = 0; i < text.length(); ++i) {
    char c = text[i];
    bool isBreak = (c == ' ' || c == '\n');
    if (!isBreak) { word += c; continue; }

    String candidate = line.length() ? (line + " " + word) : word;
    int16_t bx, by; uint16_t bw, bh;
    tft.getTextBounds(candidate, cx + prefixPx, cy, &bx, &by, &bw, &bh);

    if (bw > widthAvail || c == '\n') {
      flushLine(line, first);
      first = false;
      usedLines++;
      if (maxLines > 0 && usedLines >= maxLines) {
        tft.setCursor(cx + prefixPx + widthAvail - 12, cy);
        tft.print("...");
        return usedLines * lineH;
      }
      cy += lineH;
      line = word;
    } else {
      line = candidate;
    }
    word = "";
  }

  String last = line + (line.length()?" ":"") + word;
  if (last.length()) {
    flushLine(last, first);
    usedLines++;
    if (maxLines > 0 && usedLines > maxLines) usedLines = maxLines;
  }

  return usedLines * lineH;
}

// collapse whitespace and clamp to maxChars with "..."
String tidyClamp(const String& in, int maxChars) {
  String s = in;
  s.replace('\r', ' ');
  s.replace('\n', ' ');
  while (s.indexOf("  ") >= 0) s.replace("  ", " ");
  if ((int)s.length() > maxChars) {
    s.remove(maxChars);
    if (maxChars >= 3) s.setCharAt(maxChars-1, '.');
    s += "..";
  }
  return s;
}

// Draw wrapped text inside a box and clamp by line count.
int drawWrappedClamped(const String& text,
                       int16_t x, int16_t y, int16_t w,
                       int16_t lineH, uint16_t color,
                       int maxLines) {
  tft.setTextColor(color);
  tft.setTextSize(1);

  String word="", line="";
  int used = 0;
  int16_t cx=x, cy=y;

  auto printLine = [&](const String& L, bool addEllipsis) {
    String out = L;
    if (addEllipsis) {
      if (out.length() >= 3) out.remove(out.length()-3);
      out += "...";
    }
    tft.setCursor(cx, cy);
    tft.print(out);
  };

  for (size_t i=0; i<text.length(); ++i) {
    char c = text[i];
    bool br = (c==' ' || c=='\n');
    if (!br) { word += c; continue; }

    String candidate = line.length() ? (line + " " + word) : word;
    int16_t bx, by; uint16_t bw, bh;
    tft.getTextBounds(candidate, cx, cy, &bx, &by, &bw, &bh);

    if (bw > w || c=='\n') {
      if (used == maxLines-1) {
        printLine(line.length()? line : word, true);
        return (used+1) * lineH;
      }
      printLine(line, false);
      used++;
      cy += lineH;
      line = word;
    } else {
      line = candidate;
    }
    word="";
  }

  String last = line.length()? (line + (word.length()? " "+word : "")) : word;
  if (last.length()) {
    if (used == maxLines-1) {
      printLine(last, true);
      return (used+1) * lineH;
    }
    printLine(last, false);
    used++;
  }
  return used * lineH;
}

// ─────────────────────────────────────────────────────────────────────────────
// Boot animations
void drawSpinnerFrame(int cx, int cy, int r, int n, int active) {
  for (int i=0;i<n;i++) {
    float a = (2.0f*3.1415926f * i) / n;
    int x = cx + (int)(cosf(a) * r);
    int y = cy + (int)(sinf(a) * r);
    uint16_t c = (i==active) ? COL_TEXT : COL_MUTED;
    tft.fillCircle(x, y, (i==active)?3:2, c);
  }
}

void bootSplash(uint16_t duration_ms) {
  clearScreen();
  int16_t W = tft.width();   // 320
  int16_t H = tft.height();  // 240

  tft.fillCircle(W/2, H/2, 46, COL_PANEL);
  tft.fillCircle(W/2, H/2, 42, COL_BG);

  tft.setTextColor(COL_TEXT);
  tft.setTextSize(2);
  int16_t x = W/2 - 60;
  int16_t y = H/2 - 8;
  tft.setCursor(x, y);
  tft.print("AuraLink");

  int cx = W/2;
  int cy = H/2 + 36;
  int r  = 14;
  const int N = 12;

  unsigned long start = millis();
  int k = 0;
  while (millis() - start < duration_ms) {
    tft.fillCircle(cx, cy, r+4, COL_BG);
    drawSpinnerFrame(cx, cy, r, N, k % N);
    k++;
    delay(60);
  }
}

void wifiConnectWithDots() {
  clearScreen();
  int16_t W = tft.width();
  tft.fillRect(0, 0, W, 22, COL_PANEL);
  tft.fillRect(0, 22, W, 3, COL_PANEL_DARK);
  tft.setCursor(8, 6);
  tft.setTextColor(COL_TEXT);
  tft.setTextSize(1);
  tft.print("AuraLink  -  Networking");

  tft.setTextColor(COL_TEXT);
  tft.setTextSize(1);
  tft.setCursor(8, 34);
  tft.print("Wi-Fi connecting to: ");
  tft.print(WIFI_SSID);

  WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_SSID, WIFI_PASS);

  int dotCount = 0;
  int baseY = 56;
  int tries = 0;
  while (WiFi.status() != WL_CONNECTED && tries < 120) {
    tft.fillRect(8, baseY, W-16, 14, COL_BG);
    tft.setCursor(8, baseY);
    tft.print("Status: connecting");
    for (int i=0;i<dotCount;i++){ tft.print("."); }
    dotCount = (dotCount + 1) % 4;
    delay(200);
    tries++;
  }

  tft.fillRect(8, baseY, W-16, 14, COL_BG);
  tft.setCursor(8, baseY);
  if (WiFi.isConnected()) {
    tft.setTextColor(COL_GOOD); tft.print("Status: connected  ");
    tft.setTextColor(COL_TEXT);
    tft.setCursor(8, baseY+16); tft.print("IP: "); tft.print(WiFi.localIP());
  } else {
    tft.setTextColor(COL_BAD); tft.print("Status: failed");
    tft.setTextColor(COL_TEXT);
  }
  delay(600);
}

// ─────────────────────────────────────────────────────────────────────────────
// Pages (LANDSCAPE 320x240)
void drawDashboard() {
  clearScreen();
  drawHeader("AuraLink  -  Dashboard");

  int16_t W = tft.width();  // 320
  int16_t H = tft.height(); // 240

  // Grid: 3 cards top row, 3 cards bottom row (Light / Motion / Voice)
  int m = 8;             // margin
  int rowH = 60;
  int topY = 30;
  int botY = topY + rowH + m;

  int colW = (W - m*4)/3;        // 3 across

  // Top row
  labelValueCard(m,                 topY, colW, rowH, "Temp",     fmtVal(sTemp), COL_TEMP);
  labelValueCard(m*2 + colW,       topY, colW, rowH, "Humidity", fmtVal(sHum),  COL_HUM);
  labelValueCard(m*3 + colW*2,     topY, colW, rowH, "Gas",      fmtVal(sGas,2),COL_GAS);

  // Bottom row (now 3 across)
  labelValueCard(m,                 botY, colW, rowH, "Light",   fmtVal(sLight,0), COL_LIGHT, COL_BG);
  String mv = (!sMotion.present||isnan(sMotion.avg))?"--": (sMotion.avg>0.5 ? "Motion" : "Still");
  uint16_t mcol = (!sMotion.present)?COL_MUTED:(sMotion.avg>0.5?COL_WARN:COL_MOTION);
  labelValueCard(m*2 + colW,       botY, colW, rowH, "Motion",  mv, mcol, COL_BG);

  // Voice status card ⟵ NEW
  String vv = voiceEnabled ? "ON" : "OFF";
  uint16_t vcol = voiceEnabled ? COL_GOOD : COL_BAD;
  labelValueCard(m*3 + colW*2,     botY, colW, rowH, "Voice",   vv, vcol, COL_BG);

  tft.setTextSize(1); tft.setTextColor(COL_MUTED);
  tft.setCursor(12, H-30);
  tft.print("Btn27: pages  |  Btn26: Voice ON/OFF");
  drawPageDots(0);
}

void drawChat() {
  clearScreen();
  drawHeader("AuraLink  -  Chat");
  int16_t W = tft.width();
  int16_t H = tft.height();

  card(6, 28, W-12, H-44, 0x18C3, COL_PANEL_DARK);

  tft.setTextColor(COL_TEXT); tft.setTextSize(1);
  int y=36;
  int start = (chatCount > 10) ? (chatCount-10) : 0;
  for (int i=start; i<chatCount; i++){
    String prefix = chatLines[i].startsWith("You: ") ? "CW " : "AI ";
    tft.setCursor(12, y);
    tft.print(prefix);
    drawWrapped(chatLines[i], 28, y, W-40, 14);
    y += 22;
    if (y > H - 30) break;
  }
  tft.setTextColor(COL_MUTED);
  tft.setCursor(12, H-30); tft.print("Short press: next page   -   Long press: refresh");
  drawPageDots(1);
}

void drawMail() {
  clearScreen();
  drawHeader("AuraLink  -  Mail");
  int16_t W = tft.width();
  int16_t H = tft.height();

  // Outer container
  const int outerX = 6, outerY = 28, outerW = W - 12, outerH = H - 40;
  card(outerX, outerY, outerW, outerH, 0x1007, COL_PANEL_DARK);

  tft.setTextSize(1);

  if (unreadCountLatest2 == 0 || emailCount == 0) {
    tft.setTextColor(COL_MUTED);
    tft.setCursor(outerX + 12, outerY + 16);
    if (serverStatus == "OFF") tft.print("Server offline/unreachable.");
    else tft.print("No unread.");
    tft.setTextColor(COL_MUTED);
    tft.setCursor(12, H-30); tft.print("Short press: next page   -   Long press: refresh");
    drawPageDots(2);
    mailHasNewFlag = false;
    mailHighlightUntilMs = 0;
    return;
  }

  const int topPad = 8, sidePad = 8, bottomPad = 8, gap = 6;
  const int x = outerX + sidePad;
  int y = outerY + topPad;
  const int w = outerW - sidePad*2;
  int unreadShown = 0;

  for (int i=0; i<emailCount; ++i) if (emails[i].isUnread) unreadShown++;
  if (unreadShown < 1) unreadShown = 1;
  if (unreadShown > 2) unreadShown = 2;

  int verticalSpace = outerH - (topPad + bottomPad) - (unreadShown-1)*gap;
  int cardH = verticalSpace / unreadShown;
  if (cardH < 48) cardH = 48;

  int drawn = 0;
  for (int i=0; i<emailCount && drawn<unreadShown; ++i) {
    if (!emails[i].isUnread) continue;

    tft.fillRoundRect(x, y, w, cardH, 8, 0x1007);
    tft.drawRoundRect(x, y, w, cardH, 8, COL_PANEL_DARK);

    const int inPadX = 10, inPadY = 8;
    int innerX = x + inPadX;
    int innerY = y + inPadY;
    int innerW = w - inPadX*2;
    int innerH = cardH - inPadY*2;

    const int lineH = 14;
    int maxLines = innerH / lineH;
    if (maxLines < 1) maxLines = 1;

    drawWrappedClamped(emails[i].summary, innerX, innerY, innerW, lineH, COL_TEXT, maxLines);

    if (drawn < unreadShown-1) {
      tft.drawFastHLine(x + 10, y + cardH - 1, w - 20, COL_PANEL_DARK);
    }

    y += cardH + gap;
    drawn++;
  }

  tft.setTextColor(COL_MUTED);
  tft.setCursor(12, H-30); tft.print("Short press: next page   -   Long press: refresh");
  drawPageDots(2);

  mailHasNewFlag = false;
  mailHighlightUntilMs = 0;
}

void drawSettings() {
  clearScreen();
  drawHeader("AuraLink  -  Settings");

  int16_t W = tft.width();
  int16_t H = tft.height();
  (void)W; (void)H;

  card(6, 28, W-12, H-44, 0x2124, COL_PANEL_DARK);

  tft.setTextColor(COL_TEXT); tft.setTextSize(1);
  String ip = WiFi.isConnected() ? WiFi.localIP().toString() : String("0.0.0.0");
  int y = 36;
  tft.setCursor(12, y);  tft.print("SSID: "); tft.print(WiFi.SSID()); y+=18;
  tft.setCursor(12, y);  tft.print("IP:   "); tft.print(ip); y+=18;
  tft.setCursor(12, y);  tft.print("Server: "); tft.print(gServerBase.length()? gServerBase : String("(none)")); y+=18;
  tft.setCursor(12, y);  tft.print("Health: "); tft.print(serverStatus); y+=18;
  tft.setCursor(12, y);  tft.print("RSSI: "); tft.print(WiFi.RSSI()); tft.print(" dBm"); y+=18;
  tft.setCursor(12, y);  tft.print("Chat session: "); tft.print(CHAT_SESSION_ID);
  y+=18;
  tft.setCursor(12, y);  tft.print("Voice: "); tft.print(voiceEnabled ? "ON" : "OFF");

  tft.setTextColor(COL_MUTED);
  tft.setCursor(12, H-30); tft.print("Short press: next page");
  drawPageDots(3);
}

void drawPage() {
  switch(currentPage){
    case PAGE_DASH:     drawDashboard(); break;
    case PAGE_CHAT:     drawChat();      break;
    case PAGE_MAIL:     drawMail();      break;
    case PAGE_SETTINGS: drawSettings();  break;
  }
}

void nextPage() {
  currentPage = (Page)((((int)currentPage) + 1) % 4);
  drawPage();
}

// ─────────────────────────────────────────────────────────────────────────────
// Setup & loop
void setup() {
  delay(300);
  Serial.begin(115200);

  pinMode(BTN_PIN, INPUT_PULLUP);
  pinMode(BTN_VOICE_PIN, INPUT_PULLUP); 
  if (TFT_BL >= 0) { pinMode(TFT_BL, OUTPUT); digitalWrite(TFT_BL, HIGH); }

  // ST7789 init: panel is 240x320, then rotate to landscape
  tft.init(240, 320);
  tft.setRotation(3);   // 1 or 3 = landscape
  tft.fillScreen(COL_BG);
  tft.setTextWrap(false);
  tft.setTextColor(COL_TEXT);

  // Boot splash (2s spinner)
  bootSplash(2000);

  // Wi-Fi connect screen with animated dots
  wifiConnectWithDots();

  // Pick a working server (tries candidates)
  tryPickServerBase();

  // Initial data pulls
  pollHealth();
  pollMetrics();
  pollChat();
  pollMail();
  pollVoiceStatus(); 
  drawPage();
}

void handleButton() {
  // Debounced short/long-press on active-LOW button (INPUT_PULLUP)
  static bool prevLevel = true; // HIGH idle
  bool level = digitalRead(BTN_PIN); // HIGH idle, LOW pressed
  unsigned long ms = millis();
  static unsigned long pressMs = 0;

  if (!level && prevLevel && (ms - lastBtnMs) > debounceMs) { // press edge
    pressMs = ms;
    lastBtnMs = ms;
  }

  if (level && !prevLevel && (ms - lastBtnMs) > debounceMs) { // release edge
    unsigned long held = ms - pressMs;
    if (held >= longPressMs) {
      pollHealth();
      if (currentPage==PAGE_DASH)   { pollMetrics(); pollMail(); pollVoiceStatus(); }
      else if (currentPage==PAGE_CHAT)  pollChat();
      else if (currentPage==PAGE_MAIL)  pollMail();
      drawPage();
    } else {
      nextPage();
    }
    lastBtnMs = ms;
  }
  prevLevel = level;
}

// NEW: Voice toggle button (GPIO26, short press toggles on/off)
void handleVoiceButton() {
  static bool prevLevel = true; // HIGH idle
  bool level = digitalRead(BTN_VOICE_PIN);
  unsigned long ms = millis();

  if (!level && prevLevel && (ms - lastBtnVoiceMs) > debounceVoiceMs) {
    // press edge
    lastBtnVoiceMs = ms;
  }

  if (level && !prevLevel && (ms - lastBtnVoiceMs) > debounceVoiceMs) {
    // release edge (short press toggle)
    bool ok = false;
    if (voiceEnabled) ok = voiceDisable();
    else              ok = voiceEnable();
    pollVoiceStatus(); 
    drawPage();  
    lastBtnVoiceMs = ms;
  }
  prevLevel = level;
}

void loop() {
  handleButton();
  handleVoiceButton();

  unsigned long ms = millis();
  if (currentPage==PAGE_DASH) {
    if (ms - lastPollMs > pollIntervalMs) {
      lastPollMs = ms;
      pollHealth();
      pollMetrics();
      pollMail();      
      pollVoiceStatus();
      drawPage();
    }
  } else {
    if (ms - lastSlowPollMs > slowPollIntervalMs) {
      lastSlowPollMs = ms;
      pollHealth();
      if (currentPage==PAGE_CHAT) pollChat();
      if (currentPage==PAGE_MAIL) pollMail();
      pollVoiceStatus(); // still keep it reasonably fresh elsewhere
      drawPage();
    }
  }
}

// Notes
// - Ensure the ESP and server are on the SAME LAN, or list the correct server IP first in SERVER_CANDIDATES.
// - ST7789: init(240,320) then setRotation(1 or 3) for landscape.
// - SPI wiring: SCK=18, MOSI=23, CS=14, DC=16, RST=17, BL=32 (or tie BL high).
// - Buttons: GPIO27 (navigation) & GPIO26 (voice toggle) → GND (INPUT_PULLUP).
