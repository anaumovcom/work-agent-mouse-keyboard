#include <Arduino.h>
#include <ArduinoJson.h>
#include <Preferences.h>
#include <USB.h>
#include <USBHID.h>
#include <USBHIDKeyboard.h>
#include <WebServer.h>
#include <WebSocketsServer.h>
#include <WiFi.h>

#ifndef WORK_AGENT_WIFI_SSID
#define WORK_AGENT_WIFI_SSID ""
#endif

#ifndef WORK_AGENT_WIFI_PASSWORD
#define WORK_AGENT_WIFI_PASSWORD ""
#endif

#ifndef WORK_AGENT_API_TOKEN
#define WORK_AGENT_API_TOKEN "change-me"
#endif

#ifndef WORK_AGENT_HTTP_PORT
#define WORK_AGENT_HTTP_PORT 80
#endif

#ifndef WORK_AGENT_WS_PORT
#define WORK_AGENT_WS_PORT 81
#endif

#ifndef WORK_AGENT_VDI_WIDTH
#define WORK_AGENT_VDI_WIDTH 1920
#endif

#ifndef WORK_AGENT_VDI_HEIGHT
#define WORK_AGENT_VDI_HEIGHT 1080
#endif

static constexpr const char* FW_VERSION = "0.4.0";
static constexpr uint32_t HEARTBEAT_STOP_MS = 30000;
static constexpr uint32_t WIFI_RECONNECT_MS = 5000;
static constexpr uint16_t HID_ABS_MAX = 32767;
static constexpr uint16_t DRAG_STEP_DELAY_MS = 6;
static constexpr uint16_t DRAG_MIN_STEPS = 12;
static constexpr uint8_t MOUSE_LEFT = 0x01;
static constexpr uint8_t MOUSE_RIGHT = 0x02;
static constexpr uint8_t MOUSE_MIDDLE = 0x04;
static constexpr uint8_t MOUSE_ALL = MOUSE_LEFT | MOUSE_RIGHT | MOUSE_MIDDLE;

Preferences prefs;
WebServer httpServer(WORK_AGENT_HTTP_PORT);
WebSocketsServer wsServer(WORK_AGENT_WS_PORT);
USBHID hidProbe;
USBHIDKeyboard Keyboard;

class AbsoluteUSBHIDMouse: public USBHIDDevice {
public:
  void begin() {
    hid.begin();
  }

  void end() {
  }

  void moveTo(uint16_t x, uint16_t y, int8_t wheel = 0, int8_t pan = 0) {
    currentX = x;
    currentY = y;
    sendReport(wheel, pan);
  }

  void click(uint8_t buttons = MOUSE_LEFT) {
    press(buttons);
    release(buttons);
  }

  void press(uint8_t buttons = MOUSE_LEFT) {
    if ((buttonState & buttons) == buttons) return;
    buttonState |= buttons;
    sendReport();
  }

  void release(uint8_t buttons = MOUSE_LEFT) {
    if ((buttonState & buttons) == 0) return;
    buttonState &= ~buttons;
    sendReport();
  }

  void releaseAll() {
    if (buttonState == 0) return;
    buttonState = 0;
    sendReport();
  }

  bool isPressed(uint8_t buttons = MOUSE_LEFT) const {
    return (buttonState & buttons) == buttons;
  }

  uint16_t _onGetDescriptor(uint8_t* buffer) override {
    memcpy(buffer, reportDescriptor, sizeof(reportDescriptor));
    return sizeof(reportDescriptor);
  }

private:
  static constexpr uint16_t reportDescriptorSize = 87;

  struct __attribute__((packed)) Report {
    uint8_t buttons;
    uint16_t x;
    uint16_t y;
    int8_t wheel;
    int8_t pan;
  };

  static const uint8_t reportDescriptor[reportDescriptorSize];

  USBHID hid;
  uint8_t buttonState = 0;
  uint16_t currentX = 0;
  uint16_t currentY = 0;

