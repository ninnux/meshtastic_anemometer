// ============================================================
// anemometro_sim7080_coap.ino
// Board: Seeed XIAO nRF52840
// BSP:   Seeed nRF52 Boards >= 1.1.0
// Modem: SIMCom SIM7080G (Cat-M / NB-IoT)
// ============================================================

#include <Arduino.h>
#include <Adafruit_LittleFS.h>
#include <InternalFileSystem.h>
#include <bluefruit.h>
#include <math.h>
#ifdef VANE_I2C_PROBE
#include <Wire.h>
#endif
#include "secrets.h"  // creato da secrets.example.h, non e' nel repository
#include "log_serial.h"
#include "sim7080.h"
#include "wind_clock.h"
#include "wind_report.h"

// ── Pin ──────────────────────────────────────────────────────
#define WindSensorPin  2
#define WindVanePin    A3
// Banderuola con sensore magnetico AS5600: OUT su A3, uscita analogica 0-100% di VCC.
// D8 alimenta l'AS5600 solo durante la lettura: acceso sempre assorbirebbe 6,5 mA
#define VanePowerPin   D8
#define VaneSettleMs   12   // l'AS5600 da' un valore valido 10 ms dopo l'accensione
// OUT arriva al massimo alla tensione di D8 (circa 3,1 V a 6,5 mA), ma A3 e' letto
// riferito ai 3,3 V della XIAO: 359° corrispondono a circa 962, non a 1023
// 962 misurato sulla XIAO di prova alimentata via USB: da ricalibrare sulla stazione
// con VANE_PROBE (massimo di "A3 normale" poco prima del salto a 0)
#define VaneFullScale  962
#define VaneOffset     0
// Magneti sulle coppe: ogni giro chiude il reed una volta per magnete
#define PulsesPerRotation 2
// Con 2 magneti 35 kn = 36 impulsi/s = uno ogni 28 ms; con 20 ms il limite e' circa 48 kn
#define DebounceMs     20

// ── Modem (Serial1: RX=D7, TX=D6) ────────────────────────────
#define MODEM_BAUD_RATE     115200
#define MODEM_PWRKEY_PIN    1
#define MODEM_PWRKEY_ACTIVE HIGH  // HIGH con transistor sulla scheda, LOW se diretto
#define MODEM_APN           "iot.1nce.net"
// "2" NB-IoT: nelle prove si addormenta 5 s dopo l'invio, contro 130 s di Cat-M.
// "3" Cat-M e NB-IoT, se nel sito manca la copertura NB-IoT. "1" solo Cat-M.
#define MODEM_NETWORK_MODE  "2"

// ── CoAP ─────────────────────────────────────────────────────
#define COAP_SERVER_IP   "anemometro.ninux.org"  // server con il ricevitore
#define COAP_SERVER_PORT 5683
#define NODE_NAME        "first_anemometer"
#define NODE_KEY         STATION_KEY              // in secrets.h
#define COAP_PATH        "wind"
#define COAP_CONFIRMABLE false  // true: rileva anche un server spento, con piu' traffico
#define COAP_CONTENT_FORMAT_JSON 50

// ── Invio ────────────────────────────────────────────────────
#ifndef REPORT_PERIOD_S
#define REPORT_PERIOD_S 300  // l'ambiente sim7080_dummy lo abbassa per le prove
#endif
// Il primo report parte presto: il modem acceso va subito in PSM invece di
// restare sveglio per un periodo intero, e all'accensione si vede che funziona
#define FIRST_REPORT_S  (REPORT_PERIOD_S < 60 ? REPORT_PERIOD_S : 60)

// ── GNSS ─────────────────────────────────────────────────────
// La posizione si cerca dopo il primo invio e poi una volta a settimana, e va
// solo nell'invio successivo: in tutti gli altri messaggi non c'e'.
#define GNSS_PERIOD_S     (7UL * 24 * 3600)
#define GNSS_RETRY_S      (24UL * 3600)  // senza fix (cielo coperto, antenna): riprova dopo un giorno
// Partenza a freddo: di solito 30-60 s a cielo aperto, ma senza almanacco fino a 12 minuti.
// Con l'attesa del modem resta sotto MODEM_CYCLE_MAX_S, oltre il quale il watchdog riavvia.
#define GNSS_TIMEOUT_MS   480000UL

