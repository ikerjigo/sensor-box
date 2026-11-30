/**
 * ESP32-S3 Sensor Box: Microphone + DHT11 + MQ135 + Speaker + OLED
 * - Analog microphone (electret) on GPIO7
 * - DHT11 temperature/humidity on GPIO15 (tolerant custom reader)
 * - MQ135 gas sensor (AO via voltage divider) on GPIO17
 * - PWM speaker on GPIO13
 * - I2C OLED display (SSD1306 128x64): SDA on GPIO10, SCL on GPIO9
 *
 * Mic detection uses hramos's "max + average confirmation" window:
 * a short window tracks max/min/sum; if the max clears the threshold, the
 * average decides whether to trigger, so a single spike alone won't fire it.
 * The electret module has a DC bias, so samples are first converted to their
 * deviation from a slowly-tracked baseline before applying that logic.
 * raw peak-to-peak is kept only as a diagnostic value.
 */

#include <Arduino.h>
#include <Wire.h>

#include <Adafruit_GFX.h>
#include <Adafruit_SSD1306.h>
#include <WiFi.h>
#include "web_portal.h"
#include "alert_log.h"

/** Forward declarations */
void micPullTest();
void scanAdcPins();
void scanDhtPins();
void playTone(uint32_t hz, uint32_t ms);
bool confirmAlert(bool outOfRange, uint8_t &count, uint8_t needed);
const char* currentAlertLabel();
void stopSpeaker(uint32_t now);
bool micMuted(uint32_t now);

/** Definición de pines */
#define VOLUME_SENSOR_PIN 7   // Entrada ADC del módulo de micrófono electret
#define TEMP_HUMIDITY_PIN 15  // Pin de datos del DHT11
#define GAS_SENSOR_PIN 17      // Entrada ADC del MQ135 (módulo Flying-Fish, pin AO).
                              // IMPORTANTE: debe ser un pin ADC1 (GPIO1..10). Antes estaba en
                              // GPIO18, que es ADC2, y ADC2 no es fiable con la WiFi activa
                              // (lecturas a 0 o erróneas). Hay que mover el cable del divisor a GPIO5.
#define SPEAKER_PIN 13        // Pin de control PWM del altavoz
#define OLED_SDA 10           // Línea de datos I2C de la OLED (SDA)
#define OLED_SCL 9            // Línea de reloj I2C de la OLED (SCL)

/** OLED (SSD1306) configuration */
#define SCREEN_WIDTH 128      // OLED width in pixels
#define SCREEN_HEIGHT 64      // OLED height in pixels (change to 32 for the short version)
#define OLED_RESET -1         // No dedicated reset pin (share Arduino reset)
#define OLED_ADDR_DEFAULT 0x3C // Fallback 7-bit address (0x78 on the silkscreen)

/** Configuración de la OLED (SSD1306) */
#define SCREEN_WIDTH 128      // Ancho de la OLED en píxeles
#define SCREEN_HEIGHT 64      // Alto de la OLED en píxeles (cambiar a 32 para la versión corta)
#define OLED_RESET -1         // Sin pin de reset dedicado (comparte el reset del Arduino)
#define OLED_ADDR_DEFAULT 0x3C // Dirección 7 bits de reserva (0x78 en el serigrafiado)

/** Constantes del ADC */
#define ADC_RESOLUTION 4095.0   // Valor máximo del ADC de 12 bits del ESP32-S3
#define VREF 3.3                // Tensión de referencia en voltios

/**
 * Detección de ruido: constantes internas. Los ajustes principales (MIC_TOPE,
 * MIC_TOPE_MARGEN, MIC_LECTURA_MS y MIC_BLOQUE_MS) están arriba del todo.
 */
#define MIC_TOPE          800.0f  // TOPE: nivel a partir del cual pita (cuentas RMS del ADC)
#define MIC_TOPE_MARGEN    5.0f  // Una media hasta este valor POR DEBAJO del tope se sube al tope
#define MIC_LECTURA_MS      20   // Duración de cada lectura del micrófono (ms)
#define MIC_BLOQUE_MS      100   // Cada cuántos ms se cierra un bloque y se decide (múltiplo de MIC_LECTURA_MS)
#define MIC_BLOQUE_LECTURAS (MIC_BLOQUE_MS / MIC_LECTURA_MS)  // Lecturas por bloque

#define MIC_LOW_CUTOFF_HZ 400.0f    // Frecuencia de corte del refuerzo de graves (Hz)
#define MIC_LOW_BOOST 3.0f          // Ganancia de los graves (1.0 = desactivado)
#define MIC_SAMPLE_US 100           // Periodo de muestreo fijo (us)
#define MIC_WINDOW_SAMPLES ((int)((MIC_LECTURA_MS * 1000UL) / MIC_SAMPLE_US))  // Muestras por lectura

/** Configuración del MQ135 */
#define GAS_VCC 5.0             // Tensión de alimentación del módulo MQ135 (V)
#define GAS_DIVIDER_RATIO 2.0   // Divisor de tensión: 10k+10k = /2; multiplicar por 2 para obtener la tensión del módulo
#define GAS_RO_CLEAN_AIR 10000.0 // Ro aproximada en aire limpio (ohmios); necesita calibración
#define GAS_RL 10000.0          // Resistencia de carga del módulo (ohmios)

/**
 * Umbrales del índice de calidad del aire sobre Rs/Ro (a menor cociente,
 * más gas y peor aire). Great >= 0.55, Good >= 0.35, Bad >= 0.20; el resto es
 * Worse. Se bajaron para que el aire limpio (~0.45 aquí) no marque "Bad";
 * ajústalos según tu sensor.
 */
#define AQ_GREAT_THRESHOLD 0.55
#define AQ_GOOD_THRESHOLD  0.35
#define AQ_BAD_THRESHOLD   0.20

/**
 * Umbrales de alerta de los sensores. Cuando un valor sale de estos rangos se
 * muestra una alerta en la OLED y suena el altavoz, igual que con el ruido.
 * Ajústalos a tu entorno.
 */
#define TEMP_HIGH_C     30.0f   // Temperatura máxima antes de alertar (ºC)
#define TEMP_LOW_C       1.0f   // Temperatura mínima antes de alertar (ºC)
#define HUM_HIGH_PCT    70.0f   // Humedad máxima antes de alertar (%)
#define HUM_LOW_PCT     1.0f   // Humedad mínima antes de alertar (%)
#define GAS_ALERT_RATIO  0.20f  // Rs/Ro por debajo del cual se alerta (aire "Worse")

/** Sequence limits */
#define MAX_STEPS 32            // Max steps in a beep sequence