  void sendReport(int8_t wheel = 0, int8_t pan = 0) {
    Report report = {
      .buttons = buttonState,
      .x = currentX,
      .y = currentY,
      .wheel = wheel,
      .pan = pan,
    };
    hid.SendReport(HID_REPORT_ID_MOUSE, &report, sizeof(report));
  }

public:
  AbsoluteUSBHIDMouse(): hid() {
    static bool initialized = false;
    if (!initialized) {
      initialized = true;
      hid.addDevice(this, reportDescriptorSize);
    }
  }
};

AbsoluteUSBHIDMouse Mouse;

const uint8_t AbsoluteUSBHIDMouse::reportDescriptor[AbsoluteUSBHIDMouse::reportDescriptorSize] = {
  0x05, 0x01,
  0x09, 0x02,
  0xA1, 0x01,
  0x85, HID_REPORT_ID_MOUSE,
  0x09, 0x01,
  0xA1, 0x00,
  0x05, 0x09,
  0x19, 0x01,
  0x29, 0x05,
  0x15, 0x00,
  0x25, 0x01,
  0x95, 0x05,
  0x75, 0x01,
  0x81, 0x02,
  0x95, 0x01,
  0x75, 0x03,
  0x81, 0x03,
  0x05, 0x01,
  0x09, 0x30,
  0x09, 0x31,
  0x16, 0x00, 0x00,
  0x26, 0xFF, 0x7F,
  0x36, 0x00, 0x00,
  0x46, 0xFF, 0x7F,
  0x75, 0x10,
  0x95, 0x02,
  0x81, 0x02,
  0x09, 0x38,
  0x15, 0x81,
  0x25, 0x7F,
  0x75, 0x08,
  0x95, 0x01,
  0x81, 0x06,
  0x05, 0x0C,
  0x0A, 0x38, 0x02,
  0x15, 0x81,
  0x25, 0x7F,
  0x75, 0x08,
  0x95, 0x01,
  0x81, 0x06,
  0xC0,
  0xC0,
};

struct RuntimeConfig {
  String wifiSsid = WORK_AGENT_WIFI_SSID;
  String wifiPassword = WORK_AGENT_WIFI_PASSWORD;
  String apiToken = WORK_AGENT_API_TOKEN;
  uint16_t httpPort = WORK_AGENT_HTTP_PORT;
  uint16_t wsPort = WORK_AGENT_WS_PORT;
  uint16_t vdiWidth = WORK_AGENT_VDI_WIDTH;
  uint16_t vdiHeight = WORK_AGENT_VDI_HEIGHT;
};

RuntimeConfig cfg;
String serialLine;
uint32_t lastCommandAt = 0;
uint32_t lastWifiAttemptAt = 0;
bool emergencyStopActive = false;
bool httpStarted = false;
bool wsStarted = false;
bool mouseHomed = false;
int32_t mouseX = 0;
int32_t mouseY = 0;

bool hidReady() {
  return hidProbe.ready();
}

uint16_t normalizeAxis(int32_t value, uint16_t maxValue) {
  if (maxValue <= 1) return 0;
  int64_t scaled = static_cast<int64_t>(value) * HID_ABS_MAX;
  return static_cast<uint16_t>(scaled / static_cast<int64_t>(maxValue - 1));
}

int32_t clampX(int32_t x) {
  return constrain(x, 0, static_cast<int32_t>(cfg.vdiWidth) - 1);
}

int32_t clampY(int32_t y) {
  return constrain(y, 0, static_cast<int32_t>(cfg.vdiHeight) - 1);
}

bool checkBounds(int32_t x, int32_t y) {
  return x >= 0 && y >= 0 && x < cfg.vdiWidth && y < cfg.vdiHeight;
}

bool readIntField(JsonVariantConst payload, const char* key, int32_t& out) {
  JsonVariantConst value = payload[key];
  if (value.isNull()) return false;
  if (!(value.is<int>() || value.is<long>() || value.is<float>() || value.is<double>())) {
    return false;
  }
  out = static_cast<int32_t>(value.as<double>());
  return true;
}

uint8_t mouseButtonFromName(const String& button) {
  if (button == "right") return MOUSE_RIGHT;
  if (button == "middle") return MOUSE_MIDDLE;
  return MOUSE_LEFT;
}

