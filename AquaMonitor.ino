/*
  AquaMonitor | ESP32-WROOM-32, SIM800L and Firebase Realtime Database

  Select ESP32 Dev Module (Espressif esp32 3.3.13).
  Install OneWire, DallasTemperature and ArduinoJson 7 in Library Manager.
  With the settings blank, open Serial Monitor at 115200 for a sensor-only test.
  Set USE_SIM800L to 0 to test Firebase over Wi-Fi instead of mobile data.

  In Firebase, enable Email/Password and create a dedicated device user.
  Use its email and password below. Keep the password out of public repos.
  Paste the project's Web API key and the Realtime Database root URL.
  For a NEW locked database use these rules, replacing DEVICE_UID with the
  UID from Authentication > Users. Merge only this branch into existing rules.
  Check that no broader parent rule already grants public access.

  {
    "rules": {
      "sensors": {
        "esp32_01": {
          "latest": {
            ".read": false,
            ".write": "auth != null && auth.uid === 'DEVICE_UID'",
            ".validate": "newData.hasChildren(['updatedAt','temperature','ph','tds','turbidity','mq135']) && newData.child('updatedAt').isNumber()"
          }
        }
      }
    }
  }

  Check readings in the Firebase console. This device writes only /latest.
  A dashboard needs its own authorized read rule.
*/

// ---------------------- User settings ----------------------
#define USE_SIM800L 1                  // 1 = SIM800L GPRS, 0 = Wi-Fi
const char APN[]             = "";     // Public internet APN from your SIM operator
const int  MODEM_BAUD        = 115200; // Use 9600 if the module is fixed at 9600
const char WIFI_SSID[]       = "";     // Only used with USE_SIM800L 0
const char WIFI_PASSWORD[]   = "";

const char DATABASE_URL[]    = "";     // e.g. https://PROJECT-default-rtdb.asia-southeast1.firebasedatabase.app
const char FIREBASE_API_KEY[]= "";     // Firebase project's Web API key
const char DEVICE_EMAIL[]    = "";
const char DEVICE_PASSWORD[] = "";

const unsigned long SAMPLE_MS = 5000;    // Local sampling interval
const unsigned long UPLOAD_MS = 60000;   // Target interval between successful upload starts

// Calibration uses the "sensor_mV" printed in Serial Monitor, BEFORE the divider.
// For pH, enter readings from two buffer solutions. Edit buffer values if needed.
// Leave calibration voltages at zero to show only electrical measurements.
const float PH_A = 7.00f, PH_A_MV = 0;
const float PH_B = 4.00f, PH_B_MV = 0;
// Use two certified turbidity standards spanning a narrow working range.
// Edit both NTU values to match your standards. No extrapolation outside them.
const float TURB_A_NTU = 0,   TURB_A_MV = 0;
const float TURB_B_NTU = 100, TURB_B_MV = 0;
// Set to false if your TDS module does not use the SEN0244 response curve.
const bool TDS_SEN0244 = true;
const float TDS_K = 1.0f;  // Calibration factor on temperature-corrected voltage
// -------------------- End user settings --------------------

#include <Arduino.h>
#include <OneWire.h>
#include <DallasTemperature.h>
#include <ArduinoJson.h>
#include <esp_http_client.h>
#include <esp_crt_bundle.h>
#include <time.h>
#if USE_SIM800L
  #include <PPP.h>
#else
  #include <WiFi.h>
#endif

constexpr uint8_t PIN_PH = 34, PIN_TDS = 35, PIN_TURBIDITY = 32, PIN_MQ135 = 33;
constexpr uint8_t PIN_DS18B20 = 4, MODEM_TX = 17, MODEM_RX = 16;
constexpr char DB_PATH[] = "/sensors/esp32_01/latest";
constexpr size_t PAYLOAD_SIZE = 1024;

OneWire oneWire(PIN_DS18B20);
DallasTemperature waterTemp(&oneWire);
QueueHandle_t latest = nullptr;
String dbRoot, idToken;
uint32_t signedInAt = 0;

struct AnalogSample {
  uint16_t raw;
  uint16_t adcMv;
  uint16_t sensorMv;
  bool inRange;
};

// Median filtering suppresses isolated spikes. Raw ADC counts and calibrated
// pin millivolts come from adjacent conversions. Both use 12-bit resolution.
uint16_t medianOf21(uint16_t *v) {
  for (int i = 1; i < 21; ++i) {
    uint16_t value = v[i];
    int j = i;
    while (j && v[j-1] > value) {
      v[j] = v[j-1];
      --j;
    }
    v[j] = value;
  }
  return v[10];
}

