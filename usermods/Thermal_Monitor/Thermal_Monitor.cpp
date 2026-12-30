#include "wled.h"

/*
 * Thermal_Monitor usermod
 * - Reads ESP32 internal die temperature (indicative only)
 * - Estimates hottest 1m strip temperature via 1st-order RC thermal model
 * - Exposes ESP32 Temp, Strip Temp (est) and Strip Load (est) in WLED Info page
 * - Optional non-invasive scrolling red LED overlay when estimated temp exceeds threshold
 */

class ThermalMonitorUsermod : public Usermod {
  private:
    bool enabled = true;
    bool alertEnabled = true;
    bool alertActive = false;

    float alertThreshold = 62.0f;   // °C to activate red overlay
    float ambientTemp = 22.0f;      // °C reference room temperature
    float stripVoltage = 11.8f;     // V effective under load
    float rthPerMeter = 1.6f;       // °C/W for 1m strip in aluminum profile
    uint16_t tauSec = 240;          // s thermal time constant

    float espTemp = 0.0f;
    float stripTemp = 22.0f;
    float totalPowerW = 0.0f;
    float worstPowerW = 0.0f;

    unsigned long lastThermalMs = 0;
    unsigned long lastEspTempMs = 0;
    unsigned long lastOverlayTriggerMs = 0;
    bool initialized = false;

    static constexpr float HYSTERESIS_C = 5.0f;
    static constexpr unsigned long THERMAL_INTERVAL_MS = 1000;
    static constexpr unsigned long ESP_TEMP_INTERVAL_MS = 5000;
    static constexpr unsigned long OVERLAY_FRAME_MS = 30;

    static const char _name[];
    static const char _enabled[];
    static const char _alertEnabled[];
    static const char _alertThreshold[];
    static const char _ambientTemp[];
    static const char _stripVoltage[];
    static const char _rthPerMeter[];
    static const char _tauSec[];

    static float round1(float v) {
      return roundf(v * 10.0f) / 10.0f;
    }

    static bool isOutputActive() {
      if (briT == 0) return false;
      for (unsigned i = 0; i < strip.getSegmentsNum(); i++) {
        const Segment& seg = strip.getSegment(i);
        if (seg.isActive() && seg.on) return true;
      }
      return false;
    }

    void readEspTemp() {
#if defined(ARDUINO_ARCH_ESP32) && !defined(CONFIG_IDF_TARGET_ESP32S2)
      float raw = temperatureRead();
      if (!isfinite(raw)) return;
      if (espTemp <= 0.1f) espTemp = raw;
      else espTemp = espTemp * 0.7f + raw * 0.3f;
#else
      espTemp = -1.0f;
#endif
    }

    void updateThermalModel(unsigned long now) {
      float dt = (lastThermalMs == 0) ? 1.0f : (float)(now - lastThermalMs) / 1000.0f;
      lastThermalMs = now;
      if (dt <= 0.0f) return;
      if (dt > 5.0f) dt = 5.0f;

      float worstMeterMa = 0.0f;
      bool outputOn = isOutputActive();
      if (outputOn) {
        size_t numBusses = BusManager::getNumBusses();
        for (size_t i = 0; i < numBusses; i++) {
          Bus* bus = BusManager::getBus(i);
          if (!bus || !bus->isDigital() || !bus->isOk()) continue;
          uint16_t len = bus->getLength();
          if (len == 0) continue;
          float busMa = (float)bus->getUsedCurrent();
          // Estimate hottest 1m section: for 2m series (288 LEDs), first meter sees ~55% of power
          float meterMa = (len > 160) ? (busMa * (144.0f / (float)len) * 1.10f) : busMa;
          if (meterMa > worstMeterMa) worstMeterMa = meterMa;
        }
        totalPowerW = ((float)BusManager::_gMilliAmpsUsed / 1000.0f) * stripVoltage;
      } else {
        totalPowerW = 0.0f;
      }

      worstPowerW = (worstMeterMa / 1000.0f) * stripVoltage;

      float tau = (tauSec < 10) ? 10.0f : (float)tauSec;
      float targetTemp = ambientTemp + (rthPerMeter * worstPowerW);
      stripTemp += (dt / tau) * (targetTemp - stripTemp);

      if (!alertEnabled || !outputOn) {
        alertActive = false;
      } else if (!alertActive && stripTemp >= alertThreshold) {
        alertActive = true;
      } else if (alertActive && stripTemp <= (alertThreshold - HYSTERESIS_C)) {
        alertActive = false;
      }
    }

  public:
    void setup() override {
      stripTemp = ambientTemp;
      readEspTemp();
      unsigned long now = millis();
      lastThermalMs = now;
      lastEspTempMs = now;
      initialized = true;
    }

    void loop() override {
      if (!enabled || !initialized) {
        alertActive = false;
        return;
      }

      unsigned long now = millis();

      // Do NOT skip on strip.isUpdating() (at 85 FPS RMT is nearly always busy)
      if (now - lastThermalMs >= THERMAL_INTERVAL_MS) {
        updateThermalModel(now);
      }

      if (now - lastEspTempMs >= ESP_TEMP_INTERVAL_MS) {
        lastEspTempMs = now;
        readEspTemp();
      }

      // Keep scrolling red overlay animated even when underlying preset is Solid
      if (alertActive && alertEnabled && isOutputActive() && (now - lastOverlayTriggerMs >= OVERLAY_FRAME_MS)) {
        lastOverlayTriggerMs = now;
        strip.trigger();
      }
    }