void homeMouseToOrigin() {
  if (!hidReady()) return;
  Mouse.releaseAll();
  Mouse.moveTo(0, 0);
  mouseX = 0;
  mouseY = 0;
  mouseHomed = true;
  Serial.println("mouse-home:0,0:done");
}

void ensureMouseHomed() {
  if (!mouseHomed) {
    mouseHomed = true;
  }
}

void moveMouseTo(int32_t targetX, int32_t targetY) {
  if (!hidReady()) return;
  ensureMouseHomed();
  targetX = clampX(targetX);
  targetY = clampY(targetY);
  Mouse.moveTo(normalizeAxis(targetX, cfg.vdiWidth), normalizeAxis(targetY, cfg.vdiHeight));
  mouseX = targetX;
  mouseY = targetY;
}

void moveMouseSmoothTo(int32_t targetX, int32_t targetY, uint16_t minSteps = DRAG_MIN_STEPS) {
  if (!hidReady()) return;
  ensureMouseHomed();
  targetX = clampX(targetX);
  targetY = clampY(targetY);

  int32_t startX = mouseX;
  int32_t startY = mouseY;
  int32_t dx = targetX - startX;
  int32_t dy = targetY - startY;
  uint16_t distance = static_cast<uint16_t>(max(abs(dx), abs(dy)));
  uint16_t steps = max<uint16_t>(minSteps, static_cast<uint16_t>(distance / 24));
  int32_t lastX = startX;
  int32_t lastY = startY;

  for (uint16_t step = 1; step <= steps; ++step) {
    int32_t nextX = startX + (static_cast<int64_t>(dx) * step) / steps;
    int32_t nextY = startY + (static_cast<int64_t>(dy) * step) / steps;
    if (nextX == lastX && nextY == lastY) {
      continue;
    }
    Mouse.moveTo(normalizeAxis(nextX, cfg.vdiWidth), normalizeAxis(nextY, cfg.vdiHeight));
    mouseX = nextX;
    mouseY = nextY;
    lastX = nextX;
    lastY = nextY;
    delay(DRAG_STEP_DELAY_MS);
  }

  if (mouseX != targetX || mouseY != targetY) {
    moveMouseTo(targetX, targetY);
  }
}

void releaseMouseButtons() {
  Mouse.releaseAll();
}

void clickMouse(uint8_t button, int32_t x, int32_t y) {
  moveMouseTo(x, y);
  Mouse.press(button);
  delay(12);
  Mouse.release(button);
}

void mouseDown(uint8_t button, int32_t x, int32_t y) {
  moveMouseTo(x, y);
  Mouse.press(button);
}

void mouseUp(uint8_t button, int32_t x, int32_t y) {
  moveMouseTo(x, y);
  Mouse.release(button);
}

void dragMouse(uint8_t button, int32_t fromX, int32_t fromY, int32_t toX, int32_t toY) {
  moveMouseTo(fromX, fromY);
  Mouse.press(button);
  delay(20);
  moveMouseSmoothTo(toX, toY);
  delay(20);
  Mouse.release(button);
}

void scrollMouse(int32_t x, int32_t y, int32_t deltaX, int32_t deltaY) {
  moveMouseTo(x, y);
  while (deltaX != 0 || deltaY != 0) {
    int8_t pan = static_cast<int8_t>(constrain(deltaX, -127, 127));
    int8_t wheel = static_cast<int8_t>(constrain(deltaY, -127, 127));
    Mouse.moveTo(normalizeAxis(mouseX, cfg.vdiWidth), normalizeAxis(mouseY, cfg.vdiHeight), wheel, pan);
    deltaX -= pan;
    deltaY -= wheel;
  }
}

String lowerCopy(String s) {
  s.toLowerCase();
  return s;
}

bool isModifierName(const String& key) {
  String k = lowerCopy(key);
  return k == "control" || k == "ctrl" || k == "shift" || k == "alt" ||
         k == "meta" || k == "win" || k == "cmd";
}

uint8_t modifierCode(const String& key) {
  String k = lowerCopy(key);
  if (k == "control" || k == "ctrl") return KEY_LEFT_CTRL;
  if (k == "shift") return KEY_LEFT_SHIFT;
  if (k == "alt") return KEY_LEFT_ALT;
  return KEY_LEFT_GUI;
}