/** Read scheduling (decoupled, non-blocking) */
const uint32_t MIC_INTERVAL_MS = MIC_LECTURA_MS; // Cada cuánto se hace una lectura del micro (ms): una tras otra, sin huecos
const uint32_t MIC_WINDOW_MS = 20;     // Mic sampling window length (ms)
const uint32_t DHT_INTERVAL_MS = 2000; // How often the DHT11 is read (ms)
const uint32_t DHT_RETRY_MS = 1000;    // Wait before retrying a failed DHT read (ms)
const uint32_t GAS_INTERVAL_MS = 1000; // How often the MQ135 is read (ms)
const uint32_t PRINT_INTERVAL_MS = 1000; // How often all values are printed together (ms)
const uint32_t DISPLAY_SWITCH_MS = 2000; // How often the OLED switches value pairs (ms)
const uint32_t DISPLAY_REFRESH_MS = 150; // How often the OLED is redrawn (ms) - enables flashing
const uint32_t DISPLAY_REFRESH_ALERT_MS = 100; // Refresh while alert flashes (ms)
const uint32_t DISPLAY_REFRESH_NORMAL_MS = 500; // Refresh in normal pages (ms)
const uint32_t ALERT_FLASH_MS = 200;     // Alert flash half-period (ms)
const uint32_t ALERT_HOLD_MS = 5000;     // Alarm stays active this long after last noise (ms)
const uint32_t SPEAKER_GUARD_MS = 400;   // Ignore mic this long after a beep ends (ms)
const uint32_t BEEP_GAP_MS = 1500;       // Silence between beep sequences (ms)
const uint32_t MIC_WARMUP_MS = 5000;      // Microphone warmup: don't alert at startup (ms)
const uint8_t MAX_READ_RETRIES = 3;    // Retry attempts for DHT reads
const uint8_t SENSOR_ALERT_CONFIRM = 2;  // Sensor alert confirmations needed

/** OLED display mode: 0 = alternate pages, 1 = mic-only page */
#define OLED_SOLO_MIC 0

/** DHT sensor type */
#define DHT_TYPE 11

#define DHT_ERR_OK 0
#define DHT_ERR_NO_START_LOW -1
#define DHT_ERR_NO_START_HIGH -2
#define DHT_ERR_NO_BIT_LOW -3
#define DHT_ERR_NO_BIT_HIGH -4
#define DHT_ERR_CHECKSUM -5
#define DHT_ERR_RANGE -6

/** LEDC channel for speaker (ESP32 Arduino core v2 API) */
#define SPK_CH 0

int lastDhtError = DHT_ERR_OK;
uint8_t lastDhtBytes[5] = {0, 0, 0, 0, 0};

/** OLED display instance */
Adafruit_SSD1306 display(SCREEN_WIDTH, SCREEN_HEIGHT, &Wire, OLED_RESET);
uint8_t oledAddr = OLED_ADDR_DEFAULT; // Actual address, set by the I2C scan

/** Estado del secuenciador de pitidos */
struct Step { uint32_t hz; uint32_t ms; };
Step seq[MAX_STEPS];
int seqLen = 0;      // Número de pasos de la secuencia actual
int seqPos = 0;      // Índice del paso actual
bool playing = false; // Verdadero mientras hay una secuencia activa
bool testToneActive = false; // Verdadero mientras suena un tono de auto-test por serie
unsigned long stepStart = 0; // Marca de tiempo del inicio del paso actual
uint32_t lastSpeakerEnd = 0; // Marca de tiempo en la que terminó la última secuencia

/** Marcas de tiempo de la última lectura de cada sensor */
uint32_t lastMicRead = 0;
uint32_t lastDhtRead = 0;
uint32_t lastGasRead = 0;
uint32_t lastPrint = 0;
uint32_t lastPageSwitch = 0;
uint32_t lastDisplay = 0;
uint8_t  displayPage = 0;   // 0 = Mic + Aire, 1 = Temp + Humedad
bool     alertActive = false; // Alerta de ruido activa
bool     tempAlert   = false; // Alerta de temperatura activa
bool     humAlert    = false; // Alerta de humedad activa
bool     gasAlert    = false; // Alerta de gas activa
uint8_t  tempAlertCount = 0;  // Lecturas seguidas de temperatura fuera de rango
uint8_t  humAlertCount  = 0;  // Lecturas seguidas de humedad fuera de rango
uint8_t  gasAlertCount  = 0;  // Lecturas seguidas de gas fuera de rango
uint32_t lastNoiseTime = 0;   // Marca de tiempo del último disparo por ruido
bool     alarmLatched = false; // Se activa tras el primer disparo y se limpia al terminar el mantenimiento
uint8_t  dhtFailCount = 0;     // Fallos consecutivos del DHT en el ciclo actual
uint32_t bootTime = 0;         // Momento de arranque, para el calentamiento del micrófono
bool     verboseMic = false;   // Diagnóstico: imprime el micrófono cada ventana por serie
float    noiseThreshold = MIC_TOPE;  // Tope fijo con el que se compara (= MIC_TOPE); se conserva por si la web lo lee
float    ambientLevel = 0.0f;  // YA NO SE USA (antes era el fondo aprendido); se conserva por si la web lo lee
float    micBlockSum = 0.0f;   // Suma de las lecturas del bloque en curso
float    micBlockMax = 0.0f;   // Lectura más alta del bloque en curso (diagnóstico)
uint8_t  micBlockCount = 0;    // Lecturas acumuladas en el bloque en curso
bool     micBlockOver = false; // Verdadero si alguna lectura del bloque en curso superó el tope
float    micAvg = 0.0f;        // Media del último bloque cerrado (cuentas RMS)
float    micPeakHold = 0.0f;   // Lectura más alta desde el último refresco de la OLED (así no se pierden sonidos cortos)
const char* micState = "calentando"; // Estado para la OLED: calentando / altavoz / bajo tope / pico suelto / ALARMA

/** Últimos valores de los sensores, guardados para imprimirlos todos juntos */
int   micLevel      = 0;      // Nivel del último bloque: su media, o el tope si la regla lo sube al tope
int   micRms        = 0;      // Valor eficaz (RMS) de la ventana (diagnóstico)
float micRmsF       = 0.0f;   // RMS sin redondear, ya con Graves reforzados (decide la alarma)
float micRmsLow     = 0.0f;   // RMS de la banda grave SIN reforzar (diagnóstico)
float micRmsHigh    = 0.0f;   // RMS de la banda aguda (diagnóstico)
uint32_t micRate    = 0;      // Frecuencia de muestreo real de la última ventana, en Hz (diagnóstico)
int   micP2P        = 0;      // Pico a pico de la ventana (diagnóstico)
int   micMin        = 0;      // Mínimo crudo de la ventana (diagnóstico)
int   micMax        = 0;      // Máximo crudo de la ventana (diagnóstico)
int   micMean       = 0;      // Media cruda de la ventana (diagnóstico)
float micVoltage    = 0.0;    // Tensión eficaz (RMS) de la ventana
float dhtHumidity   = NAN;    // Última humedad válida
float dhtTemperature = NAN;   // Última temperatura válida
bool  dhtValid      = false;  // Indica si hay una lectura válida del DHT
float gasVoltage    = 0.0;    // Última tensión AO del MQ135
float gasRsRo       = NAN;    // Último cociente Rs/Ro del MQ135 (NAN hasta la primera lectura; con 0.0 salía "Worse" al arrancar)