AnalogSample readAnalog(uint8_t pin, uint8_t dividerFactor) {
  uint16_t raw[21], mv[21];
  analogRead(pin);  // Discard first reading after switching channels.
  delay(2);
  for (int i = 0; i < 21; ++i) {
    raw[i] = analogRead(pin);
    mv[i] = analogReadMilliVolts(pin);
    delay(3);
  }
  AnalogSample a;
  a.raw = medianOf21(raw);
  a.adcMv = medianOf21(mv);
  a.sensorMv = a.adcMv * dividerFactor;
  a.inRange = a.raw > 0 && a.raw < 4095 && a.adcMv >= 150 && a.adcMv <= 3100;
  return a;
}

void addAnalog(JsonObject out, const AnalogSample &a) {
  out["raw"] = a.raw;
  out["adc_mV"] = a.adcMv;
  out["sensor_mV"] = a.sensorMv;
  out["adc_in_range"] = a.inRange;
}

// For turbidity, interpolate only between the standards. A linear pH slope
// can be used outside its buffers, but the extrapolated value is flagged.
void addCalibrated(JsonObject out, const AnalogSample &s, bool ph,
                   float mvA, float valueA, float mvB, float valueB) {
  addAnalog(out, s);
  if (!s.inRange) {
    out["status"] = "check_adc";
  } else if (mvA <= 0 || mvB <= 0 || fabsf(mvB - mvA) < 1 || valueA == valueB) {
    out["status"] = "needs_calibration";
  } else {
    float fraction = (s.sensorMv - mvA) / (mvB - mvA);
    float v = valueA + fraction * (valueB - valueA);
    bool outside = fraction < 0 || fraction > 1;
    if ((!ph && outside) || (ph && (v < 0 || v > 14)) || !isfinite(v)) {
      out["status"] = "outside_range";
      return;
    }
    out[ph ? "value" : "estimated_ntu"] = roundf(v * 100) / 100.0f;
    out["status"] = outside ? "extrapolated" : "ok";
  }
}

void addTds(JsonObject out, const AnalogSample &a, float tempC, bool tempOk) {
  addAnalog(out, a);
  if (!TDS_SEN0244) {
    out["status"] = "voltage_only";
    return;
  }
  if (!a.inRange || a.sensorMv > 2300 || TDS_K <= 0) {
    out["status"] = "check_adc_or_module";
    return;
  }
  if (tempOk && (tempC < 0 || tempC > 55)) {
    out["status"] = "temperature_out_of_range";
    return;
  }
  const float t = tempOk ? tempC : 25.0f;
  // DFRobot SEN0244 reference curve, normalized to 25 degrees Celsius.
  const float v = a.sensorMv * 0.001f * TDS_K / (1.0f + 0.02f * (t - 25.0f));
  const float ppm = ((133.42f * v - 255.86f) * v + 857.39f) * v * 0.5f;
  out["compensation_c"] = t;
  if (!isfinite(ppm) || ppm < 0 || ppm > 1000) {
    out["status"] = "outside_range";
    return;
  }
  out["estimated_ppm"] = (int)lroundf(ppm);
  out["status"] = tempOk ? "using_probe" : "assumed_25C";
}

void sampleSensors() {
  waterTemp.requestTemperatures();
  const float t = waterTemp.getTempCByIndex(0);
  const bool valid = isfinite(t) && t >= -55 && t <= 125;

  JsonDocument doc;
  doc["temperature"]["valid"] = valid;
  if (valid) doc["temperature"]["c"] = t;

  // 10k / 10k dividers halve three outputs. TDS is wired directly.
  addCalibrated(doc["ph"].to<JsonObject>(), readAnalog(PIN_PH, 2), true,
                PH_A_MV, PH_A, PH_B_MV, PH_B);
  addTds(doc["tds"].to<JsonObject>(), readAnalog(PIN_TDS, 1), t, valid);
  addCalibrated(doc["turbidity"].to<JsonObject>(), readAnalog(PIN_TURBIDITY, 2),
                false, TURB_A_MV, TURB_A_NTU, TURB_B_MV, TURB_B_NTU);
  addAnalog(doc["mq135"].to<JsonObject>(), readAnalog(PIN_MQ135, 2));
  // An MQ-135 responds to several gases. Voltage alone cannot identify a gas.
  doc["updatedAt"][".sv"] = "timestamp"; // Firebase fills in server time (ms).
  char body[PAYLOAD_SIZE] = {};
  if (doc.overflowed() || measureJson(doc) >= sizeof(body)) {
    Serial.println("Sensor report too large. Skipping this sample.");
    return;
  }
  serializeJson(doc, body, sizeof(body));
  Serial.println(body);
  if (latest) xQueueOverwrite(latest, body);  // Keep just the newest report.
}