uint8_t keyCodeFromName(const String& key) {
  String k = lowerCopy(key);
  if (k == "enter" || k == "return") return KEY_RETURN;
  if (k == "escape" || k == "esc") return KEY_ESC;
  if (k == "tab") return KEY_TAB;
  if (k == "backspace") return KEY_BACKSPACE;
  if (k == "delete" || k == "del") return KEY_DELETE;
  if (k == "space") return ' ';
  if (k == "home") return KEY_HOME;
  if (k == "end") return KEY_END;
  if (k == "pageup") return KEY_PAGE_UP;
  if (k == "pagedown") return KEY_PAGE_DOWN;
  if (k == "insert") return KEY_INSERT;
  if (k == "arrowup" || k == "up") return KEY_UP_ARROW;
  if (k == "arrowdown" || k == "down") return KEY_DOWN_ARROW;
  if (k == "arrowleft" || k == "left") return KEY_LEFT_ARROW;
  if (k == "arrowright" || k == "right") return KEY_RIGHT_ARROW;
  if (k == "capslock") return KEY_CAPS_LOCK;
  if (k == "f1") return KEY_F1;
  if (k == "f2") return KEY_F2;
  if (k == "f3") return KEY_F3;
  if (k == "f4") return KEY_F4;
  if (k == "f5") return KEY_F5;
  if (k == "f6") return KEY_F6;
  if (k == "f7") return KEY_F7;
  if (k == "f8") return KEY_F8;
  if (k == "f9") return KEY_F9;
  if (k == "f10") return KEY_F10;
  if (k == "f11") return KEY_F11;
  if (k == "f12") return KEY_F12;
  if (key.length() == 1) return static_cast<uint8_t>(key[0]);
  return 0;
}

void systemStop() {
  Keyboard.releaseAll();
  releaseMouseButtons();
  emergencyStopActive = true;
}