/**
 * @brief Inicializa el temporizador LEDC y asocia el pin del altavoz.
 * Configura PWM de 2 kHz en el canal del altavoz y lo deja apagado.
 */
void spkInit() {
  ledcSetup(SPK_CH, 2000, 8);   // Canal 0, 2 kHz, resolución de 8 bits
  ledcAttachPin(SPEAKER_PIN, SPK_CH);
  ledcWriteTone(SPK_CH, 0);     // Altavoz apagado
}

/**
 * @brief Short beep at given frequency for duration
 * @param hz Frequency in hertz
 * @param ms Duration in milliseconds
 */
void spkBeep(uint32_t hz, uint32_t ms) {
  ledcWriteTone(SPK_CH, hz);
  delay(ms);
  ledcWriteTone(SPK_CH, 0);
}

/**
 * @brief Start the first step of the current sequence
 * Writes the first tone and records the start time.
 */
void startStep() {
  ledcWriteTone(SPK_CH, seq[seqPos].hz);
  stepStart = millis();
}

/**
 * @brief Scan the I2C bus for a connected device.
 * Prints every address that answers, and returns the first one found
 * (preferring the usual OLED addresses 0x3C / 0x3D when present).
 * @return The 7-bit address of the first device, or 0 if none found
 */
uint8_t findI2CDevice() {
  uint8_t firstFound = 0;
  for (uint8_t addr = 1; addr < 127; addr++) {
    Wire.beginTransmission(addr);
    if (Wire.endTransmission() == 0) {
      Serial.printf("I2C device found at 0x%02X\n", addr);
      if (firstFound == 0) firstFound = addr;
      if (addr == 0x3C || addr == 0x3D) return addr; // Prefer an OLED
    }
  }
  return firstFound;
}

/**
 * @brief Arduino setup: initialize serial, pins, sensors, and speaker
 */
void setup() {
  Serial.begin(115200);
  delay(500);

  Serial.println();
  Serial.println("ESP32-S3 Sensor Box - Serial Monitor");
  Serial.println("=====================================");
  Serial.print("Microphone (ADC) on pin: ");
  Serial.println(VOLUME_SENSOR_PIN);
  Serial.print("DHT11 on pin: ");
  Serial.println(TEMP_HUMIDITY_PIN);
  Serial.print("MQ135 (ADC) on pin: ");
  Serial.println(GAS_SENSOR_PIN);
  Serial.print("Speaker on pin: ");
  Serial.println(SPEAKER_PIN);
  Serial.print("OLED SDA/SCL on pins: ");
  Serial.print(OLED_SDA); Serial.print("/"); Serial.println(OLED_SCL);
  Serial.println("Using Adafruit DHT library");
  Serial.println();

  pinMode(VOLUME_SENSOR_PIN, INPUT);
  pinMode(GAS_SENSOR_PIN, INPUT);
  analogReadResolution(12);

  // Start I2C on the OLED pins and auto-detect the display address
  Wire.begin(OLED_SDA, OLED_SCL);
  Serial.printf("Scanning I2C (SDA=%d, SCL=%d)...\n", OLED_SDA, OLED_SCL);
  uint8_t found = findI2CDevice();
  if (found != 0) {
    oledAddr = found;
  }
  Serial.printf("Using OLED address 0x%02X\n", oledAddr);
  if (!display.begin(SSD1306_SWITCHCAPVCC, oledAddr)) {
    Serial.println("SSD1306 init FAILED (check wiring/address/controller)");
  } else {
    display.clearDisplay();
    display.setTextSize(1);
    display.setTextColor(SSD1306_WHITE);
    display.setCursor(0, 0);
    display.println("Sensor Box");
    display.println("OLED ready");
    display.display();
  }

  spkInit();



  Serial.print("DHT11 warming up... ");
  delay(2000);
  Serial.println("done");
  Serial.println();

  lastPageSwitch = millis();  // Start the OLED on page 0 for a full interval

  webSetup();  // Connect to saved Wi-Fi, or raise the "ESP32-Setup" portal
}

/** Resultado de una ventana de muestreo del micrófono */
struct MicWindow {
  int rms;          // Valor eficaz redondeado (diagnóstico)
  float rmsF;       // Valor eficaz sin redondear (decisión y umbral)
  int peakToPeak;   // Amplitud pico a pico sin procesar (diagnóstico)
  int minValue;     // Mínimo crudo de la ventana (diagnóstico)
  int maxValue;     // Máximo crudo de la ventana (diagnóstico)
  int meanValue;    // Media cruda de la ventana (diagnóstico)
  float rmsLow;     // RMS de la banda grave sin reforzar (diagnóstico)
  float rmsHigh;    // RMS de la banda aguda (diagnóstico)
  uint32_t sampleRate; // Frecuencia de muestreo real conseguida, en Hz (diagnóstico)
  bool saturated;   // Lectura rail-a-rail: entrada saturada o fuera de rango
};

/**
 * @brief Muestrea el micrófono durante una ventana y calcula su nivel de ruido.
 *
 * Cambios respecto a la versión anterior (el micrófono oía mucho más los agudos
 * que los graves):
 *  1) Muestreo a frecuencia FIJA (MIC_SAMPLE_US = 100 us, 10 kHz). Antes se leía
 *     el ADC lo más rápido posible y la frecuencia real dependía de la carga de
 *     la WiFi; con una frecuencia fija el filtro de abajo se comporta siempre igual.
 *  2) Refuerzo de graves. El módulo electret (condensador de acoplo + cápsula
 *     pequeña) entrega mucha menos señal por debajo de unos 300-400 Hz. Se aplica
 *     un filtro de un polo que separa la banda grave (< MIC_LOW_CUTOFF_HZ) y se
 *     le suma una ganancia extra (MIC_LOW_BOOST) antes de calcular el RMS. Es una
 *     ecualización: no crea señal que el hardware no entregue, pero iguala la
 *     respuesta de graves y agudos para que el umbral valga para ambos.
 *  3) La continua se sigue eliminando restando la media de la propia ventana, así
 *     que no hay deriva del offset. Se guardan las muestras en un búfer para poder
 *     hacerlo en dos pasadas.
 *
 * Además de rmsF (RMS ya ecualizado, el que decide la alarma) se devuelven el RMS
 * de la banda grave y de la aguda SIN refuerzo (rmsLow / rmsHigh): sirven para
 * ver con la tecla 'd' cuánto más flojos llegan los graves y ajustar MIC_LOW_BOOST.
 *
 * El valor devuelto está en cuentas del ADC (no se multiplica por sqrt(2) ni
 * por ninguna ganancia de pantalla): el umbral se compara directamente con rmsF.
 *
 * @return MicWindow con el RMS, el RMS por bandas y el pico a pico
 */