bool configured() {
  dbRoot = DATABASE_URL;
  dbRoot.trim();
  while (dbRoot.endsWith("/")) dbRoot.remove(dbRoot.length() - 1);
  if (!dbRoot.startsWith("https://") ||
      !(dbRoot.endsWith(".firebaseio.com") || dbRoot.endsWith(".firebasedatabase.app"))) {
    Serial.println("Set DATABASE_URL to the full HTTPS Realtime Database root URL.");
    return false;
  }
  for (size_t i = 8; i < dbRoot.length(); ++i) {
    char c = dbRoot[i];
    if (!isAlphaNumeric(c) && c != '-' && c != '.') return false;
  }
  if (!FIREBASE_API_KEY[0] || !DEVICE_EMAIL[0] || !DEVICE_PASSWORD[0]) {
    Serial.println("Set FIREBASE_API_KEY, DEVICE_EMAIL and DEVICE_PASSWORD.");
    return false;
  }
#if USE_SIM800L
  if (!APN[0]) Serial.println("Enter your mobile operator's APN.");
  return APN[0] != 0;
#else
  if (!WIFI_SSID[0]) Serial.println("Enter your Wi-Fi SSID and password.");
  return WIFI_SSID[0] != 0;
#endif
}

bool connectNetwork() {
#if USE_SIM800L
  // The module must be powered on and the SIM unlocked. Use the built-in
  // PPP driver for data. The ESP32 handles TLS through its certificate bundle.
  static bool started = false;
  if (started && PPP.hasIP()) return true;
  if (started && PPP.mode() == ESP_MODEM_MODE_DATA) {
    if (!PPP.mode(ESP_MODEM_MODE_COMMAND)) {
      PPP.end();
      started = false;
    }
  }
  if (!started) {
    Serial.println("Starting SIM800L on UART2...");
    if (!PPP.setApn(APN) || !PPP.setPins(MODEM_TX, MODEM_RX) ||
        !PPP.begin(PPP_MODEM_SIM800, 2, MODEM_BAUD)) {
      Serial.println("No modem link. Check power, TX/RX, baud rate and SIM PIN.");
      return false;
    }
    started = true;
  }
  uint32_t start = millis();
  while (!PPP.attached()) {
    if (millis() - start >= 60000UL) {
      Serial.println("No 2G data attachment. Check SIM, plan, antenna and signal.");
      if (!PPP.sync()) {
        PPP.end();
        started = false;
      }
      return false;
    }
    delay(1000);
  }
  if (!PPP.mode(ESP_MODEM_MODE_DATA)) {
    Serial.println("Could not start GPRS data mode. Check APN and data service.");
    return false;
  }
  start = millis();
  while (!PPP.hasIP() && millis() - start < 45000UL) delay(250);
  if (!PPP.hasIP()) {
    Serial.println("GPRS did not get an IP address. Check APN.");
    return false;
  }
  Serial.println("GPRS connected.");
#else
  if (WiFi.status() == WL_CONNECTED) return true;
  WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  uint32_t start = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - start < 25000UL) delay(250);
  if (WiFi.status() != WL_CONNECTED) {
    Serial.println("Wi-Fi connection failed. Check 2.4 GHz SSID and password.");
    return false;
  }
  Serial.println("Wi-Fi connected.");
#endif
  return true;
}

// Capture response chunks without ever printing a password, token or URL.
esp_err_t receiveData(esp_http_client_event_t *event) {
  if (event->event_id == HTTP_EVENT_ON_DATA && event->user_data && event->data_len > 0) {
    String &body = *static_cast<String *>(event->user_data);
    if (body.length() + event->data_len <= 8192) {
      body.concat(static_cast<const char *>(event->data), event->data_len);
    }
  }
  return ESP_OK;
}

int sendHttps(const String &url, esp_http_client_method_t method,
              const char *body, String *response) {
  esp_http_client_config_t cfg = {};
  cfg.url = url.c_str();
  cfg.method = method;
  cfg.crt_bundle_attach = esp_crt_bundle_attach;
  cfg.disable_auto_redirect = true;
  cfg.timeout_ms = 45000;
  cfg.buffer_size_tx = 4096;  // Room for the Firebase ID token in the request URL
  cfg.event_handler = receiveData;
  cfg.user_data = response;
  esp_http_client_handle_t client = esp_http_client_init(&cfg);
  if (!client) return -1;

  esp_err_t err = esp_http_client_set_header(client, "Content-Type", "application/json");
  if (err == ESP_OK) err = esp_http_client_set_post_field(client, body, strlen(body));
  if (err == ESP_OK) err = esp_http_client_perform(client);
  int status = (err == ESP_OK) ? esp_http_client_get_status_code(client) : -1;
  esp_http_client_cleanup(client);
  if (err != ESP_OK) Serial.printf("HTTPS error: %s\n", esp_err_to_name(err));
  return status;
}