    void handleOverlayDraw() override {
      if (!enabled || !alertEnabled || !alertActive || !isOutputActive()) return;

      size_t totalLen = strip.getLengthTotal();
      if (totalLen == 0) return;

      // Smooth scrolling red warning band (18 LEDs) without altering presets or segment state
      constexpr size_t BAND_LEN = 18;
      size_t head = (millis() / 12) % totalLen;

      for (size_t offset = 0; offset < BAND_LEN; offset++) {
        size_t idx = (head + totalLen - offset) % totalLen;
        uint8_t redVal = (uint8_t)(255 - (offset * 220) / BAND_LEN);
        strip.setPixelColor(idx, RGBW32(redVal, 0, 0, 0));
      }
    }

    void addToJsonInfo(JsonObject& root) override {
      if (!enabled) return;

      JsonObject user = root["u"];
      if (user.isNull()) user = root.createNestedObject("u");

      JsonArray espArr = user.createNestedArray(F("ESP32 Temp"));
      espArr.add(round1(espTemp));
      espArr.add(F(" °C"));

      JsonArray stripArr = user.createNestedArray(F("Strip Temp (est)"));
      stripArr.add(round1(stripTemp));
      stripArr.add(alertActive ? F(" °C [ALERT]") : F(" °C"));

      JsonArray loadArr = user.createNestedArray(F("Strip Load (est)"));
      loadArr.add(round1(totalPowerW));
      loadArr.add(F(" W"));
    }

    void addToConfig(JsonObject& root) override {
      JsonObject top = root.createNestedObject(FPSTR(_name));
      top[FPSTR(_enabled)] = enabled;
      top[FPSTR(_alertEnabled)] = alertEnabled;
      top[FPSTR(_alertThreshold)] = alertThreshold;
      top[FPSTR(_ambientTemp)] = ambientTemp;
      top[FPSTR(_stripVoltage)] = stripVoltage;
      top[FPSTR(_rthPerMeter)] = rthPerMeter;
      top[FPSTR(_tauSec)] = tauSec;
    }

    void appendConfigData() override {
      oappend(F("addInfo('Thermal Monitor:Alert Threshold', 1, '°C');"));
      oappend(F("addInfo('Thermal Monitor:Ambient Temp', 1, '°C');"));
      oappend(F("addInfo('Thermal Monitor:Strip Voltage', 1, 'V');"));
      oappend(F("addInfo('Thermal Monitor:Rth 1m', 1, '°C/W');"));
      oappend(F("addInfo('Thermal Monitor:Tau', 1, 's');"));
    }

    bool readFromConfig(JsonObject& root) override {
      JsonObject top = root[FPSTR(_name)];
      bool configComplete = !top.isNull();
      configComplete &= getJsonValue(top[FPSTR(_enabled)], enabled);
      configComplete &= getJsonValue(top[FPSTR(_alertEnabled)], alertEnabled);
      configComplete &= getJsonValue(top[FPSTR(_alertThreshold)], alertThreshold);
      configComplete &= getJsonValue(top[FPSTR(_ambientTemp)], ambientTemp);
      configComplete &= getJsonValue(top[FPSTR(_stripVoltage)], stripVoltage);
      configComplete &= getJsonValue(top[FPSTR(_rthPerMeter)], rthPerMeter);
      configComplete &= getJsonValue(top[FPSTR(_tauSec)], tauSec);

      alertThreshold = constrain(alertThreshold, 35.0f, 95.0f);
      ambientTemp = constrain(ambientTemp, 5.0f, 45.0f);
      stripVoltage = constrain(stripVoltage, 4.5f, 26.0f);
      rthPerMeter = constrain(rthPerMeter, 0.2f, 5.0f);
      if (tauSec < 10) tauSec = 10;
      if (tauSec > 1800) tauSec = 1800;

      if (!initialized) stripTemp = ambientTemp;
      return configComplete;
    }
};

const char ThermalMonitorUsermod::_name[] PROGMEM = "Thermal Monitor";
const char ThermalMonitorUsermod::_enabled[] PROGMEM = "Enabled";
const char ThermalMonitorUsermod::_alertEnabled[] PROGMEM = "Alert Enabled";
const char ThermalMonitorUsermod::_alertThreshold[] PROGMEM = "Alert Threshold";
const char ThermalMonitorUsermod::_ambientTemp[] PROGMEM = "Ambient Temp";
const char ThermalMonitorUsermod::_stripVoltage[] PROGMEM = "Strip Voltage";
const char ThermalMonitorUsermod::_rthPerMeter[] PROGMEM = "Rth 1m";
const char ThermalMonitorUsermod::_tauSec[] PROGMEM = "Tau";

static ThermalMonitorUsermod thermal_monitor;
REGISTER_USERMOD(thermal_monitor);