bool executeCommand(const JsonDocument& doc, String& error) {
  const String type = doc["type"] | "";
  JsonVariantConst payload = doc["payload"];

  if (type.isEmpty() || payload.isNull()) {
    error = "bad_request";
    return false;
  }

  if (type == "system.stop") {
    systemStop();
    return true;
  }

  if (!hidReady()) {
    error = "usb_disconnected";
    return false;
  }

  emergencyStopActive = false;

  if (type == "mouse.move") {
    int32_t x = -1;
    int32_t y = -1;
    if (!readIntField(payload, "x", x) || !readIntField(payload, "y", y)) {
      error = "bad_request";
      return false;
    }
    if (!checkBounds(x, y)) { error = "out_of_bounds"; return false; }
    moveMouseTo(x, y);
    return true;
  }

  if (type == "mouse.click") {
    int32_t x = -1;
    int32_t y = -1;
    if (!readIntField(payload, "x", x) || !readIntField(payload, "y", y)) {
      error = "bad_request";
      return false;
    }
    if (!checkBounds(x, y)) { error = "out_of_bounds"; return false; }
    String button = payload["button"] | "left";
    clickMouse(mouseButtonFromName(button), x, y);
    return true;
  }

  if (type == "mouse.down") {
    int32_t x = -1;
    int32_t y = -1;
    if (!readIntField(payload, "x", x) || !readIntField(payload, "y", y)) {
      error = "bad_request";
      return false;
    }
    if (!checkBounds(x, y)) { error = "out_of_bounds"; return false; }
    String button = payload["button"] | "left";
    mouseDown(mouseButtonFromName(button), x, y);
    return true;
  }

  if (type == "mouse.up") {
    int32_t x = -1;
    int32_t y = -1;
    if (!readIntField(payload, "x", x) || !readIntField(payload, "y", y)) {
      error = "bad_request";
      return false;
    }
    if (!checkBounds(x, y)) { error = "out_of_bounds"; return false; }
    String button = payload["button"] | "left";
    mouseUp(mouseButtonFromName(button), x, y);
    return true;
  }

  if (type == "mouse.double_click") {
    int32_t x = -1;
    int32_t y = -1;
    if (!readIntField(payload, "x", x) || !readIntField(payload, "y", y)) {
      error = "bad_request";
      return false;
    }
    if (!checkBounds(x, y)) { error = "out_of_bounds"; return false; }
    clickMouse(MOUSE_LEFT, x, y);
    delay(55);
    clickMouse(MOUSE_LEFT, x, y);
    return true;
  }

  if (type == "mouse.drag") {
    int32_t fromX = -1;
    int32_t fromY = -1;
    int32_t toX = -1;
    int32_t toY = -1;
    if (!readIntField(payload, "fromX", fromX) ||
        !readIntField(payload, "fromY", fromY) ||
        !readIntField(payload, "toX", toX) ||
        !readIntField(payload, "toY", toY)) {
      error = "bad_request";
      return false;
    }
    if (!checkBounds(fromX, fromY) || !checkBounds(toX, toY)) { error = "out_of_bounds"; return false; }
    String button = payload["button"] | "left";
    dragMouse(mouseButtonFromName(button), fromX, fromY, toX, toY);
    return true;
  }

  if (type == "mouse.scroll") {
    int32_t x = -1;
    int32_t y = -1;
    int32_t deltaX = 0;
    int32_t deltaY = 0;
    if (!readIntField(payload, "x", x) || !readIntField(payload, "y", y)) {
      error = "bad_request";
      return false;
    }
    readIntField(payload, "deltaX", deltaX);
    readIntField(payload, "deltaY", deltaY);
    if (!checkBounds(x, y)) { error = "out_of_bounds"; return false; }
    scrollMouse(x, y, deltaX, deltaY);
    return true;
  }

  if (type == "keyboard.type") {
    const char* text = payload["text"] | "";
    Keyboard.print(text);
    return true;
  }

  if (type == "keyboard.key") {
    String key = payload["key"] | "";
    uint8_t code = isModifierName(key) ? modifierCode(key) : keyCodeFromName(key);
    if (code == 0) { error = "bad_request"; return false; }
    Keyboard.press(code);
    delay(10);
    Keyboard.release(code);
    return true;
  }

  if (type == "keyboard.hotkey") {
    JsonArrayConst keys = payload["keys"].as<JsonArrayConst>();
    if (keys.isNull() || keys.size() == 0) { error = "bad_request"; return false; }
    for (JsonVariantConst keyValue : keys) {
      String key = keyValue.as<String>();
      uint8_t code = isModifierName(key) ? modifierCode(key) : keyCodeFromName(key);
      if (code == 0) { Keyboard.releaseAll(); error = "bad_request"; return false; }
      Keyboard.press(code);
      delay(5);
    }
    delay(20);
    Keyboard.releaseAll();
    return true;
  }

  error = "bad_request";
  return false;
}

bool tokenEquals(const String& provided) {
  if (cfg.apiToken.isEmpty()) return true;
  if (provided.length() != cfg.apiToken.length()) return false;
  uint8_t diff = 0;
  for (size_t i = 0; i < provided.length(); ++i) diff |= provided[i] ^ cfg.apiToken[i];
  return diff == 0;
}

String responseJson(const String& id, const char* status, uint32_t durationMs, const char* error = nullptr) {
  JsonDocument doc;
  doc["id"] = id;
  doc["status"] = status;
  doc["durationMs"] = durationMs;
  if (error != nullptr) doc["error"] = error;
  String out;
  serializeJson(doc, out);
  return out;
}

String handleCommandJson(const String& raw, int& httpStatus) {
  JsonDocument doc;
  DeserializationError parseError = deserializeJson(doc, raw);
  String id = doc["id"] | "missing-id";

  if (parseError) {
    httpStatus = 400;
    return responseJson(id, "error", 0, "bad_request");
  }

  uint32_t started = millis();
  String error;
  bool ok = executeCommand(doc, error);
  uint32_t duration = millis() - started;
  lastCommandAt = millis();

  if (!ok) {
    httpStatus = (error == "out_of_bounds" || error == "bad_request") ? 400 : 500;
    return responseJson(id, "error", duration, error.c_str());
  }

  httpStatus = 200;
  return responseJson(id, "ok", duration);
}