bool signIn() {
  if (idToken.length() && millis() - signedInAt < 55UL * 60UL * 1000UL) return true;
  idToken = "";
  JsonDocument credentials;
  credentials["email"] = DEVICE_EMAIL;
  credentials["password"] = DEVICE_PASSWORD;
  credentials["returnSecureToken"] = true;
  String request, response;
  serializeJson(credentials, request);
  String url = "https://identitytoolkit.googleapis.com/v1/accounts:signInWithPassword?key=";
  url += FIREBASE_API_KEY;
  int status = sendHttps(url, HTTP_METHOD_POST, request.c_str(), &response);
  if (status != 200) {
    Serial.printf("Firebase sign-in failed (HTTP %d). Check web API key and device user.\n", status);
    return false;
  }
  JsonDocument filter, result;
  filter["idToken"] = true;
  if (deserializeJson(result, response, DeserializationOption::Filter(filter)) ||
      !result["idToken"].is<const char *>()) {
    Serial.println("Firebase returned an invalid sign-in response.");
    return false;
  }
  idToken = result["idToken"].as<const char *>();
  signedInAt = millis();
  return idToken.length() > 0;
}

bool uploadLatest() {
  if (!connectNetwork()) return false;
#if CONFIG_MBEDTLS_HAVE_TIME_DATE
  // Cores that validate certificate dates need a working clock before TLS.
  if (time(nullptr) < 1704067200) {
    configTime(0, 0, "time.google.com", "pool.ntp.org");
    uint32_t start = millis();
    while (time(nullptr) < 1704067200 && millis() - start < 30000UL) delay(250);
    if (time(nullptr) < 1704067200) {
      Serial.println("Clock sync failed. Check NTP access.");
      return false;
    }
  }
#endif
  if (!signIn()) return false;
  // Take the freshest sample AFTER connecting, even on a slow GPRS link.
  char body[PAYLOAD_SIZE];
  if (xQueuePeek(latest, body, pdMS_TO_TICKS(10000)) != pdTRUE) return false;
  String url = dbRoot + DB_PATH + ".json?print=silent&auth=" + idToken;
  int status = sendHttps(url, HTTP_METHOD_PUT, body, nullptr);
  if (status == 204 || status == 200) {
    Serial.printf("Firebase OK (HTTP %d) %s\n", status, DB_PATH);
    return true;
  }
  if (status == 401 || status == 403) {
    idToken = "";
    Serial.println("Access denied. Check the UID and database rules for /sensors/esp32_01/latest.");
  }
  Serial.printf("Firebase write failed (HTTP %d).\n", status);
  return false;
}

// Network operations can take many seconds. They run separately from sampling.
void uploader(void *) {
  Network.begin();
  uint32_t backoffMs = 15000;
  for (;;) {
    uint32_t start = millis();
    if (uploadLatest()) {
      backoffMs = 15000;
      uint32_t elapsed = millis() - start;
      delay(elapsed < UPLOAD_MS ? UPLOAD_MS - elapsed : 1000);
    } else {
      Serial.printf("Retrying in %lu s.\n", (unsigned long)(backoffMs / 1000));
      delay(backoffMs);
      backoffMs = backoffMs < 150000 ? backoffMs * 2 : 300000;
    }
  }
}

void setup() {
  Serial.begin(115200);
  delay(500);
  Serial.println("\nAquaMonitor | ESP32 sensor node");
  analogReadResolution(12);
  analogSetAttenuation(ADC_11db);
  waterTemp.begin();
  if (!configured()) {
    Serial.println("Serial-only mode. Fill in User settings and upload again for Firebase.");
    return;
  }
  latest = xQueueCreate(1, PAYLOAD_SIZE);
  if (!latest || xTaskCreate(uploader, "Firebase", 16384, nullptr, 1, nullptr) != pdPASS) {
    Serial.println("Could not start uploader. Continuing with Serial only.");
    if (latest) vQueueDelete(latest);
    latest = nullptr;
  }
}

void loop() {
  const uint32_t start = millis();
  sampleSensors();
  const uint32_t elapsed = millis() - start;
  delay(elapsed < SAMPLE_MS ? SAMPLE_MS - elapsed : 10);
}