// ── Watchdog ─────────────────────────────────────────────────
// Il loop lo ricarica ogni secondo, ma smette se un ciclo del modem dura
// troppo: la XIAO si riavvia invece di restare ferma per sempre.
#define WDT_TIMEOUT_S      120  // piu' lungo di un caricamento del firmware via USB
#define MODEM_CYCLE_MAX_S  600  // nel caso peggiore un ciclo dura circa 6 minuti
#define NTP_SERVER      "pool.ntp.org"

// ── BLE ──────────────────────────────────────────────────────
BLEService        windService("A0010000-0001-0001-0001-000000000001");
BLECharacteristic bleWindData("A0010000-0001-0001-0001-000000000002",
                               CHR_PROPS_READ | CHR_PROPS_NOTIFY, 32);

// ── Advertising periodico ────────────────────────────────────
#define ADV_WINDOW_MS   10000UL
#define ADV_PERIOD_MS  30000UL

uint32_t lastAdvStart  = 0;
bool     isAdvertising = false;

// ── SoftwareTimer ────────────────────────────────────────────
SoftwareTimer sampleTimer;
LogSerial     Log;  // vedi log_serial.h: mai Serial.print, bloccherebbe il firmware

// ── Variabili anemometro ─────────────────────────────────────
volatile bool     IsReportRequired      = false;
volatile bool     IsBLEUpdateRequired   = false;
volatile uint16_t TimerCount            = 0;
volatile bool     IsFirstReportSent     = false;
volatile bool     IsModemBusy           = false;
volatile uint32_t ModemBusySinceTick    = 0;
volatile uint32_t Rotations             = 0;
volatile uint32_t ContactBounceTick     = 0;

// Davis: V[mph] = giri * 2.25 / T; 0.868976 converte in nodi
const float KnPerPulsePerSecond = 2.25f * 0.868976f / PulsesPerRotation;

RollingGust gust;
float WindSpeed         = 0.0f;
float WindSpeedMean     = 0.0f;
float WindSpeedMax      = 0.0f;
float WindGust          = 0.0f;  // raffica attuale: media degli ultimi 3 s, per il BLE
float WindSpeedSum      = 0.0f;
float WindTimeSum       = 0.0f;
uint32_t LastSampleTick = 0;
float WindDirSinSum     = 0.0f;
float WindDirCosSum     = 0.0f;
int   vaneValue         = 0;
int   windDirection     = 0;
int   windCalDirection  = 0;
char  windCompassDirection[4] = "N";

// ── Passaggio dati al task del modem ─────────────────────────
SemaphoreHandle_t sampleSemaphore;
QueueHandle_t     reportQueue;  // un solo elemento: se il modem e' occupato vince l'ultimo

Sim7080 modem(Serial1, MODEM_PWRKEY_PIN, MODEM_PWRKEY_ACTIVE);
WindClock windClock;

// Usate solo dal task del modem
GnssPosition gnssPosition;
bool     gnssPending  = false;  // posizione nuova da inviare
bool     gnssTried    = false;
uint32_t gnssNextTick = 0;

// ── Prototipi ────────────────────────────────────────────────
void isr_timer_cb(TimerHandle_t xTimerID);
void isr_rotation();
void getWindDirection();
int  meanWindDirection();
void queueReport();
void modemLoop();
void runModemCycle(const WindReport& report);
void runGnssIfDue();
void startWatchdog();
void feedWatchdog();
bool sendReport(const WindReport& report);
bool syncClockIfNeeded();
void setupBLE();
void updateBLE();
void startAdvertising();
void stopAdvertising();
#ifdef DUMMY_WIND
uint32_t dummyRotations(uint32_t tick, float elapsedS);
int  dummyVane(uint32_t tick);
#endif

