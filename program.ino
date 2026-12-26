#include <OneWire.h>
#include <DallasTemperature.h>
#include <ArduinoJson.h>

// ==========================================
// KONFIGURACJA TRYBU PRACY I PINÓW
// ==========================================
#define SIMULATION_MODE true   // Zmień na false, gdy podepniesz sondy DS18B20

#define ONE_WIRE_BUS 4         // Pin D4 (GPIO 4) dla 4x DS18B20
#define HEATER_PIN 26          // Pin D26 (GPIO 26) -> KSD301 -> SSR (+)
#define ONBOARD_LED 2          // Wbudowana niebieska dioda na ESP32 (do podglądu PWM na biurku)

OneWire oneWire(ONE_WIRE_BUS);
DallasTemperature sensors(&oneWire);

// Docelowe adresy 4 sond (uzupełnisz po skanowaniu)
DeviceAddress addrUnderMalt = { 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00 }; // 1: Pod słodem (główna)
DeviceAddress addrOverMalt  = { 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00 }; // 2: Nad słodem
DeviceAddress addrHeaterOut = { 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00 }; // 3: Za grzałkami
DeviceAddress addrRecirc    = { 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00 }; // 4: Rura recyrkulacji

// ==========================================
// HARMONOGRAM SUSZENIA (4 ETAPY)
// ==========================================
struct DryingStage {
  const char* name;
  float targetTemp;
  unsigned long durationSec;
};

DryingStage stages[4] = {
  { "1. Wiedniecie",           42.0, 12UL * 3600UL }, // 0-12h (42°C)
  { "2. Faza przejsciowa",     60.0,  5UL * 3600UL }, // 12-17h (60°C)
  { "3. Dosuszanie wlasciwe",  82.0,  4UL * 3600UL }, // 17-21h (82°C)
  { "4. Chlodzenie",            0.0,  1UL * 3600UL }  // 21-22h (0°C - grzałki OFF)
};

// Zmienne stanu procesu
int currentStage = 0;               // 0..3 (4 = zakończono)
bool isRunning = true;              // Startuje automatycznie po podaniu zasilania
unsigned long stageElapsedSec = 0;
unsigned long totalElapsedSec = 0;
float activeTargetTemp = stages[0].targetTemp;

// Zmienne temperatur
float tUnder = 22.0, tOver = 21.0, tHeater = 22.0, tRecirc = 21.0;

// Wolny PWM 10s (okno czasowe 10 000 ms)
const unsigned long PWM_WINDOW_MS = 10000;
unsigned long windowStartTime = 0;
float heaterPowerPct = 0.0;         // Moc 0..100%
bool heaterState = false;

// Timery nieblokujące
unsigned long lastSecondTick = 0;
String serialBuffer = "";

// ==========================================
// FUNKCJE POMOCNICZE
// ==========================================
void goToStage(int newStage) {
  if (newStage < 0) newStage = 0;
  if (newStage >= 4) {
    currentStage = 4;
    isRunning = false;
    activeTargetTemp = 0.0;
    heaterPowerPct = 0.0;
    return;
  }
  currentStage = newStage;
  stageElapsedSec = 0;
  activeTargetTemp = stages[currentStage].targetTemp;
  isRunning = true;
}

void updateTemperatures() {
  if (SIMULATION_MODE) {
    // Prosta symulacja bezwładności cieplnej na biurku
    float ambient = 21.0;
    float heatGain = (heaterPowerPct / 100.0) * 0.35; // Szybkość nagrzewania w symulacji
    float coolLoss = (tUnder - ambient) * 0.004;
    
    tUnder += (heatGain - coolLoss);
    tHeater = tUnder + (heaterPowerPct / 100.0) * 14.0;
    tOver = tUnder - 2.5 + (stageElapsedSec > 30 ? 1.5 : 0.0);
    tRecirc = tOver - 1.0;
  } else {
    sensors.requestTemperatures();
    float r1 = sensors.getTempC(addrUnderMalt);
    float r2 = sensors.getTempC(addrOverMalt);
    float r3 = sensors.getTempC(addrHeaterOut);
    float r4 = sensors.getTempC(addrRecirc);

    if (r1 > -100.0) tUnder = r1;
    if (r2 > -100.0) tOver = r2;
    if (r3 > -100.0) tHeater = r3;
    if (r4 > -100.0) tRecirc = r4;
  }
}

void computeHeaterControl() {
  // Zabezpieczenie: w etapie chłodzenia, po zakończeniu lub przy temp. za grzałkami > 92°C -> wyłącz grzanie
  if (!isRunning || currentStage >= 3 || activeTargetTemp <= 0.0 || tHeater > 92.0) {
    heaterPowerPct = 0.0;
    return;
  }

  // Regulator proporcjonalny (pasmo proporcjonalności 4.0°C)
  // Gdy błąd >= 4°C -> 100% mocy; gdy błąd = 2°C -> 50% mocy; gdy osiągnięto cel -> 0%
  float error = activeTargetTemp - tUnder;
  if (error <= 0.0) {
    heaterPowerPct = 0.0;
  } else if (error >= 4.0) {
    heaterPowerPct = 100.0;
  } else {
    heaterPowerPct = (error / 4.0) * 100.0;
  }
}