void sendHttpJson(int code, const JsonDocument& doc) {
  String out;
  serializeJson(doc, out);
  httpServer.send(code, "application/json", out);
}

bool httpAuthorized() {
  return tokenEquals(httpServer.header("X-Api-Token"));
}

void handleStatus() {
  if (!httpAuthorized()) {
    JsonDocument doc;
    doc["ok"] = false;
    doc["error"] = "unauthorized";
    sendHttpJson(401, doc);
    return;
  }

  JsonDocument doc;
  doc["ok"] = true;
  doc["uptimeMs"] = millis();
  doc["queueDepth"] = 0;
  doc["fw"] = FW_VERSION;
  doc["ip"] = WiFi.localIP().toString();
  doc["rssi"] = WiFi.RSSI();
  doc["hidReady"] = hidReady();
  doc["mouseHomed"] = mouseHomed;
  doc["mouseX"] = mouseX;
  doc["mouseY"] = mouseY;
  doc["vdiWidth"] = cfg.vdiWidth;
  doc["vdiHeight"] = cfg.vdiHeight;
  doc["emergencyStop"] = emergencyStopActive;
  sendHttpJson(200, doc);
}

void handleCommand() {
  if (!httpAuthorized()) {
    JsonDocument doc;
    doc["id"] = "";
    doc["status"] = "error";
    doc["durationMs"] = 0;
    doc["error"] = "unauthorized";
    sendHttpJson(401, doc);
    return;
  }

  int status = 200;
  String out = handleCommandJson(httpServer.hasArg("plain") ? httpServer.arg("plain") : "", status);
  httpServer.send(status, "application/json", out);
}

void onWsEvent(uint8_t num, WStype_t type, uint8_t* payload, size_t length) {
  if (type == WStype_CONNECTED) {
    wsServer.sendTXT(num, "{\"event\":\"ready\"}");
    return;
  }

  if (type == WStype_TEXT) {
    String raw(reinterpret_cast<const char*>(payload), length);
    int status = 200;
    String out = handleCommandJson(raw, status);
    wsServer.sendTXT(num, out);
  }
}

void setupHttp() {
  if (httpStarted) return;
  const char* headerKeys[] = {"X-Api-Token"};
  httpServer.collectHeaders(headerKeys, 1);
  httpServer.on("/hid/status", HTTP_GET, handleStatus);
  httpServer.on("/hid/command", HTTP_POST, handleCommand);
  httpServer.onNotFound([]() {
    JsonDocument doc;
    doc["ok"] = false;
    doc["error"] = "not_found";
    sendHttpJson(404, doc);
  });
  httpServer.begin();
  httpStarted = true;
  Serial.println("http:started");
}

void setupWs() {
  if (wsStarted) return;
  wsServer.begin();
  const char* wsHeaderKeys[] = {"X-Api-Token"};
  wsServer.onValidateHttpHeader(
      [](String headerName, String headerValue) {
        if (headerName.equalsIgnoreCase("X-Api-Token")) return tokenEquals(headerValue);
        return true;
      },
      wsHeaderKeys,
      1);
  wsServer.onEvent(onWsEvent);
  wsStarted = true;
  Serial.println("ws:started");
}

void startWifi() {
  if (cfg.wifiSsid.isEmpty()) {
    Serial.println("wifi:skipped:no-ssid");
    return;
  }
  WiFi.mode(WIFI_STA);
  WiFi.setSleep(false);
  WiFi.begin(cfg.wifiSsid.c_str(), cfg.wifiPassword.c_str());
  lastWifiAttemptAt = millis();
  Serial.println("wifi:connecting");
}

void handleWifi() {
  if (cfg.wifiSsid.isEmpty()) return;

  if (WiFi.status() == WL_CONNECTED) {
    setupHttp();
    setupWs();
    return;
  }

  if (millis() - lastWifiAttemptAt >= WIFI_RECONNECT_MS) {
    WiFi.disconnect(false);
    WiFi.begin(cfg.wifiSsid.c_str(), cfg.wifiPassword.c_str());
    lastWifiAttemptAt = millis();
    Serial.println("wifi:reconnect");
  }
}