// ============================================================
// SETUP
// ============================================================
void setup() {
  // Va letto prima di Bluefruit.begin: poi la SoftDevice protegge NRF_POWER
  bool watchdogReset = NRF_POWER->RESETREAS & POWER_RESETREAS_DOG_Msk;
  NRF_POWER->RESETREAS = 0xFFFFFFFF;  // si azzera scrivendo 1
  startWatchdog();

  Bluefruit.autoConnLed(false);
  Bluefruit.setConnLedInterval(0);

  Serial.begin(115200);
  uint32_t t = millis();
  while (!Serial && (millis() - t) < 3000);
  if (watchdogReset) Log.println("Riavvio dal watchdog: un ciclo del modem si era bloccato");

  modem.begin();

  // Pull-up esterno da 100 kΩ verso 3V3: quello interno (~13 kΩ) con il reed
  // fermo chiuso consumerebbe ~250 µA. Senza pull-up il filo del reed
  // raccoglie disturbi e conta impulsi a coppe ferme.
  pinMode(WindSensorPin, INPUT);
  attachInterrupt(digitalPinToInterrupt(WindSensorPin), isr_rotation, FALLING);
  LastSampleTick = xTaskGetTickCount();

  // Il default e' 0-3.6 V: con la banderuola a 3.3 V la lettura si fermerebbe
  // attorno a 330°. Con VDD come riferimento non dipende dalla tensione.
  analogReference(AR_VDD4);
  // Alta corrente: con la corrente normale l'uscita cederebbe qualche decina di mV
  // sotto VDD, il riferimento dell'ADC, e gli angoli alti risulterebbero piu' bassi
  pinMode(VanePowerPin, OUTPUT_H0H1);
  digitalWrite(VanePowerPin, LOW);

  setupBLE();

  lastAdvStart = millis() - ADV_PERIOD_MS;

  sampleSemaphore = xSemaphoreCreateBinary();
  reportQueue     = xQueueCreate(1, sizeof(WindReport));

  // I comandi AT bloccano per secondi o minuti: stanno in un task separato,
  // cosi' il campionamento non si ferma e le rotazioni accumulate durante
  // un invio non diventano una falsa raffica nel campione successivo.
  Scheduler.startLoop(modemLoop);

  sampleTimer.begin(500, isr_timer_cb);
  sampleTimer.start();

  Log.println("Sistema avviato.");
}

// ============================================================
// LOOP – Campionamento
// ============================================================
void loop() {
  uint32_t now = millis();

  // ── Gestione advertising periodico ───────────────────────
  if (!Bluefruit.connected()) {
    if (!isAdvertising && (now - lastAdvStart >= ADV_PERIOD_MS)) {
      lastAdvStart = now;
      startAdvertising();
    }
    if (isAdvertising && (now - lastAdvStart >= ADV_WINDOW_MS)) {
      stopAdvertising();
    }
  }

  // ── Sleep ─────────────────────────────────────────────────
  // In attesa il task e' sospeso e FreeRTOS mette in sleep la CPU
  // quando anche il task del modem e' fermo.
  xSemaphoreTake(sampleSemaphore, portMAX_DELAY);
  feedWatchdog();

  // ── Calcolo vento ─────────────────────────────────────────
  getWindDirection();

  uint32_t sampleTick = xTaskGetTickCount();
  noInterrupts();
  uint32_t rot = Rotations;
  Rotations = 0;
  interrupts();

  // Si usa il tempo misurato: un campione in ritardo conterrebbe piu' rotazioni
  // e, diviso per 1 s fisso, risulterebbe una falsa raffica. Tick e non millis():
  // vedi wind_clock.h, un salto di millis() rovinerebbe la media del periodo.
  float elapsedS = (float)(sampleTick - LastSampleTick) / WIND_CLOCK_TICK_HZ;
  LastSampleTick = sampleTick;

#ifdef DUMMY_WIND
  rot = dummyRotations(sampleTick, elapsedS);
#endif

  WindSpeed = rot * KnPerPulsePerSecond / elapsedS;
  WindSpeedSum += WindSpeed * elapsedS;
  WindTimeSum  += elapsedS;
  WindSpeedMean = WindSpeedSum / WindTimeSum;

  // La massima e' la raffica su 3 s, non il picco del singolo campione
  float gustPulsesPerSecond;
  if (gust.add(rot, elapsedS, gustPulsesPerSecond)) {
    WindGust = gustPulsesPerSecond * KnPerPulsePerSecond;
    if (WindGust > WindSpeedMax) WindSpeedMax = WindGust;
  }

  float dirRad = radians(windCalDirection);
  WindDirSinSum += sinf(dirRad);
  WindDirCosSum += cosf(dirRad);

  Log.print("WindSpeed (kn): ");  Log.print(WindSpeed);
  Log.print(" Mean (kn): ");      Log.print(WindSpeedMean);
  Log.print(" Max (kn): ");       Log.print(WindSpeedMax);
  Log.print(" | Dir: ");          Log.print(windCalDirection);
  Log.print("° (");               Log.print(windCompassDirection);
  Log.println(")");

  // ── Aggiorna BLE ──────────────────────────────────────────
  if (IsBLEUpdateRequired) {
    IsBLEUpdateRequired = false;
    if (Bluefruit.connected()) {
      updateBLE();
    }
  }

  // ── Report ogni 5 minuti ──────────────────────────────────
  if (IsReportRequired) {
    IsReportRequired = false;
    queueReport();
    WindSpeedSum  = 0;
    WindTimeSum   = 0;
    WindSpeedMean = 0;
    WindSpeedMax  = 0;
    WindDirSinSum = 0;
    WindDirCosSum = 0;
  }
}