void updateSlowPWM() {
  unsigned long now = millis();
  if (now - windowStartTime >= PWM_WINDOW_MS) {
    windowStartTime += PWM_WINDOW_MS;
  }

  unsigned long onTimeMs = (unsigned long)((heaterPowerPct / 100.0) * PWM_WINDOW_MS);
  
  // Ochrona przed mikro-impulsami SSR poniżej 300 ms
  if (onTimeMs < 300) {
    heaterState = false;
  } else if (onTimeMs > (PWM_WINDOW_MS - 300)) {
    heaterState = true;
  } else {
    heaterState = (now - windowStartTime) < onTimeMs;
  }

  digitalWrite(HEATER_PIN, heaterState ? HIGH : LOW);
  digitalWrite(ONBOARD_LED, heaterState ? HIGH : LOW);
}

void processSerialCommands() {
  while (Serial.available() > 0) {
    char c = (char)Serial.read();
    if (c == '\n') {
      serialBuffer.trim();
      if (serialBuffer.length() > 0) {
        JsonDocument doc;
        DeserializationError err = deserializeJson(doc, serialBuffer);
        if (!err) {
          const char* cmd = doc["cmd"];
          if (cmd != nullptr) {
            // 1. Przeskok do dowolnego etapu (0..3)
            if (strcmp(cmd, "SET_STAGE") == 0) {
              int st = doc["stage"] | 0;
              goToStage(st);
            }
            // 2. Nadpisanie temperatury zadanej w locie
            else if (strcmp(cmd, "SET_TEMP") == 0) {
              activeTargetTemp = doc["temp"] | activeTargetTemp;
            }
            // 3. Zmiana pozostałego czasu bieżącego etapu (w minutach)
            else if (strcmp(cmd, "SET_REMAINING_MIN") == 0) {
              unsigned long newRemSec = (unsigned long)(doc["minutes"] | 60) * 60UL;
              if (currentStage < 4) {
                stages[currentStage].durationSec = stageElapsedSec + newRemSec;
              }
            }
            // 4. Pauza / Wznowienie
            else if (strcmp(cmd, "SET_RUN") == 0) {
              isRunning = doc["run"] | true;
            }
          }
        }
      }
      serialBuffer = "";
    } else {
      serialBuffer += c;
    }
  }
}

void sendTelemetryJSON() {
  JsonDocument doc;
  doc["sim"] = SIMULATION_MODE;
  doc["run"] = isRunning;
  doc["stage"] = currentStage;
  doc["stageName"] = (currentStage < 4) ? stages[currentStage].name : "Zakonczono";
  doc["stageElapsed"] = stageElapsedSec;
  doc["stageTotal"] = (currentStage < 4) ? stages[currentStage].durationSec : 0;
  doc["totalElapsed"] = totalElapsedSec;

  doc["tTarget"] = round(activeTargetTemp * 10.0) / 10.0;
  doc["tUnder"]  = round(tUnder * 10.0) / 10.0;
  doc["tOver"]   = round(tOver * 10.0) / 10.0;
  doc["tHeater"] = round(tHeater * 10.0) / 10.0;
  doc["tRecirc"] = round(tRecirc * 10.0) / 10.0;

  doc["powerPct"] = (int)round(heaterPowerPct);
  doc["heaterOn"] = heaterState;

  serializeJson(doc, Serial);
  Serial.println(); // Znak nowej linii kończy ramkę JSON
}

// ==========================================
// SETUP I GŁÓWNA PĘTLA
// ==========================================
void setup() {
  Serial.begin(115200);
  pinMode(HEATER_PIN, OUTPUT);
  pinMode(ONBOARD_LED, OUTPUT);
  digitalWrite(HEATER_PIN, LOW);
  digitalWrite(ONBOARD_LED, LOW);

  if (!SIMULATION_MODE) {
    sensors.begin();
    sensors.setResolution(12); // Rozdzielczość 0.0625°C
  }

  windowStartTime = millis();
  lastSecondTick = millis();
}

void loop() {
  processSerialCommands();
  updateSlowPWM();

  // Co 1000 ms: odczyt czujników, logika harmonogramu, wysyłka JSON
  if (millis() - lastSecondTick >= 1000) {
    lastSecondTick += 1000;

    updateTemperatures();
    computeHeaterControl();

    if (isRunning && currentStage < 4) {
      stageElapsedSec++;
      totalElapsedSec++;

      if (stageElapsedSec >= stages[currentStage].durationSec) {
        goToStage(currentStage + 1);
      }
    }

    sendTelemetryJSON();
  }
}