MicWindow readMicWindow() {
  static int16_t samples[MIC_WINDOW_SAMPLES];  // Muestras crudas de la ventana

  // Pasada 1: captura a frecuencia fija. 'next' marca el instante de cada
  // muestra; si analogRead() tardara más que el periodo, el bucle simplemente
  // va todo lo rápido que puede (no se bloquea).
  uint32_t start = micros();
  uint32_t next = start;
  for (int i = 0; i < MIC_WINDOW_SAMPLES; i++) {
    while ((int32_t)(micros() - next) < 0) { }  // espera activa al siguiente instante
    samples[i] = (int16_t)analogRead(VOLUME_SENSOR_PIN);
    next += MIC_SAMPLE_US;
  }
  uint32_t elapsedUs = micros() - start;

  // Mínimo, máximo y media de la ventana (la media es la continua del módulo).
  int minValue = 4095;
  int maxValue = 0;
  uint32_t sum = 0;
  for (int i = 0; i < MIC_WINDOW_SAMPLES; i++) {
    int v = samples[i];
    if (v < minValue) minValue = v;
    if (v > maxValue) maxValue = v;
    sum += (uint32_t)v;
  }
  float mean = (float)sum / (float)MIC_WINDOW_SAMPLES;

  // Coeficiente del filtro paso bajo de un polo: alpha = dt / (RC + dt).
  const float dt = (float)MIC_SAMPLE_US / 1000000.0f;
  const float rc = 1.0f / (2.0f * (float)PI * MIC_LOW_CUTOFF_HZ);
  const float alpha = dt / (rc + dt);

  // Pasada 2: se quita la continua, se separa la banda grave (lp) de la aguda
  // (hp = señal - lp) y se acumula la energía de la señal ecualizada.
  float lp = 0.0f;               // Salida del paso bajo (graves)
  double sumSqBoost = 0.0;       // Energía de la señal con los graves reforzados
  double sumSqLow = 0.0;         // Energía de la banda grave sin reforzar
  double sumSqHigh = 0.0;        // Energía de la banda aguda
  for (int i = 0; i < MIC_WINDOW_SAMPLES; i++) {
    float a = (float)samples[i] - mean;          // componente alterna
    lp += alpha * (a - lp);                      // graves
    float hp = a - lp;                           // agudos
    float boosted = a + (MIC_LOW_BOOST - 1.0f) * lp;  // graves x MIC_LOW_BOOST, agudos x1
    sumSqBoost += (double)boosted * (double)boosted;
    sumSqLow   += (double)lp * (double)lp;
    sumSqHigh  += (double)hp * (double)hp;
  }

  MicWindow result;
  result.peakToPeak = maxValue - minValue;
  result.minValue = minValue;
  result.maxValue = maxValue;
  result.meanValue = (int)(mean + 0.5f);
  result.rmsF = (float)sqrt(sumSqBoost / (double)MIC_WINDOW_SAMPLES);
  result.rms = (int)(result.rmsF + 0.5f);
  result.rmsLow = (float)sqrt(sumSqLow / (double)MIC_WINDOW_SAMPLES);
  result.rmsHigh = (float)sqrt(sumSqHigh / (double)MIC_WINDOW_SAMPLES);
  result.sampleRate = (elapsedUs > 0)
      ? (uint32_t)((uint64_t)MIC_WINDOW_SAMPLES * 1000000ULL / elapsedUs) : 0;
  result.saturated = (minValue <= 10 && maxValue >= 4085) ||
                     (result.peakToPeak >= 4000);

  return result;
}

const char* dhtErrorText(int error) {
  switch (error) {
    case DHT_ERR_OK: return "OK";
    case DHT_ERR_NO_START_LOW: return "no start low";
    case DHT_ERR_NO_START_HIGH: return "no start high (pull-up 4k7?)";
    case DHT_ERR_NO_BIT_LOW: return "no bit low";
    case DHT_ERR_NO_BIT_HIGH: return "no bit high";
    case DHT_ERR_CHECKSUM: return "checksum";
    case DHT_ERR_RANGE: return "out of range";
    default: return "unknown";
  }
}

bool waitDhtPin(uint8_t pin, uint8_t state, uint32_t timeoutUs) {
  uint32_t start = micros();
  while ((micros() - start) < timeoutUs) {
    if (digitalRead(pin) == state) {
      return true;
    }
  }
  return false;
}

bool readDhtPinEx(uint8_t pin, uint16_t wakeMs, bool dht22,
                  float& humidity, float& temperature) {
  pinMode(pin, OUTPUT);
  digitalWrite(pin, HIGH);
  delay(2);
  digitalWrite(pin, LOW);
  delay(wakeMs);
  pinMode(pin, INPUT_PULLUP);
  delayMicroseconds(40);

  if (!waitDhtPin(pin, LOW, 20000)) {
    lastDhtError = DHT_ERR_NO_START_LOW;
    return false;
  }
  if (!waitDhtPin(pin, HIGH, 1000)) {
    lastDhtError = DHT_ERR_NO_START_HIGH;
    return false;
  }
  if (!waitDhtPin(pin, LOW, 1000)) {
    lastDhtError = DHT_ERR_NO_BIT_LOW;
    return false;
  }

  uint8_t data[5] = {0, 0, 0, 0, 0};
  for (uint8_t i = 0; i < 40; i++) {
    if (!waitDhtPin(pin, HIGH, 1000)) {
      lastDhtError = DHT_ERR_NO_BIT_HIGH;
      return false;
    }
    uint32_t start = micros();
    if (!waitDhtPin(pin, LOW, 1000)) {
      lastDhtError = DHT_ERR_NO_BIT_LOW;
      return false;
    }
    if ((micros() - start) > 50) {
      data[i / 8] |= (1 << (7 - (i % 8)));
    }
  }

  memcpy(lastDhtBytes, data, sizeof(data));
  if (data[0] == 0 && data[1] == 0 && data[2] == 0 && data[3] == 0 && data[4] == 0) {
    lastDhtError = DHT_ERR_RANGE;
    return false;
  }
  if (((data[0] + data[1] + data[2] + data[3]) & 0xFF) != data[4]) {
    lastDhtError = DHT_ERR_CHECKSUM;
    return false;
  }

  float h;
  float t;
  if (dht22) {
    uint16_t rawH = ((uint16_t)data[0] << 8) | data[1];
    uint16_t rawT = ((uint16_t)data[2] << 8) | data[3];
    h = rawH / 10.0f;
    t = (rawT & 0x8000) ? -((rawT & 0x7FFF) / 10.0f) : (rawT / 10.0f);
  } else {
    h = data[0] + data[1] / 10.0f;
    t = data[2] + data[3] / 10.0f;
  }
  if (h > 100.0f || t < -40.0f || t > 80.0f) {
    lastDhtError = DHT_ERR_RANGE;
    return false;
  }

  humidity = h;
  temperature = t;
  lastDhtError = DHT_ERR_OK;
  return true;
}