// ============================================================
// Report – Prepara i valori del periodo per il task del modem
// ============================================================
void queueReport() {
  WindReport report = { WindSpeedMean, WindSpeedMax, meanWindDirection(), xTaskGetTickCount() };
  xQueueOverwrite(reportQueue, &report);
}

// Media vettoriale: la media aritmetica di 350° e 10° darebbe 180° invece di 0°
int meanWindDirection() {
  int dir = (int)lroundf(degrees(atan2f(WindDirSinSum, WindDirCosSum)));
  return (dir + 360) % 360;
}

// ============================================================
// Task modem – Connessione e invio
// ============================================================
// A ogni report il modem viene svegliato, usato e lasciato tornare in PSM
void modemLoop() {
  WindReport report;
  if (xQueueReceive(reportQueue, &report, portMAX_DELAY) != pdTRUE) return;

  ModemBusySinceTick = xTaskGetTickCount();
  IsModemBusy = true;
  runModemCycle(report);
  // Il watchdog conta la ricerca GNSS come un ciclo a parte
  ModemBusySinceTick = xTaskGetTickCount();
  runGnssIfDue();
  IsModemBusy = false;
}

void runGnssIfDue() {
  uint32_t now = xTaskGetTickCount();
  // Differenza con segno: funziona anche quando il contatore dei tick si azzera
  if (gnssTried && (int32_t)(now - gnssNextTick) < 0) return;
  gnssTried = true;

  Serial1.begin(MODEM_BAUD_RATE);
  GnssPosition pos;
  Sim7080::GnssResult result = modem.gnssFix(pos, GNSS_TIMEOUT_MS);
  if (result == Sim7080::GNSS_FIX) {
    gnssPosition = pos;
    gnssPending  = true;
    gnssNextTick = now + GNSS_PERIOD_S * WIND_CLOCK_TICK_HZ;  // ms2tick traboccherebbe a 32 bit
    Log.print("Posizione: ");
    Log.print(pos.lat, 5);
    Log.print(", ");
    Log.print(pos.lon, 5);
    Log.print(" errore stimato (m): ");
    Log.println(pos.hpa, 1);
  } else if (result == Sim7080::GNSS_NO_FIX) {
    gnssNextTick = now + GNSS_RETRY_S * WIND_CLOCK_TICK_HZ;
  } else {
    // Modem muto o spento: non era un tentativo vero, si riprova al ciclo dopo
    gnssTried = false;
  }
  modem.standby();
  Serial1.end();
}

// Il modem non viene mai spento: se il ciclo fallisce resta in standby e
// il ciclo successivo riprova a collegarsi
void runModemCycle(const WindReport& report) {
  Serial1.begin(MODEM_BAUD_RATE);

  if (modem.connect(MODEM_APN, COAP_SERVER_IP, COAP_SERVER_PORT, MODEM_NETWORK_MODE) &&
      syncClockIfNeeded() && !sendReport(report)) {
    // Con la rete c'era ma l'invio e' fallito: a volte il modem risponde ERROR
    // ad AT+CCOAPACTION o va in PSM prima di trasmettere. Un secondo tentativo
    // di solito passa. Senza rete non si riprova: il ciclo durerebbe troppo.
    Log.println("Invio fallito, riprovo");
    if (modem.connect(MODEM_APN, COAP_SERVER_IP, COAP_SERVER_PORT, MODEM_NETWORK_MODE)) {
      sendReport(report);
    }
  }

  modem.standby();
  Serial1.end();  // la UART attiva impedisce alla CPU il sonno piu' profondo
}