void loadConfig() {
  prefs.begin("work-agent", false);
  cfg.wifiSsid = prefs.getString("wifi_ssid", cfg.wifiSsid);
  cfg.wifiPassword = prefs.getString("wifi_pass", cfg.wifiPassword);
  cfg.apiToken = prefs.getString("api_token", cfg.apiToken);
  cfg.vdiWidth = prefs.getUShort("vdi_w", cfg.vdiWidth);
  cfg.vdiHeight = prefs.getUShort("vdi_h", cfg.vdiHeight);
  prefs.end();
}

void runSerialTestMove() {
  JsonDocument doc;
  doc["id"] = "serial-testmove-1";
  doc["type"] = "mouse.move";
  doc["payload"]["x"] = cfg.vdiWidth / 2;
  doc["payload"]["y"] = cfg.vdiHeight / 2;
  String error;
  bool ok = executeCommand(doc, error);
  Serial.println(ok ? "testmove:center:ok" : (String("testmove:center:error:") + error));

  doc["id"] = "serial-testmove-2";
  doc["payload"]["x"] = cfg.vdiWidth / 2 + cfg.vdiWidth / 8;
  doc["payload"]["y"] = cfg.vdiHeight / 2 + cfg.vdiHeight / 8;
  error = "";
  ok = executeCommand(doc, error);
  Serial.println(ok ? "testmove:offset:ok" : (String("testmove:offset:error:") + error));
}

void handleSerialLine(const String& line) {
  if (line == "help") {
    Serial.println("commands: help | status | home | testmove | cmd {json HidCommand}");
    return;
  }
  if (line == "status") {
    Serial.printf("fw=%s ip=%s wifi=%d http=%s ws=%s hid=%s homed=%s pos=%ld,%ld vdi=%ux%u emergency=%s\n",
                  FW_VERSION,
                  WiFi.localIP().toString().c_str(),
                  WiFi.status(),
                  httpStarted ? "true" : "false",
                  wsStarted ? "true" : "false",
                  hidReady() ? "true" : "false",
                  mouseHomed ? "true" : "false",
                  static_cast<long>(mouseX),
                  static_cast<long>(mouseY),
                  cfg.vdiWidth,
                  cfg.vdiHeight,
                  emergencyStopActive ? "true" : "false");
    return;
  }
  if (line == "home") {
    homeMouseToOrigin();
    return;
  }
  if (line == "testmove") {
    runSerialTestMove();
    return;
  }
  if (line.startsWith("cmd ")) {
    int status = 200;
    String out = handleCommandJson(line.substring(4), status);
    Serial.println(out);
    return;
  }
  if (!line.isEmpty()) Serial.println("unknown command; type help");
}

void handleSerial() {
  while (Serial.available() > 0) {
    char ch = static_cast<char>(Serial.read());
    if (ch == '\r') continue;
    if (ch == '\n') {
      String line = serialLine;
      serialLine = "";
      line.trim();
      handleSerialLine(line);
    } else if (serialLine.length() < 1024) {
      serialLine += ch;
    }
  }
}

void handleAutoHome() {
  static bool wasReady = false;
  bool ready = hidReady();

  if (!ready) {
    wasReady = false;
    mouseHomed = false;
    return;
  }

  if (ready && !wasReady) {
    mouseHomed = true;
    wasReady = true;
  }
}

void setup() {
  Serial.begin(115200);
  delay(250);
  loadConfig();

  Keyboard.begin();
  Mouse.begin();
  hidProbe.begin();
  USB.begin();

  startWifi();
  setupHttp();
  setupWs();

  lastCommandAt = millis();
  Serial.printf("work-agent ESP32 HID bridge %s ready. HTTP:%u WS:%u\n", FW_VERSION, cfg.httpPort, cfg.wsPort);
}

void loop() {
  handleSerial();
  handleAutoHome();
  handleWifi();

  httpServer.handleClient();
  wsServer.loop();

  if (millis() - lastCommandAt > HEARTBEAT_STOP_MS) {
    systemStop();
    lastCommandAt = millis();
  }
}