bool readDhtPin(uint8_t pin, float& humidity, float& temperature) {
  return readDhtPinEx(pin, 20, false, humidity, temperature);
}

void scanDhtPins() {
  const uint8_t pins[] = {4, 5, 6, 12, 15, 16, 17, 18};
  Serial.println("Escaneando pines DHT11/DHT22...");
  for (uint8_t pin : pins) {
    float h, t;
    bool ok = readDhtPinEx(pin, 20, false, h, t);
    const char* type = "DHT11";
    if (!ok) {
      ok = readDhtPinEx(pin, 1, true, h, t);
      type = "DHT22";
    }
    if (ok) {
      Serial.printf("GPIO%d %s OK: Hum=%.1f%% Temp=%.1f C\n", pin, type, h, t);
    } else {
      Serial.printf("GPIO%d err %d: %s bytes %02X %02X %02X %02X %02X\n",
                    pin, lastDhtError, dhtErrorText(lastDhtError),
                    lastDhtBytes[0], lastDhtBytes[1], lastDhtBytes[2],
                    lastDhtBytes[3], lastDhtBytes[4]);
    }
    delay(600);
  }
}

bool readDHT(float& humidity, float& temperature) {
  return readDhtPin(TEMP_HUMIDITY_PIN, humidity, temperature);
}

/**
 * @brief Lee el sensor de gas MQ135 (pin AO mediante divisor de tensión).
 * Devuelve la tensión del sensor y el cociente Rs/Ro estimado. Las lecturas
 * fuera de rango se devuelven como NaN para que se muestren como "--" en vez
 * de un "Worse" falso.
 * @param gasVoltage salida: tensión AO del sensor (0-GAS_VCC)
 * @param rsRoRatio salida: cociente Rs/Ro (más bajo = más gas)
 * @return true si la lectura es válida, false si está fuera de rango
 */
bool readMQ135(float& gasVoltage, float& rsRoRatio) {
  // analogReadMilliVolts() aplica la calibración del ADC del ESP32, así que no
  // hace falta suponer una escala completa de 3.3 V.
  float vPin = analogReadMilliVolts(GAS_SENSOR_PIN) / 1000.0f;

  // Convertir de vuelta a la tensión AO del módulo (invirtiendo el divisor)
  gasVoltage = vPin * GAS_DIVIDER_RATIO;

  // Calcular la resistencia del sensor Rs a partir del divisor con RL:
  // Vout = Vcc * RL / (Rs + RL)  =>  Rs = RL * (Vcc - Vout) / Vout
  // donde Vout = gasVoltage y Vcc = GAS_VCC (alimentación del módulo).
  if (gasVoltage <= 0.01f || gasVoltage >= GAS_VCC - 0.01f) {
    rsRoRatio = NAN;
  } else {
    rsRoRatio = (GAS_RL * (GAS_VCC - gasVoltage) / gasVoltage) / GAS_RO_CLEAN_AIR;
  }

  return !isnan(rsRoRatio);
}

/**
 * @brief Translate the MQ135 Rs/Ro ratio into a qualitative air-quality index.
 * Lower Rs/Ro means more gas, i.e. worse air.
 * @param rsRoRatio Rs/Ro ratio from readMQ135()
 * @return One of "Great", "Good", "Bad", "Worse" (or "--" if invalid)
 */
const char* airQualityLabel(float rsRoRatio) {
  if (isnan(rsRoRatio)) return "--";
  if (rsRoRatio >= AQ_GREAT_THRESHOLD) return "Great";
  if (rsRoRatio >= AQ_GOOD_THRESHOLD)  return "Good";
  if (rsRoRatio >= AQ_BAD_THRESHOLD)   return "Bad";
  return "Worse";
}

/**
 * @brief Play a short ascending/descending beep sequence
 * Sequence: 1000Hz/100ms, 800Hz/100ms, 600Hz/100ms, 800Hz/100ms
 * Resets sequencer state and starts playback.
 */
void playSequence() {
  seq[0].hz = 1000; seq[0].ms = 100;
  seq[1].hz = 800;  seq[1].ms = 100;
  seq[2].hz = 600;  seq[2].ms = 100;
  seq[3].hz = 800;  seq[3].ms = 100;
  seqLen = 4;
  seqPos = 0;
  playing = true;
  startStep();
}

/**
 * @brief Draw the full-screen flashing noise alert.
 * Inverts the display on a timer and shows large "NOISE!" text so it
 * is impossible to miss while the beeper is triggered.
 */
void drawAlert() {
  bool flash = (millis() / ALERT_FLASH_MS) & 1;

  display.clearDisplay();
  display.invertDisplay(flash);
  display.setTextColor(SSD1306_WHITE);
  display.drawRect(0, 0, SCREEN_WIDTH, SCREEN_HEIGHT, SSD1306_WHITE);

  display.setTextSize(2);
  display.setTextColor(SSD1306_WHITE);
  display.setCursor(28, 10);
  display.print("NOISE!");

  display.setTextSize(1);
  display.setCursor(0, 44);
  display.printf("  Mic level: %d  ", micLevel);

  display.display();
}

/**
 * @brief Render the latest sensor values on the OLED display.
 * If the noise alert is active, draws the flashing alert instead.
 * Otherwise shows two big values at a time; the pair alternates every
 * DISPLAY_SWITCH_MS: page 0 = Mic + Air, page 1 = Temp + Hum.
 * Uses the stored values, so it never blocks on sensor reads.
 */
void updateDisplay() {
  if (alertActive) {
    drawAlert();
    return;
  }

  display.invertDisplay(false);
  display.clearDisplay();
  display.setTextColor(SSD1306_WHITE);

  // Small header with page title + WiFi status (top-right)
  display.setTextSize(1);
  display.setCursor(0, 0);
  display.print(displayPage == 0 ? "MIC + AIR" : "TEMP + HUM");
  const char* wifiStr = (WiFi.status() == WL_CONNECTED) ? "WiFi OK" : "No WiFi";
  int16_t x1, y1;
  uint16_t w, h;
  display.getTextBounds(wifiStr, 0, 0, &x1, &y1, &w, &h);
  display.setCursor(SCREEN_WIDTH - w, 0);
  display.print(wifiStr);

  // Two large values
  display.setTextSize(2);

  display.setCursor(0, 16);
  if (displayPage == 0) {
    display.printf("Mic %d", micLevel);
  } else if (dhtValid) {
    display.printf("T %.1fC", dhtTemperature);
  } else {
    display.print("T --");
  }

  display.setCursor(0, 40);
  if (displayPage == 0) {
    display.printf("Air %s", airQualityLabel(gasRsRo));
  } else if (dhtValid) {
    display.printf("H %.1f%%", dhtHumidity);
  } else {
    display.print("H --");
  }

  display.display();
}