// ============================================================
// Watchdog
// ============================================================
void startWatchdog() {
  // Una volta avviato si ferma solo con un reset: riscriverlo non ha effetto
  NRF_WDT->CONFIG = (WDT_CONFIG_HALT_Pause << WDT_CONFIG_HALT_Pos) |
                    (WDT_CONFIG_SLEEP_Run << WDT_CONFIG_SLEEP_Pos);
  NRF_WDT->CRV  = WDT_TIMEOUT_S * 32768UL;  // clock a 32,768 kHz
  NRF_WDT->RREN = WDT_RREN_RR0_Msk;
  NRF_WDT->TASKS_START = 1;
}

void feedWatchdog() {
  if (IsModemBusy &&
      xTaskGetTickCount() - ModemBusySinceTick > ms2tick(MODEM_CYCLE_MAX_S * 1000UL)) {
    return;  // ciclo del modem bloccato: il watchdog riavviera' la XIAO
  }
  NRF_WDT->RR[0] = WDT_RR_RR_Reload;
}

bool sendReport(const WindReport& report) {
  // Il modem riparte ogni volta da capo: un contatore qui evita che il server
  // scambi i messaggi dopo una riaccensione per duplicati di quelli precedenti.
  static uint16_t messageId = (uint16_t)millis();

  char payload[160];
  if (!formatSignedWindPayload(payload, sizeof(payload), NODE_NAME, report,
                               windClock.timestamp(report.closedTick), NODE_KEY,
                               gnssPending ? &gnssPosition : nullptr)) {
    Log.println("Report troppo lungo");
    return false;
  }

  bool sent = modem.coapPost(messageId++, COAP_PATH, COAP_CONTENT_FORMAT_JSON,
                             payload, COAP_CONFIRMABLE);
  if (sent) gnssPending = false;
  Log.print(sent ? "CoAP inviato: " : "CoAP non inviato: ");
  Log.println(payload);
  return sent;
}

// Il campo n del messaggio e' l'ora di misura: senza un'ora valida il server lo scarterebbe.
// Se la sincronizzazione fallisce ma l'ora e' ancora buona, si invia comunque.
bool syncClockIfNeeded() {
  if (!windClock.needsSync(xTaskGetTickCount())) return true;

  uint32_t unixSeconds;
  if (modem.syncTime(NTP_SERVER, unixSeconds)) {
    windClock.sync(unixSeconds, xTaskGetTickCount());
    return true;
  }
  Log.println("Sincronizzazione NTP fallita");
  return windClock.usable(xTaskGetTickCount());
}

// ============================================================
// BLE – Setup
// ============================================================
// Con l'MTU predefinito (23) il browser legge la stringa a pezzi da 22 byte: se il
// valore cambia tra un pezzo e l'altro ne incolla due diverse (es. "X:1" + "13.4").
// Con 64 la stringa (max 48 byte) arriva in una sola lettura.
#define BLE_MTU 64

void bleConnectCallback(uint16_t connHandle) {
  // Se il telefono non chiede un MTU piu' grande, lo chiede il sensore
  BLEConnection* conn = Bluefruit.Connection(connHandle);
  if (conn) conn->requestMtuExchange(BLE_MTU);
}

void setupBLE() {
  // Va configurato prima di begin()
  Bluefruit.configPrphConn(BLE_MTU, BLE_GAP_EVENT_LENGTH_DEFAULT,
                           BLE_GATTS_HVN_TX_QUEUE_SIZE_DEFAULT,
                           BLE_GATTC_WRITE_CMD_TX_QUEUE_SIZE_DEFAULT);
  Bluefruit.begin();
  Bluefruit.Periph.setConnectCallback(bleConnectCallback);
  Bluefruit.setTxPower(0);
  Bluefruit.setName("WindSensor");

  windService.begin();

  bleWindData.setProperties(CHR_PROPS_READ | CHR_PROPS_NOTIFY);
  bleWindData.setPermission(SECMODE_OPEN, SECMODE_NO_ACCESS);
  bleWindData.setMaxLen(48);
  bleWindData.begin();
  bleWindData.write("S:0.0 M:0.0 R:0.0 X:0.0 D:0 N", 30);

  Bluefruit.Advertising.addFlags(BLE_GAP_ADV_FLAGS_LE_ONLY_GENERAL_DISC_MODE);
  Bluefruit.Advertising.addTxPower();
  Bluefruit.Advertising.addService(windService);
  Bluefruit.ScanResponse.addName();
  Bluefruit.Advertising.setInterval(160, 3200);
  Bluefruit.Advertising.setFastTimeout(30);

  Log.println("BLE configurato, radio spento.");
}

