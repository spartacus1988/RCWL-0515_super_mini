#include <Arduino.h>
#include <WebServer.h>
#include <WiFi.h>
#include <esp_attr.h>
#include <esp_mac.h>
#include <esp_system.h>

namespace {

// -----------------------------------------------------------------------------
// Hardware / user settings
// -----------------------------------------------------------------------------

constexpr uint8_t kSensorPin = 20;

// RCWL-0516/RCWL-0515 modules normally output HIGH while motion is detected.
// If your module outputs LOW on detection, change this to LOW.
constexpr uint8_t kSensorActiveLevel = HIGH;

// Built-in blue LED on the ESP32-C3 Super Mini is on GPIO8, active LOW.
constexpr uint8_t kLedPin = 8;
constexpr uint8_t kLedActiveLevel = LOW;

// The light turns on with motion and turns off after 5 minutes without motion.
// Every new motion signal restarts the 5-minute hold time.
constexpr uint32_t kLightHoldMs = 5UL * 60UL * 1000UL;
constexpr uint32_t kLightHoldSeconds = kLightHoldMs / 1000UL;

constexpr uint32_t kSampleIntervalMs = 200;
constexpr uint32_t kSerialHeartbeatMs = 1000;
constexpr uint32_t kSerialBaud = 115200;
constexpr uint32_t kSerialWaitMs = 2000;

// WPA2 requires a password of at least 8 characters.
constexpr char kApSsid[] = "RCWL-0515-ESP32";
constexpr char kApPassword[] = "presence123";
constexpr uint8_t kApChannel = 1;
constexpr uint8_t kApMaxClients = 4;

// Some ESP32-C3 Super Mini boards have a weak 3.3 V regulator and brown out at
// the default ~19.5 dBm TX power. That makes the AP unstable or invisible and
// can look like "wrong password" on the phone. 8.5 dBm is plenty for a room.
constexpr wifi_power_t kApTxPower = WIFI_POWER_8_5dBm;
constexpr uint32_t kApStatusIntervalMs = 5000;

// -----------------------------------------------------------------------------
// State
// -----------------------------------------------------------------------------

struct SensorState {
  bool presence;
  uint8_t rawLevel;
  uint32_t lastSampleMs;
  uint32_t lastChangeMs;
};

struct LightState {
  bool on;
  uint32_t turnedOnMs;    // when the light last changed off -> on
  uint32_t lastMotionMs;  // last sample with motion; hold time counts from here
};

WebServer g_server(80);
SensorState g_sensor = {false, LOW, 0, 0};
LightState g_light = {false, 0, 0};
uint32_t g_lastHeartbeatMs = 0;
uint32_t g_lastApStatusMs = 0;
int g_txQuarterDbm = 0;

// Survives software/brownout resets, so the log shows whether the board keeps
// rebooting when a phone connects.
constexpr uint32_t kRtcMagic = 0x0515C3A5UL;
RTC_NOINIT_ATTR uint32_t g_rtcMagic;
RTC_NOINIT_ATTR uint32_t g_rtcBootCount;

// -----------------------------------------------------------------------------
// Web page (stored in flash, no external resources)
// -----------------------------------------------------------------------------

const char kIndexHtml[] PROGMEM = R"rawliteral(<!DOCTYPE html>
<html lang="ru">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<title>Датчик присутствия RCWL-0515</title>
<style>
  :root {
    color-scheme: dark;
    --bg: #080d19;
    --border: #26344f;
    --text: #edf3ff;
    --muted: #94a7c8;
    --idle: #38bdf8;
    --active: #fb923c;
    --lamp: #fde047;
    --lamp-deep: #f59e0b;
    --ok: #34d399;
    --error: #f87171;
  }
  * { box-sizing: border-box; }
  body {
    margin: 0;
    min-height: 100vh;
    display: flex;
    align-items: center;
    justify-content: center;
    padding: 24px 16px;
    font-family: ui-sans-serif, system-ui, -apple-system, "Segoe UI", Roboto, Arial, sans-serif;
    color: var(--text);
    background: radial-gradient(circle at 50% 0%, #16223d 0%, var(--bg) 62%);
    transition: background 0.35s ease;
  }
  body.active {
    background: radial-gradient(circle at 50% 0%, #3d2617 0%, var(--bg) 62%);
  }
  .card {
    width: min(100%, 580px);
    padding: 28px;
    border: 1px solid var(--border);
    border-radius: 24px;
    background: linear-gradient(180deg, rgba(21, 31, 53, 0.97), rgba(13, 20, 36, 0.97));
    box-shadow: 0 24px 70px rgba(0, 0, 0, 0.45);
  }
  .eyebrow {
    color: var(--muted);
    font-size: 12px;
    font-weight: 700;
    letter-spacing: 0.12em;
    text-transform: uppercase;
  }
  .status-row {
    display: flex;
    align-items: center;
    gap: 18px;
    margin-top: 22px;
  }
  .dot {
    flex: 0 0 auto;
    width: 54px;
    height: 54px;
    border-radius: 50%;
    background: #64748b;
    box-shadow: 0 0 0 8px rgba(100, 116, 139, 0.14);
    transition: background 0.2s ease, box-shadow 0.2s ease;
  }
  body.has-data:not(.active) .dot {
    background: var(--idle);
    box-shadow: 0 0 0 8px rgba(56, 189, 248, 0.13), 0 0 28px rgba(56, 189, 248, 0.55);
  }
  body.has-data.active .dot {
    background: var(--active);
    box-shadow: 0 0 0 8px rgba(251, 146, 60, 0.16), 0 0 32px rgba(251, 146, 60, 0.65);
    animation: pulse 1.1s ease-in-out infinite;
  }
  @keyframes pulse {
    0%, 100% { transform: scale(1); }
    50% { transform: scale(1.07); }
  }
  .status {
    font-size: clamp(21px, 5vw, 29px);
    line-height: 1.15;
    font-weight: 800;
    letter-spacing: -0.02em;
  }
  .hint {
    min-height: 44px;
    margin: 12px 0 18px;
    color: var(--muted);
    font-size: 15px;
    line-height: 1.45;
  }
  .lamp-panel {
    display: flex;
    align-items: center;
    gap: 22px;
    margin-bottom: 16px;
    padding: 18px 20px;
    border: 1px solid rgba(255, 255, 255, 0.07);
    border-radius: 20px;
    background: rgba(255, 255, 255, 0.035);
    transition: border-color 0.25s ease, background 0.25s ease;
  }
  body.light-on .lamp-panel {
    border-color: rgba(253, 224, 71, 0.38);
    background: rgba(253, 224, 71, 0.07);
  }
  .lamp-dot {
    flex: 0 0 auto;
    width: 96px;
    height: 96px;
    border-radius: 50%;
    background: radial-gradient(circle at 35% 30%, #475569, #1e293b 70%);
    box-shadow: inset 0 0 0 1px rgba(255, 255, 255, 0.08);
    transition: background 0.25s ease, box-shadow 0.25s ease, transform 0.25s ease;
  }
  body.light-on .lamp-dot {
    background: radial-gradient(circle at 35% 30%, #fff7c2 0%, var(--lamp) 36%, var(--lamp-deep) 100%);
    box-shadow: 0 0 0 10px rgba(253, 224, 71, 0.13), 0 0 46px rgba(253, 224, 71, 0.75), inset 0 0 18px rgba(255, 255, 255, 0.55);
    transform: scale(1.03);
  }
  .lamp-info {
    min-width: 0;
  }
  .lamp-title {
    color: var(--muted);
    font-size: 12px;
    font-weight: 700;
    letter-spacing: 0.08em;
    text-transform: uppercase;
  }
  .lamp-status {
    margin: 4px 0 6px;
    font-size: clamp(20px, 4.5vw, 25px);
    line-height: 1.15;
    font-weight: 800;
    letter-spacing: -0.01em;
    transition: color 0.25s ease;
  }
  body.light-on .lamp-status {
    color: var(--lamp);
  }
  .lamp-timer {
    color: var(--muted);
    font-size: 14px;
    line-height: 1.55;
    font-variant-numeric: tabular-nums;
  }
  .grid {
    display: grid;
    grid-template-columns: repeat(2, minmax(0, 1fr));
    gap: 12px;
  }
  .metric {
    min-width: 0;
    padding: 14px 16px;
    border: 1px solid rgba(255, 255, 255, 0.06);
    border-radius: 16px;
    background: rgba(255, 255, 255, 0.035);
  }
  .label {
    margin-bottom: 6px;
    color: var(--muted);
    font-size: 12px;
    line-height: 1.3;
  }
  .value {
    font-size: 17px;
    font-weight: 700;
    font-variant-numeric: tabular-nums;
    overflow-wrap: anywhere;
  }
  .footer {
    display: flex;
    align-items: flex-start;
    gap: 9px;
    margin-top: 20px;
    color: var(--muted);
    font-size: 13px;
    line-height: 1.4;
  }
  .conn-dot {
    flex: 0 0 auto;
    width: 9px;
    height: 9px;
    margin-top: 4px;
    border-radius: 50%;
    background: #64748b;
  }
  .conn-dot.online {
    background: var(--ok);
    box-shadow: 0 0 10px rgba(52, 211, 153, 0.65);
  }
  .conn-dot.offline {
    background: var(--error);
    box-shadow: 0 0 10px rgba(248, 113, 113, 0.65);
  }
  @media (max-width: 420px) {
    .card { padding: 22px 18px; border-radius: 20px; }
    .grid { grid-template-columns: 1fr; }
    .dot { width: 46px; height: 46px; }
    .lamp-panel { gap: 16px; padding: 16px; }
    .lamp-dot { width: 84px; height: 84px; }
  }
</style>
</head>
<body>
<main class="card">
  <div class="eyebrow">RCWL-0515 • ESP32-C3 Super Mini</div>
  <div class="status-row">
    <div class="dot" aria-hidden="true"></div>
    <div id="status" class="status" role="status" aria-live="polite">Подключение…</div>
  </div>
  <p id="hint" class="hint">Ожидание данных от платы.</p>
  <div class="lamp-panel">
    <div class="lamp-dot" aria-hidden="true"></div>
    <div class="lamp-info">
      <div class="lamp-title">Свет • синий светодиод платы (GPIO8)</div>
      <div id="lamp-status" class="lamp-status" role="status" aria-live="polite">СВЕТ ВЫКЛЮЧЕН</div>
      <div id="lamp-timer" class="lamp-timer">С момента включения: —</div>
      <div id="lamp-remaining" class="lamp-timer">До выключения: —</div>
    </div>
  </div>
  <div class="grid">
    <div class="metric">
      <div class="label">Выход датчика (GPIO20)</div>
      <div id="raw" class="value">—</div>
    </div>
    <div class="metric">
      <div class="label">Последнее изменение</div>
      <div id="age" class="value">—</div>
    </div>
    <div class="metric">
      <div class="label">Свет с момента включения</div>
      <div id="light-on" class="value">—</div>
    </div>
    <div class="metric">
      <div class="label">До выключения света</div>
      <div id="light-left" class="value">—</div>
    </div>
    <div class="metric">
      <div class="label">Время работы платы</div>
      <div id="uptime" class="value">—</div>
    </div>
    <div class="metric">
      <div class="label">Обновление состояния</div>
      <div class="value">каждые 200 мс</div>
    </div>
  </div>
  <div class="footer">
    <span id="conn-dot" class="conn-dot"></span>
    <span id="conn-text">Подключение к http://192.168.4.1…</span>
  </div>
</main>
<script>
(() => {
  'use strict';

  const ui = {
    status: document.getElementById('status'),
    hint: document.getElementById('hint'),
    lampStatus: document.getElementById('lamp-status'),
    lampTimer: document.getElementById('lamp-timer'),
    lampRemaining: document.getElementById('lamp-remaining'),
    raw: document.getElementById('raw'),
    age: document.getElementById('age'),
    lightOn: document.getElementById('light-on'),
    lightLeft: document.getElementById('light-left'),
    uptime: document.getElementById('uptime'),
    connDot: document.getElementById('conn-dot'),
    connText: document.getElementById('conn-text')
  };

  let inFlight = false;
  let failures = 0;

  function formatSeconds(totalSeconds) {
    const safe = Math.max(0, totalSeconds);
    const days = Math.floor(safe / 86400);
    const hours = Math.floor((safe % 86400) / 3600);
    const minutes = Math.floor((safe % 3600) / 60);
    const seconds = safe % 60;
    if (days > 0) return days + ' д ' + hours + ' ч ' + minutes + ' мин';
    if (hours > 0) return hours + ' ч ' + minutes + ' мин';
    if (minutes > 0) return minutes + ' мин ' + seconds + ' с';
    return seconds + ' с';
  }

  function formatDuration(ms) {
    return formatSeconds(Math.floor(Math.max(0, ms) / 1000));
  }

  function formatRemaining(ms) {
    return formatSeconds(Math.ceil(Math.max(0, ms) / 1000));
  }

  function formatAge(ms) {
    if (ms < 1000) return 'только что';
    if (ms < 60000) return Math.floor(ms / 1000) + ' с назад';
    return formatDuration(ms) + ' назад';
  }

  function showOffline() {
    document.body.classList.remove('has-data', 'active', 'light-on');
    ui.status.textContent = 'НЕТ СВЯЗИ С ПЛАТОЙ';
    ui.hint.textContent = 'Плата не отвечает. Проверьте подключение к точке доступа Wi-Fi и адрес 192.168.4.1.';
    ui.lampStatus.textContent = 'НЕТ ДАННЫХ';
    ui.lampTimer.textContent = 'С момента включения: —';
    ui.lampRemaining.textContent = 'До выключения: —';
    ui.raw.textContent = '—';
    ui.age.textContent = '—';
    ui.lightOn.textContent = '—';
    ui.lightLeft.textContent = '—';
    ui.uptime.textContent = '—';
    ui.connDot.classList.remove('online');
    ui.connDot.classList.add('offline');
    ui.connText.textContent = 'Нет соединения с платой';
  }

  function render(state) {
    const active = Boolean(state.presence);
    const lightOn = Boolean(state.light);
    const lightElapsed = lightOn ? (Number(state.light_elapsed_ms) || 0) : 0;
    const holdRemaining = lightOn ? (Number(state.hold_remaining_ms) || 0) : 0;

    document.body.classList.add('has-data');
    document.body.classList.toggle('active', active);
    document.body.classList.toggle('light-on', lightOn);

    ui.status.textContent = active ? 'ДВИЖЕНИЕ ОБНАРУЖЕНО' : 'ДВИЖЕНИЯ НЕТ';
    ui.hint.textContent = active
      ? 'Датчик фиксирует движение в зоне обнаружения.'
      : (lightOn
        ? 'Движения нет. Свет продолжает гореть, таймер бездействия идёт.'
        : 'Датчик не обнаруживает движение.');

    ui.lampStatus.textContent = lightOn ? 'СВЕТ ВКЛЮЧЁН' : 'СВЕТ ВЫКЛЮЧЕН';
    ui.lampTimer.textContent = 'С момента включения: ' + formatDuration(lightElapsed);
    ui.lampRemaining.textContent = lightOn
      ? 'До выключения: ' + formatRemaining(holdRemaining)
      : 'До выключения: —';

    ui.raw.textContent = state.raw ? 'HIGH (1)' : 'LOW (0)';
    ui.age.textContent = formatAge(Number(state.last_change_age_ms) || 0);
    ui.lightOn.textContent = formatDuration(lightElapsed);
    ui.lightLeft.textContent = lightOn ? formatRemaining(holdRemaining) : '—';
    ui.uptime.textContent = formatDuration(Number(state.uptime_ms) || 0);

    ui.connDot.classList.remove('offline');
    ui.connDot.classList.add('online');
    ui.connText.textContent = 'Связь с платой есть • опрос каждые 200 мс';
  }

  async function poll() {
    if (inFlight) return;
    inFlight = true;
    const controller = new AbortController();
    const timeoutId = setTimeout(() => controller.abort(), 1500);

    try {
      const response = await fetch('/api/state', {
        cache: 'no-store',
        signal: controller.signal
      });
      if (!response.ok) throw new Error('HTTP ' + response.status);
      const state = await response.json();
      failures = 0;
      render(state);
    } catch (error) {
      failures += 1;
      if (failures >= 3) showOffline();
    } finally {
      clearTimeout(timeoutId);
      inFlight = false;
    }
  }

  poll();
  setInterval(poll, 200);
})();
</script>
</body>
</html>
)rawliteral";

// -----------------------------------------------------------------------------
// Logging
// -----------------------------------------------------------------------------

void logLine(uint32_t nowMs, const char* text) {
  char line[224];
  snprintf(line, sizeof(line), "[%6lu.%03lu] %s",
           static_cast<unsigned long>(nowMs / 1000UL),
           static_cast<unsigned long>(nowMs % 1000UL), text);
  Serial.println(line);
}

const char* resetReasonName(esp_reset_reason_t reason) {
  switch (reason) {
    case ESP_RST_POWERON: return "POWERON";
    case ESP_RST_EXT: return "EXTERNAL_PIN";
    case ESP_RST_SW: return "SOFTWARE";
    case ESP_RST_PANIC: return "PANIC";
    case ESP_RST_INT_WDT: return "INT_WDT";
    case ESP_RST_TASK_WDT: return "TASK_WDT";
    case ESP_RST_WDT: return "WDT";
    case ESP_RST_DEEPSLEEP: return "DEEPSLEEP";
    case ESP_RST_BROWNOUT: return "BROWNOUT";
    case ESP_RST_SDIO: return "SDIO";
    case ESP_RST_USB: return "USB";
    case ESP_RST_JTAG: return "JTAG";
    case ESP_RST_EFUSE: return "EFUSE";
    case ESP_RST_PWR_GLITCH: return "PWR_GLITCH";
    case ESP_RST_CPU_LOCKUP: return "CPU_LOCKUP";
    default: return "UNKNOWN";
  }
}

const char* disconnectReasonName(uint16_t reason) {
  switch (reason) {
    case 2: return "AUTH_EXPIRE";
    case 8: return "ASSOC_LEAVE";
    case 15: return "4WAY_HANDSHAKE_TIMEOUT";
    case 202: return "AUTH_FAIL";
    case 203: return "ASSOC_FAIL";
    case 204: return "HANDSHAKE_TIMEOUT";
    default: return "OTHER";
  }
}

// Runs in the network event task; keep it short and thread-safe.
void onWiFiEvent(arduino_event_id_t event, arduino_event_info_t info) {
  char line[180];
  const uint32_t now = millis();

  switch (event) {
    case ARDUINO_EVENT_WIFI_AP_START:
      logLine(now, "EVENT: AP started");
      break;

    case ARDUINO_EVENT_WIFI_AP_STOP:
      logLine(now, "EVENT: AP stopped");
      break;

    case ARDUINO_EVENT_WIFI_AP_STACONNECTED: {
      const auto& e = info.wifi_ap_staconnected;
      snprintf(line, sizeof(line), "EVENT: client connected mac=" MACSTR " aid=%u",
               MAC2STR(e.mac), static_cast<unsigned>(e.aid));
      logLine(now, line);
      break;
    }

    case ARDUINO_EVENT_WIFI_AP_STADISCONNECTED: {
      const auto& e = info.wifi_ap_stadisconnected;
      snprintf(line, sizeof(line),
               "EVENT: client disconnected mac=" MACSTR " aid=%u reason=%u (%s)",
               MAC2STR(e.mac), static_cast<unsigned>(e.aid),
               static_cast<unsigned>(e.reason), disconnectReasonName(e.reason));
      logLine(now, line);
      break;
    }

    case ARDUINO_EVENT_WIFI_AP_STAIPASSIGNED: {
      const auto& e = info.wifi_ap_staipassigned;
      IPAddress ip(e.ip.addr);
      snprintf(line, sizeof(line),
               "EVENT: client mac=" MACSTR " got IP %u.%u.%u.%u",
               MAC2STR(e.mac), ip[0], ip[1], ip[2], ip[3]);
      logLine(now, line);
      break;
    }

    default:
      break;
  }
}

void logState(const char* tag, uint32_t nowMs) {
  char line[128];
  snprintf(line, sizeof(line),
           "%s: %s | GPIO%u=%s | uptime=%lu.%03lus",
           tag,
           g_sensor.presence ? "MOTION DETECTED" : "NO MOTION",
           static_cast<unsigned>(kSensorPin),
           g_sensor.rawLevel == HIGH ? "HIGH" : "LOW",
           static_cast<unsigned long>(nowMs / 1000UL),
           static_cast<unsigned long>(nowMs % 1000UL));
  logLine(nowMs, line);
}

void logStatus(uint32_t nowMs) {
  const uint32_t lightOnForMs = g_light.on ? (nowMs - g_light.turnedOnMs) : 0;
  uint32_t holdLeftMs = 0;
  if (g_light.on) {
    const uint32_t sinceMotionMs = nowMs - g_light.lastMotionMs;
    holdLeftMs = sinceMotionMs < kLightHoldMs ? (kLightHoldMs - sinceMotionMs) : 0;
  }

  char line[192];
  snprintf(line, sizeof(line),
           "STATUS: %s | GPIO%u=%s | light=%s | on_for=%lu.%03lus | "
           "off_in=%lu.%03lus | uptime=%lu.%03lus",
           g_sensor.presence ? "MOTION DETECTED" : "NO MOTION",
           static_cast<unsigned>(kSensorPin),
           g_sensor.rawLevel == HIGH ? "HIGH" : "LOW",
           g_light.on ? "ON" : "OFF",
           static_cast<unsigned long>(lightOnForMs / 1000UL),
           static_cast<unsigned long>(lightOnForMs % 1000UL),
           static_cast<unsigned long>(holdLeftMs / 1000UL),
           static_cast<unsigned long>(holdLeftMs % 1000UL),
           static_cast<unsigned long>(nowMs / 1000UL),
           static_cast<unsigned long>(nowMs % 1000UL));
  logLine(nowMs, line);
}

// -----------------------------------------------------------------------------
// Sensor
// -----------------------------------------------------------------------------

void initializeSensor(uint32_t nowMs) {
  g_sensor.rawLevel = static_cast<uint8_t>(digitalRead(kSensorPin));
  g_sensor.presence = (g_sensor.rawLevel == kSensorActiveLevel);
  g_sensor.lastSampleMs = nowMs;
  g_sensor.lastChangeMs = nowMs;
  logState("INITIAL", nowMs);
}

void updateLight(uint32_t nowMs, bool motionStarted);

void sampleSensor(uint32_t nowMs) {
  g_sensor.rawLevel = static_cast<uint8_t>(digitalRead(kSensorPin));
  g_sensor.lastSampleMs = nowMs;

  const bool presence = (g_sensor.rawLevel == kSensorActiveLevel);
  bool motionStarted = false;
  if (presence != g_sensor.presence) {
    g_sensor.presence = presence;
    g_sensor.lastChangeMs = nowMs;
    logState("CHANGE", nowMs);
    motionStarted = presence;
  }
  updateLight(nowMs, motionStarted);
}

void initializeLight(uint32_t nowMs) {
  g_light.on = false;
  g_light.turnedOnMs = 0;
  g_light.lastMotionMs = 0;
  digitalWrite(kLedPin, !kLedActiveLevel);

  if (g_sensor.presence) {
    g_light.on = true;
    g_light.turnedOnMs = nowMs;
    g_light.lastMotionMs = nowMs;
    digitalWrite(kLedPin, kLedActiveLevel);
    char line[128];
    snprintf(line, sizeof(line),
             "LIGHT ON: sensor active at startup, hold timer %lu s",
             static_cast<unsigned long>(kLightHoldSeconds));
    logLine(nowMs, line);
  } else {
    logLine(nowMs, "LIGHT OFF: waiting for motion");
  }
}

// Called after every sensor sample. While the sensor output is active the hold
// timer is restarted, so the light turns off only after kLightHoldMs of no
// motion. The "since light on" timer starts on the off -> on transition and is
// cleared when the light turns off.
void updateLight(uint32_t nowMs, bool motionStarted) {
  if (g_sensor.presence) {
    g_light.lastMotionMs = nowMs;
    if (!g_light.on) {
      g_light.on = true;
      g_light.turnedOnMs = nowMs;
      digitalWrite(kLedPin, kLedActiveLevel);
      char line[128];
      snprintf(line, sizeof(line),
               "LIGHT ON: motion detected, hold timer %lu s",
               static_cast<unsigned long>(kLightHoldSeconds));
      logLine(nowMs, line);
    } else if (motionStarted) {
      char line[128];
      snprintf(line, sizeof(line),
               "HOLD RESET: new motion, off in %lu s",
               static_cast<unsigned long>(kLightHoldSeconds));
      logLine(nowMs, line);
    }
  } else if (g_light.on && (nowMs - g_light.lastMotionMs >= kLightHoldMs)) {
    g_light.on = false;
    g_light.turnedOnMs = 0;
    g_light.lastMotionMs = 0;
    digitalWrite(kLedPin, !kLedActiveLevel);
    char line[128];
    snprintf(line, sizeof(line),
             "LIGHT OFF: %lu s without motion, timer reset",
             static_cast<unsigned long>(kLightHoldSeconds));
    logLine(nowMs, line);
  }
}

// -----------------------------------------------------------------------------
// HTTP handlers
// -----------------------------------------------------------------------------

void handleRoot() {
  g_server.sendHeader("Cache-Control", "no-store, no-cache, must-revalidate");
  g_server.send_P(200, "text/html; charset=utf-8", kIndexHtml);
}

void handleState() {
  const uint32_t now = millis();
  const uint32_t lightElapsedMs = g_light.on ? (now - g_light.turnedOnMs) : 0;
  uint32_t holdRemainingMs = 0;
  if (g_light.on) {
    const uint32_t sinceMotionMs = now - g_light.lastMotionMs;
    holdRemainingMs = sinceMotionMs < kLightHoldMs ? (kLightHoldMs - sinceMotionMs) : 0;
  }

  char json[256];
  snprintf(json, sizeof(json),
           "{\"presence\":%s,\"raw\":%u,\"gpio\":%u,"
           "\"last_change_age_ms\":%lu,\"uptime_ms\":%lu,"
           "\"light\":%s,\"light_elapsed_ms\":%lu,"
           "\"hold_remaining_ms\":%lu,\"hold_timeout_ms\":%lu}",
           g_sensor.presence ? "true" : "false",
           static_cast<unsigned>(g_sensor.rawLevel),
           static_cast<unsigned>(kSensorPin),
           static_cast<unsigned long>(now - g_sensor.lastChangeMs),
           static_cast<unsigned long>(now),
           g_light.on ? "true" : "false",
           static_cast<unsigned long>(lightElapsedMs),
           static_cast<unsigned long>(holdRemainingMs),
           static_cast<unsigned long>(kLightHoldMs));

  g_server.sendHeader("Cache-Control", "no-store, no-cache, must-revalidate, max-age=0");
  g_server.send(200, "application/json; charset=utf-8", json);
}

void handleFavicon() {
  g_server.send(204, "text/plain", "");
}

void handleNotFound() {
  g_server.send(404, "text/plain; charset=utf-8", "404 Not Found");
}

void setupWebServer() {
  g_server.on("/", HTTP_GET, handleRoot);
  g_server.on("/api/state", HTTP_GET, handleState);
  g_server.on("/favicon.ico", HTTP_GET, handleFavicon);
  g_server.onNotFound(handleNotFound);
  g_server.begin();
}

}  // namespace

// -----------------------------------------------------------------------------
// Arduino entry points
// -----------------------------------------------------------------------------

void setup() {
  // Serial is routed to the native USB CDC port (COM4) via build flags in
  // platformio.ini, so UART0 pins (GPIO20/GPIO21) are not used for logging.
  Serial.begin(kSerialBaud);
  pinMode(kSensorPin, kSensorActiveLevel == HIGH ? INPUT_PULLDOWN : INPUT_PULLUP);
  pinMode(kLedPin, OUTPUT);
  digitalWrite(kLedPin, !kLedActiveLevel);

  const uint32_t waitStart = millis();
  while (!Serial && (millis() - waitStart) < kSerialWaitMs) {
    delay(10);
  }

  logLine(millis(), "RCWL-0515 presence sensor on ESP32-C3 Super Mini");
  logLine(millis(), "Serial: native USB CDC (COM4 on the host), 115200 baud");

  char line[200];
  const esp_reset_reason_t resetReason = esp_reset_reason();
  uint32_t bootCount = 1;
  if (g_rtcMagic == kRtcMagic) {
    bootCount = g_rtcBootCount + 1;
  }
  g_rtcMagic = kRtcMagic;
  g_rtcBootCount = bootCount;
  snprintf(line, sizeof(line), "BOOT: reset_reason=%s (%d), boot_count=%lu",
           resetReasonName(resetReason), static_cast<int>(resetReason),
           static_cast<unsigned long>(bootCount));
  logLine(millis(), line);

  initializeSensor(millis());
  initializeLight(millis());
  g_lastHeartbeatMs = millis();

  WiFi.onEvent(onWiFiEvent);
  WiFi.persistent(false);
  WiFi.mode(WIFI_AP);
  logLine(millis(), "Wi-Fi mode set to AP");

  // Lower the TX power before the AP starts: this both reduces peak current
  // (brownout protection on weak Super Mini regulators) and improves stability
  // on boards with a poorly tuned ceramic antenna.
  if (!WiFi.setTxPower(kApTxPower)) {
    logLine(millis(), "WARNING: failed to set Wi-Fi TX power limit");
  }
  g_txQuarterDbm = static_cast<int>(WiFi.getTxPower());
  snprintf(line, sizeof(line), "Wi-Fi TX power: %d.%02d dBm (raw=%d)",
           g_txQuarterDbm / 4, (g_txQuarterDbm % 4) * 25, g_txQuarterDbm);
  logLine(millis(), line);

  if (!WiFi.softAP(kApSsid, kApPassword, kApChannel, 0, kApMaxClients)) {
    logLine(millis(), "ERROR: failed to start Wi-Fi access point");
  } else {
    const IPAddress ip = WiFi.softAPIP();
    snprintf(line, sizeof(line),
             "Wi-Fi AP started: SSID=\"%s\", password=\"%s\", channel=%u",
             kApSsid, kApPassword, static_cast<unsigned>(kApChannel));
    logLine(millis(), line);

    snprintf(line, sizeof(line), "Open in browser: http://%u.%u.%u.%u/ (AP MAC %s)",
             static_cast<unsigned>(ip[0]),
             static_cast<unsigned>(ip[1]),
             static_cast<unsigned>(ip[2]),
             static_cast<unsigned>(ip[3]),
             WiFi.softAPmacAddress().c_str());
    logLine(millis(), line);
  }

  setupWebServer();
  g_lastApStatusMs = millis();
  logLine(millis(), "Web server started; page polls /api/state every 200 ms");
}

void loop() {
  g_server.handleClient();

  const uint32_t now = millis();

  if (now - g_sensor.lastSampleMs >= kSampleIntervalMs) {
    sampleSensor(now);
  }

  if (now - g_lastHeartbeatMs >= kSerialHeartbeatMs) {
    g_lastHeartbeatMs = now;
    logStatus(now);
  }

  if (now - g_lastApStatusMs >= kApStatusIntervalMs) {
    g_lastApStatusMs = now;
    const IPAddress ip = WiFi.softAPIP();
    char line[160];
    snprintf(line, sizeof(line),
             "AP: clients=%u ip=%u.%u.%u.%u tx=%d.%02d dBm",
             static_cast<unsigned>(WiFi.softAPgetStationNum()),
             static_cast<unsigned>(ip[0]),
             static_cast<unsigned>(ip[1]),
             static_cast<unsigned>(ip[2]),
             static_cast<unsigned>(ip[3]),
             g_txQuarterDbm / 4, (g_txQuarterDbm % 4) * 25);
    logLine(now, line);
  }

  delay(1);
}