/**
 * @brief loop() principal de la aplicación.
 * La planificación se basa en millis():
 * - Micrófono cada MIC_INTERVAL_MS (pico + antirrebote controlan el altavoz)
 * - DHT11 cada DHT_INTERVAL_MS, con reintentos sin bloqueo
 * - MQ135 cada GAS_INTERVAL_MS
 * - Portal/panel web atendido en cada iteración
 * El secuenciador del altavoz también se basa en millis(), sin bloqueos largos.
 */
void loop() {
  webLoop();  // Atiende el portal WiFi / panel web

  // Comandos de diagnóstico por puerto serie:
  //   b = pitido de 1 kHz, l = 300 Hz, h = 4 kHz, d = diagnóstico detallado
  //   OJO: el altavoz pequeño apenas emite 300 Hz (y el PWM es una onda cuadrada
  //   con armónicos agudos), así que 'l' NO sirve para medir la respuesta de
  //   graves del micrófono. Para eso, compara lo= y hi= con 'd' hablando grave
  //   ("uuuu") y agudo ("iiii") a la misma distancia y volumen.
  while (Serial.available()) {
    int c = Serial.read();
    if (c == 'b' || c == 'B') {
      Serial.println("Autotest: tono de 1 kHz durante 1 s");
      playTone(1000, 1000);
    } else if (c == 'l' || c == 'L') {
      Serial.println("Autotest: tono de 300 Hz durante 1 s");
      playTone(300, 1000);
    } else if (c == 'h' || c == 'H') {
      Serial.println("Autotest: tono de 4 kHz durante 1 s");
      playTone(4000, 1000);
    } else if (c == 'd' || c == 'D') {
      verboseMic = !verboseMic;
      Serial.printf("Diagnóstico detallado del micrófono: %s\n", verboseMic ? "ON" : "OFF");
    } else if (c == 'p' || c == 'S') {
      Serial.println("Prueba de flotación del pin del micrófono:");
      micPullTest();
    } else if (c == 's' || c == 'S') {
      scanAdcPins();
    } else if (c == 't' || c == 'T') {
      Serial.println("Autotest: tono de 1 kHz + escaneo de pines ADC");
      playTone(1000, 3000);
      scanAdcPins();
    } else if (c == 'q' || c == 'Q') {
      float h, t;
      bool ok = readDHT(h, t);
      if (ok) {
        Serial.printf("DHT11 OK: Hum=%.1f%% Temp=%.1f C\n", h, t);
      } else {
        Serial.printf("DHT11: fallo de lectura (err %d: %s) bytes %02X %02X %02X %02X %02X\n",
                      lastDhtError, dhtErrorText(lastDhtError),
                      lastDhtBytes[0], lastDhtBytes[1], lastDhtBytes[2],
                      lastDhtBytes[3], lastDhtBytes[4]);
      }
    } else if (c == 'a' || c == 'A') {
      Serial.println("Autotest: secuencia de alarma (600-1000 Hz)");
      playSequence();
      testToneActive = true;
    } else if (c == 'w' || c == 'W') {
      Serial.println("Apagando WiFi para probar el DHT...");
      WiFi.disconnect(true);
      WiFi.mode(WIFI_OFF);
      delay(500);
      float h, t;
      bool ok = readDHT(h, t);
      if (ok) {
        Serial.printf("DHT11 sin WiFi OK: Hum=%.1f%% Temp=%.1f C\n", h, t);
      } else {
        Serial.printf("DHT11 sin WiFi: fallo de lectura (err %d: %s) bytes %02X %02X %02X %02X %02X\n",
                      lastDhtError, dhtErrorText(lastDhtError),
                      lastDhtBytes[0], lastDhtBytes[1], lastDhtBytes[2],
                      lastDhtBytes[3], lastDhtBytes[4]);
      }
    } else if (c == 'y' || c == 'Y') {
      scanDhtPins();
    }
  }

  uint32_t now = millis();

  // Avanzar al siguiente paso cuando termine el actual
  if (playing && now - stepStart >= seq[seqPos].ms) {
    seqPos++;
    if (seqPos >= seqLen) {
      stopSpeaker(millis());
    } else {
      startStep();
    }
  }

  // Micrófono: lecturas de MIC_LECTURA_MS agrupadas en bloques de MIC_BLOQUE_MS.
  // Al cerrar el bloque, si alguna lectura superó MIC_TOPE se hace la media y se
  // aplica la regla del tope (explicada arriba del todo del archivo).
  now = millis();
  if (now - lastMicRead >= MIC_INTERVAL_MS) {
    lastMicRead = now;

    MicWindow window = readMicWindow();
    now = millis(); // la lectura ha hecho avanzar el tiempo

    micRms     = window.rms;
    micRmsF    = window.rmsF;
    micRmsLow  = window.rmsLow;
    micRmsHigh = window.rmsHigh;
    micRate    = window.sampleRate;
    micP2P     = window.peakToPeak;
    micMin     = window.minValue;
    micMax     = window.maxValue;
    micMean    = window.meanValue;
    micVoltage = (window.rmsF / ADC_RESOLUTION) * VREF;

    bool micReady = (uint32_t)(now - bootTime) >= MIC_WARMUP_MS;
    bool muted = micMuted(now);

    if (window.saturated) {
      micState = "saturado";
      micLevel = 0;
      micAvg = 0;
      micPeakHold = 0;
      alarmLatched = false;
      micBlockSum = 0.0f;
      micBlockMax = 0.0f;
      micBlockCount = 0;
      micBlockOver = false;
    } else if (muted || !micReady) {
      // Durante el calentamiento, o mientras suena el altavoz (y su cola), el
      // micro no vale: se descarta el bloque en curso para no mezclar lecturas.
      micState = micReady ? "altavoz" : "calentando";
      micBlockSum = 0.0f;
      micBlockMax = 0.0f;
      micBlockCount = 0;
      micBlockOver = false;
    } else {
      micBlockSum += window.rmsF;
      if (window.rmsF > micPeakHold) micPeakHold = window.rmsF;  // pico para la OLED
      if (window.rmsF > micBlockMax) micBlockMax = window.rmsF;
      if (window.rmsF > MIC_TOPE) micBlockOver = true;  // alguna lectura superó el tope
      micBlockCount++;

      if (micBlockCount >= MIC_BLOQUE_LECTURAS) {
        // Bloque completo: se hace la media y se decide si ha llegado al tope.
        float avg = micBlockSum / (float)micBlockCount;
        float level = avg;
        bool reached = false;          // Verdadero si este bloque cuenta como "llegó al tope"
        if (micBlockOver) {            // la media solo cuenta si alguna lectura superó el tope
          if (avg >= MIC_TOPE) {
            reached = true;            // supera el tope: se deja igual
          } else if (avg >= MIC_TOPE - MIC_TOPE_MARGEN) {
            level = MIC_TOPE;          // cerca del tope (p. ej. 55..59 con tope 60): se sube al tope
            reached = true;
          }
        }

        micAvg = avg;
        micLevel = (int)(level + 0.5f);
        micState = reached ? "ALARMA" : (micBlockOver ? "pico suelto" : "bajo tope");
        if (reached) {
          lastNoiseTime = now;         // renueva el mantenimiento de la alarma
          alarmLatched = true;
        }

        // Diagnóstico detallado: una línea por bloque (se activa con la tecla 'd').
        if (verboseMic) {
          // max = lectura más alta del bloque; avg = media; lvl = nivel tras la
          // regla del tope; lo/hi = graves (sin reforzar) y agudos; fs = muestreo real.
          Serial.printf("[%lu] MIC max=%-5.1f avg=%-5.1f lvl=%-4d tope=%-5.1f %s lo=%-4.1f hi=%-4.1f p-p=%-4d raw[%d..%d] media=%-4d fs=%luHz\n",
                        (unsigned long)now, micBlockMax, avg, micLevel, (float)MIC_TOPE,
                        reached ? "ALARMA" : (micBlockOver ? "pico suelto" : "bajo tope"),
                        window.rmsLow, window.rmsHigh,
                        micP2P, micMin, micMax, micMean,
                        (unsigned long)window.sampleRate);
        }

        micBlockSum = 0.0f;
        micBlockMax = 0.0f;
        micBlockCount = 0;
        micBlockOver = false;
      }
    }

    // La alarma de ruido sigue activa ALERT_HOLD_MS tras el último bloque que llegó al tope.
    alertActive = alarmLatched && ((uint32_t)(now - lastNoiseTime) < ALERT_HOLD_MS);
    if (!alertActive) {
      // Se acaba el mantenimiento del ruido; el altavoz lo gestiona el bloque
      // común de alertas, por si otra alerta sigue activa.
      alarmLatched = false;
    }
  }

  // DHT11: temperatura y humedad (lento, con reintentos sin bloqueo)
  now = millis();
  if (now - lastDhtRead >= DHT_INTERVAL_MS) {
    lastDhtRead = now;

    float humidity, temperature;
    if (readDHT(humidity, temperature)) {
      dhtHumidity = humidity;
      dhtTemperature = temperature;
      dhtValid = true;
      dhtFailCount = 0;

      // Alertas de temperatura y humedad (solo con una lectura válida).
      // Se confirman con dos lecturas seguidas fuera de rango para que un
      // valor raro aislado no encienda la alarma.
      tempAlert = confirmAlert((dhtTemperature > TEMP_HIGH_C) ||
                               (dhtTemperature < TEMP_LOW_C),
                               tempAlertCount, SENSOR_ALERT_CONFIRM);
      humAlert  = confirmAlert((dhtHumidity > HUM_HIGH_PCT) ||
                               (dhtHumidity < HUM_LOW_PCT),
                               humAlertCount, SENSOR_ALERT_CONFIRM);
    } else {
      now = millis();
      dhtFailCount++;
      if (dhtFailCount < MAX_READ_RETRIES) {
        // Reintentar tras DHT_RETRY_MS en vez de bloquear con delay().
        lastDhtRead = now - (DHT_INTERVAL_MS - DHT_RETRY_MS);
      } else {
        // Abandonar este ciclo; marcar inválido solo tras fallos repetidos.
        dhtFailCount = 0;
        dhtValid = false;
        tempAlert = false;  // sin lectura válida no se alerta con datos viejos
        humAlert = false;
        tempAlertCount = 0;
        humAlertCount = 0;
      }
    }
  }

  // MQ135: tensión del sensor de gas y cociente Rs/Ro (actualiza los valores guardados)
  now = millis();
  if (now - lastGasRead >= GAS_INTERVAL_MS) {
    lastGasRead = now;
    if (readMQ135(gasVoltage, gasRsRo)) {
      gasAlert = confirmAlert(gasRsRo < GAS_ALERT_RATIO,
                              gasAlertCount, SENSOR_ALERT_CONFIRM);
    } else {
      gasAlert = false;  // lectura inválida: no alertar con datos falsos
      gasAlertCount = 0;
    }
  }

  // Registrar cada alerta en el momento en que se dispara (flanco de subida),
  // que es cuando también aparece en la OLED. Se evita repetir el mismo aviso
  // mientras la condición sigue activa.
  static bool prevNoise = false;
  static bool prevGas = false;
  static bool prevTemp = false;
  static bool prevHum = false;
  char detail[56];
  if (alertActive && !prevNoise) {
    snprintf(detail, sizeof(detail), "Nivel %d / tope %d", micLevel, (int)(MIC_TOPE + 0.5f));
    alertLogAdd("NOISE", detail);
  }
  if (gasAlert && !prevGas) {
    snprintf(detail, sizeof(detail), "Rs/Ro %.2f", gasRsRo);
    alertLogAdd("GAS", detail);
  }
  if (tempAlert && !prevTemp) {
    snprintf(detail, sizeof(detail), "Temp %.1f C", dhtTemperature);
    alertLogAdd("TEMP", detail);
  }
  if (humAlert && !prevHum) {
    snprintf(detail, sizeof(detail), "Hum %.1f %%", dhtHumidity);
    alertLogAdd("HUM", detail);
  }
  prevNoise = alertActive;
  prevGas = gasAlert;
  prevTemp = tempAlert;
  prevHum = humAlert;

  // Gestión común de las alertas: si cualquiera está activa se reproduce la
  // secuencia de pitidos con un hueco entre repeticiones; si no, se apaga.
  now = millis();
  bool anyAlert = alertActive || gasAlert || tempAlert || humAlert;
  if (anyAlert) {
    if (!playing && (uint32_t)(now - lastSpeakerEnd) >= BEEP_GAP_MS) {
      playSequence();
    }
  } else if (!testToneActive) {
    // No hay alerta ni tono de prueba: apagar el altavoz.
    stopSpeaker(now);
  }

  // Cambiar la pareja de valores de la OLED cada DISPLAY_SWITCH_MS (solo afecta a las páginas normales)
  now = millis();
  if (now - lastPageSwitch >= DISPLAY_SWITCH_MS) {
    lastPageSwitch = now;
    displayPage ^= 1;
  }

  // Refrescar la OLED: rápido para el parpadeo de las alertas y más lento en páginas normales.
  now = millis();
  uint32_t displayRefresh = anyAlert ? DISPLAY_REFRESH_ALERT_MS
                                             : (OLED_SOLO_MIC ? 100 : DISPLAY_REFRESH_NORMAL_MS);
  if (now - lastDisplay >= displayRefresh) {
    lastDisplay = now;
    updateDisplay();
  }

  // Imprimir todos los valores juntos en el mismo momento
  now = millis();
  if (now - lastPrint >= PRINT_INTERVAL_MS) {
    lastPrint = now;

    Serial.printf("[%lu] Mic lvl=%-4d rms=%-4.1f avg=%-4.1f tope=%-4.1f p-p=%-4d raw[%d..%d] m=%d (%.3fV) %s %s | ",
                  (unsigned long)now, micLevel, micRmsF,
                  micAvg, (float)MIC_TOPE,
                  micP2P, micMin, micMax, micMean,
                  micVoltage, micState, currentAlertLabel());
    if (dhtValid) {
      Serial.printf("Hum: %5.1f%% | Temp: %5.1f C | ", dhtHumidity, dhtTemperature);
    } else {
      Serial.printf("Hum: --    | Temp: --    | ");
    }
    if (isnan(gasRsRo)) {
      Serial.printf("Gas: %.2fV Rs/Ro: -- | Air: %s\n",
                    gasVoltage, airQualityLabel(gasRsRo));
    } else {
      Serial.printf("Gas: %.2fV Rs/Ro: %.2f | Air: %s\n",
                    gasVoltage, gasRsRo, airQualityLabel(gasRsRo));
    }
  }

  delay(1);
}