// ============================================================
// BLE – Avvia advertising
// ============================================================
void startAdvertising() {
  if (!isAdvertising) {
    Bluefruit.Advertising.start(0);
    isAdvertising = true;
    Log.println("BLE advertising ON");
  }
}

// ============================================================
// BLE – Ferma advertising
// ============================================================
void stopAdvertising() {
  if (isAdvertising && !Bluefruit.connected()) {
    Bluefruit.Advertising.stop();
    isAdvertising = false;
    Log.println("BLE advertising OFF");
  }
}

// ============================================================
// BLE – Aggiorna caratteristica con stringa leggibile
// ============================================================
void updateBLE() {
  char buf[48];
  // R: raffica attuale (media sugli ultimi 3 s)
  // X: massimo di R nel periodo di invio, lo stesso valore mandato al server
  snprintf(buf, sizeof(buf), "S:%.1f M:%.1f R:%.1f X:%.1f D:%d %s",
           WindSpeed, WindSpeedMean, WindGust, WindSpeedMax,
           windCalDirection, windCompassDirection);

  bleWindData.write(buf, strlen(buf));

  if (Bluefruit.connected()) {
    bleWindData.notify(buf, strlen(buf));
  }
}

// ============================================================
// Timer ogni 500 ms
// ============================================================
void isr_timer_cb(TimerHandle_t xTimerID) {
  (void)xTimerID;
  TimerCount++;

  // report ogni REPORT_PERIOD_S (2 tick al secondo), impostato prima di risvegliare il loop
  uint16_t period = IsFirstReportSent ? REPORT_PERIOD_S : FIRST_REPORT_S;
  if (TimerCount >= period * 2) {
    IsReportRequired  = true;
    IsFirstReportSent = true;
    TimerCount = 0;
  }

  // campione ogni 2 tick (1 s)
  if (TimerCount % 2 == 0) {
    IsBLEUpdateRequired = true;
    xSemaphoreGive(sampleSemaphore);
  }
}

// ============================================================
// ISR – Rotazione anemometro
// ============================================================
void isr_rotation() {
  // Tick e non millis(): vedi wind_clock.h, il salto conterebbe un impulso in piu'
  uint32_t now = xTaskGetTickCount();
  if ((now - ContactBounceTick) > ms2tick(DebounceMs)) {
    Rotations++;
    ContactBounceTick = now;
  }
}

// ============================================================
// Direzione vento
// ============================================================
#ifdef DUMMY_WIND
// ============================================================
// Dati finti per provare modem e server senza sensori collegati.
// Simulano gli impulsi e la banderuola, cosi' media, raffica e
// direzione passano per gli stessi calcoli del vento vero.
// ============================================================
float dummyPhase(uint32_t tick, float periodS) {
  return 2.0f * PI * fmodf((float)tick / WIND_CLOCK_TICK_HZ, periodS) / periodS;
}

// Vento fra 6 e 18 kn con ciclo di 10 minuti, piu' una raffica di qualche secondo ogni 2 minuti
uint32_t dummyRotations(uint32_t tick, float elapsedS) {
  static float carry = 0.0f;  // la parte frazionaria degli impulsi passa al campione dopo
  float kn = 12.0f + 6.0f * sinf(dummyPhase(tick, 600.0f));
  if (fmodf((float)tick / WIND_CLOCK_TICK_HZ, 120.0f) < 4.0f) kn += 8.0f;
  float pulses = kn / KnPerPulsePerSecond * elapsedS + carry;
  uint32_t whole = (uint32_t)pulses;
  carry = pulses - whole;
  return whole;
}

// Direzione che oscilla fra 180° e 260° con ciclo di 15 minuti
int dummyVane(uint32_t tick) {
  float dir = 220.0f + 40.0f * sinf(dummyPhase(tick, 900.0f));
  return (int)lroundf(dir * 1023.0f / 360.0f);
}
#endif