/**
 * @brief Diagnóstico: comprueba si el pin del micrófono está flotando.
 */
void micPullTest() {
  const char* names[3] = { "libre", "pull-up", "pull-down" };
  for (int mode = 0; mode < 3; mode++) {
    if (mode == 0)      pinMode(VOLUME_SENSOR_PIN, INPUT);
    else if (mode == 1) pinMode(VOLUME_SENSOR_PIN, INPUT_PULLUP);
    else                pinMode(VOLUME_SENSOR_PIN, INPUT_PULLDOWN);
    delay(30);

    int mn = 4095, mx = 0;
    uint32_t sum = 0, n = 0;
    uint32_t t0 = millis();
    while (millis() - t0 < 120) {
      int v = analogRead(VOLUME_SENSOR_PIN);
      if (v < mn) mn = v;
      if (v > mx) mx = v;
      sum += (uint32_t)v;
      n++;
    }
    double mean = (n > 0) ? ((double)sum / (double)n) : 0.0;
    Serial.printf("  %-9s: media=%.1f min=%d max=%d p-p=%d\n",
                  names[mode], mean, mn, mx, mx - mn);
  }
  pinMode(VOLUME_SENSOR_PIN, INPUT);  // Restaurar el modo normal
}

/**
 * @brief Diagnóstico: escanea los pines ADC1 (GPIO1..8) durante 100 ms cada uno.
 * Sirve para localizar el micrófono si está conectado en un pin distinto al
 * esperado. Hay que lanzarlo mientras suena un tono para ver qué pin responde.
 */