void getWindDirection() {
#ifdef DUMMY_WIND
  vaneValue        = dummyVane(xTaskGetTickCount());
#else
  digitalWrite(VanePowerPin, HIGH);
  delay(VaneSettleMs);  // delay() addormenta la CPU, delayMicroseconds() no
  analogRead(WindVanePin);  // la prima conversione dopo l'accensione si scarta
  vaneValue        = analogRead(WindVanePin);
#ifdef VANE_I2C_PROBE  // prova: legge l'AS5600 in I2C (SDA D4, SCL D5, indirizzo 0x36)
  {
    static bool wireOn = false;
    if (!wireOn) { Wire.begin(); wireOn = true; }
    auto rd = [](uint8_t reg, uint8_t n, uint8_t *buf) -> bool {
      Wire.beginTransmission(0x36); Wire.write(reg);
      if (Wire.endTransmission(false) != 0) return false;
      if (Wire.requestFrom((uint8_t)0x36, n) != n) return false;
      for (uint8_t i = 0; i < n; i++) buf[i] = Wire.read();
      return true;
    };
    uint8_t zmco, conf[2], st, raw[2], agc, mag[2];
    if (!rd(0x00, 1, &zmco)) {
      Log.println("I2C: AS5600 non risponde");
    } else {
      rd(0x07, 2, conf); rd(0x0B, 1, &st); rd(0x0C, 2, raw); rd(0x1A, 1, &agc); rd(0x1B, 2, mag);
      int rawAngle = ((raw[0] & 0x0F) << 8) | raw[1];
      Log.print("I2C: ZMCO "); Log.print(zmco & 3);
      Log.print(" OUTS "); Log.print((conf[1] >> 4) & 3);
      Log.print(" PM "); Log.print(conf[1] & 3);
      Log.print(" | magnete "); Log.print((st & 0x20) ? "presente" : "ASSENTE");
      if (st & 0x10) Log.print(" DEBOLE");
      if (st & 0x08) Log.print(" FORTE");
      Log.print(" AGC "); Log.print(agc);
      Log.print(" campo "); Log.print(((mag[0] & 0x0F) << 8) | mag[1]);
      Log.print(" | angolo "); Log.print(rawAngle * 360.0f / 4096.0f, 1);
      Log.print(" | A3 "); Log.println(vaneValue);
    }
  }
#endif
#ifdef VANE_PROBE  // prova: OUT e' pilotato? con i pull interni (~13 kOhm) non deve cambiare
  pinMode(WindVanePin, INPUT_PULLDOWN); delay(2); int vaneDown = analogRead(WindVanePin);
  pinMode(WindVanePin, INPUT_PULLUP);   delay(2); int vaneUp   = analogRead(WindVanePin);
  pinMode(WindVanePin, INPUT);
  Log.print("A3 normale "); Log.print(vaneValue); Log.print(" pull-down "); Log.print(vaneDown);
  Log.print(" pull-up "); Log.println(vaneUp);
#endif
#ifndef VANE_ALWAYS_ON  // prova: AS5600 sempre alimentato, per misurare OUT col tester
  digitalWrite(VanePowerPin, LOW);
#endif
#endif
  // Con DIR a GND l'angolo cresce girando in senso orario visto dal lato del
  // magnete. Se la direzione gira al contrario, sposta DIR su VCC.
  windDirection    = map(min(vaneValue, VaneFullScale), 0, VaneFullScale, 0, 360);
  windCalDirection = windDirection + VaneOffset;

  if (windCalDirection > 360) windCalDirection -= 360;
  if (windCalDirection <   0) windCalDirection += 360;

  if      (windCalDirection <  22) strncpy(windCompassDirection, "N",  4);
  else if (windCalDirection <  67) strncpy(windCompassDirection, "NE", 4);
  else if (windCalDirection < 112) strncpy(windCompassDirection, "E",  4);
  else if (windCalDirection < 157) strncpy(windCompassDirection, "SE", 4);
  else if (windCalDirection < 212) strncpy(windCompassDirection, "S",  4);
  else if (windCalDirection < 247) strncpy(windCompassDirection, "SW", 4);
  else if (windCalDirection < 292) strncpy(windCompassDirection, "W",  4);
  else if (windCalDirection < 337) strncpy(windCompassDirection, "NW", 4);
  else                             strncpy(windCompassDirection, "N",  4);
}