void scanAdcPins() {
  Serial.println("Escaneo ADC GPIO1..8 (100 ms por pin):");
  for (int pin = 1; pin <= 8; pin++) {
    int mn = 4095, mx = 0;
    uint32_t sum = 0, n = 0;
    uint32_t t0 = millis();
    while (millis() - t0 < 100) {
      int v = analogRead(pin);
      if (v < mn) mn = v;
      if (v > mx) mx = v;
      sum += (uint32_t)v;
      n++;
    }
    double mean = (n > 0) ? ((double)sum / (double)n) : 0.0;
    Serial.printf("  GPIO%d: media=%.1f min=%d max=%d p-p=%d\n",
                  pin, mean, mn, mx, mx - mn);
  }
  pinMode(VOLUME_SENSOR_PIN, INPUT);  // Restaurar el pin del micrófono
}

/**
 * @brief Confirma una alerta de sensor tras varias lecturas seguidas.
 *
 * Evita que un valor raro aislado (un glitch del DHT11 o del MQ135) enciña
 * la alarma. Mientras la condición se mantiene, el contador sube hasta
 * "needed"; en cuanto una lectura vuelve al rango normal, se limpia.
 *
 * @param outOfRange Verdadero si la lectura actual está fuera de rango
 * @param count Contador de lecturas seguidas (se modifica)
 * @param needed Lecturas seguidas necesarias para confirmar
 * @return Verdadero si la alerta está confirmada
 */
bool confirmAlert(bool outOfRange, uint8_t &count, uint8_t needed) {
  if (outOfRange) {
    if (count < needed) {
      count++;
    }
  } else {
    count = 0;
  }
  return count >= needed;
}

/**
 * @brief Devuelve una etiqueta corta de la alerta activa de mayor prioridad.
 * Se usa en el puerto serie para indicar qué sensor ha disparado la alarma.
 */
const char* currentAlertLabel() {
  if (alertActive) return "NOISE";
  if (gasAlert)    return "GAS";
  if (tempAlert)   return "TEMP";
  if (humAlert)    return "HUM";
  return "ok";
}

/**
 * @brief Diagnóstico: mide 200 ms de muestras crudas del micrófono.
 * Imprime mínimo, máximo, media y pico a pico. Sirve para comprobar el nivel
 * de continua del módulo, el ruido de fondo y si el pin responde al sonido.
 */
void printMicRawReport() {
  int mn = 4095;
  int mx = 0;
  uint32_t sum = 0;
  uint32_t n = 0;
  uint32_t t0 = millis();
  while (millis() - t0 < 200) {
    int v = analogRead(VOLUME_SENSOR_PIN);
    if (v < mn) mn = v;
    if (v > mx) mx = v;
    sum += (uint32_t)v;
    n++;
  }
  double mean = (n > 0) ? ((double)sum / (double)n) : 0.0;
  Serial.printf("ADC crudo GPIO%d: min=%d max=%d media=%.1f p-p=%d muestras=%lu\n",
                VOLUME_SENSOR_PIN, mn, mx, mean, mx - mn, (unsigned long)n);
}

/**
 * @brief Pitido corto a una frecuencia y durante un tiempo determinados.
 * @param hz Frecuencia en hercios
 * @param ms Duración en milisegundos
 */
void playTone(uint32_t hz, uint32_t ms) {
  ledcWriteTone(SPK_CH, hz);
  delay(ms);
  ledcWriteTone(SPK_CH, 0);
}

/**
 * @brief Detiene la secuencia de pitidos en curso.
 * @param now Marca de tiempo actual
 */
void stopSpeaker(uint32_t now) {
  ledcWriteTone(SPK_CH, 0);
  if (playing) {
    playing = false;
    lastSpeakerEnd = now;
  }
  testToneActive = false;
}

/**
 * @brief Checks if the microphone should be muted during speaker playback and gap.
 * @param now Current millis timestamp
 * @return true if the microphone should be muted
 */
bool micMuted(uint32_t now) {
  if (playing) {
    return true;
  }
  return (uint32_t)(now - lastSpeakerEnd) < SPEAKER_GUARD_MS;
}
