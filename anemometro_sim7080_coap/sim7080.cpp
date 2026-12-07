#include "sim7080.h"
#include "wind_clock.h"
#include "log_serial.h"

// Durata dell'impulso e attesa da verificare sul Hardware Design del modulo
#define PWRKEY_PULSE_MS    1200UL
// Visto sul modem vero: bloccato, ignora UART e impulsi brevi; tenuto premuto
// cosi' a lungo PWRKEY lo fa ripartire (il manuale da' il reset oltre ~12,6 s)
#define PWRKEY_RESET_MS    15000UL
#define BOOT_TIMEOUT_MS    20000UL
#define POWER_OFF_MS       10000UL
#define SIM_TIMEOUT_MS     10000UL
#define ATTACH_TIMEOUT_MS  180000UL  // il primo attach Cat-M/NB-IoT e' lento
#define ATTACH_RESTART_MS  90000UL   // senza rete a meta' attesa riavvia la radio
#define PDP_TIMEOUT_MS     30000UL
#define PDP_RESPONSE_MS    10000UL
#define PDP_RETRY_MS       500UL
#define CFUN_TIMEOUT_MS    10000UL   // massimo indicato dal manuale
#define ACTION_TIMEOUT_MS  10000UL
#define NTP_TIMEOUT_MS     30000UL
#define NTP_ATTEMPTS       3
#define NTP_RETRY_MS       3000UL    // appena uscito dal PSM il DNS puo' non essere pronto
#define COAP_ACK_MS        100000UL  // comprende le ritrasmissioni CON del modem
#define GNSS_POLL_MS       2000UL
#define GNSS_LOG_EVERY     5        // risposta GNSS sul log ogni 5 letture (10 s)
// Il primo fix con pochi satelliti puo' sbagliare di chilometri (visto: HPA 10 km
// con 4 satelliti): si continua finche' l'errore stimato non scende sotto questa soglia
#define GNSS_TARGET_HPA_M  50.0f
#define POLL_MS            5
#define FLUSH_MAX_BYTES    2048  // un modem che trasmette senza sosta non blocca il task

#define COAP_CODE_POST     2
#define COAP_MID_LIMIT     10000  // il modem risponde ERROR a CCOAPPARA con MID oltre 9999

// Di fabbrica un modem puo' avere NB-IoT solo sulla banda 8, con cui in Italia
// non trova rete: Vodafone NB-IoT usa la banda 20.
#define NB_IOT_BANDS       "3,8,20"
#define AT_LINE_MAX        559  // limite della riga di comando secondo il manuale

// Valori richiesti alla rete, che puo' assegnarne altri (vedi AT+CPSMRDP).
// Codifica in 3GPP TS 24.008: 3 bit di unita' + 5 bit di valore.
// L'active time e' il minimo diverso da zero, cosi' il modem dorme subito dopo
// l'invio. Per il manuale un valore assegnato pari a 0 indica PSM non supportato.
// Il modem normalizza il valore che riceve e AT+CPSMS? riporta questo: con un'altra
// scrittura della stessa durata verrebbe riscritto in flash a ogni risveglio.
#define PSM_PERIODIC_TAU   "00001100"  // unita' 10 min x 12 = 2 ore
#define PSM_ACTIVE_TIME    "00000011"  // unita' 2 s x 3 = 6 s: con 2 s il modem si addormentava prima di spedire

Sim7080::Sim7080(Stream& at, uint8_t pwrkeyPin, uint8_t pwrkeyActive)
  : _at(at), _pwrkeyPin(pwrkeyPin), _pwrkeyActive(pwrkeyActive) {}

void Sim7080::begin() {
  // Con il transistor la linea flottante potrebbe premere PWRKEY
  if (_pwrkeyActive != LOW) {
    pinMode(_pwrkeyPin, OUTPUT);
    digitalWrite(_pwrkeyPin, LOW);
  }
}

// ── Primitive AT ─────────────────────────────────────────────
// Le righe sono salvate senza spazi: il manuale riporta sia "+CPIN: READY"
// sia "+CPIN:READY", e allo stesso modo per le altre risposte.
bool Sim7080::lineStartsWith(const char* token) const {
  const char* l = _line;
  for (; *token; token++) {
    if (*token == ' ') continue;
    if (*l++ != *token) return false;
  }
  return true;
}

void Sim7080::handleUrc() {
  if (lineStartsWith("+APP PDP: 0,DEACTIVE") || lineStartsWith("+CCOAPACTION: 3")) {
    _connected = false;
  }
}

// Con SIM7080_TRACE ogni comando e ogni riga ricevuta vanno anche sulla USB
#ifdef SIM7080_TRACE
#define TRACE(prefix, text) do { Log.print(prefix); Log.println(text); } while (0)
#else
#define TRACE(prefix, text) do {} while (0)
#endif

void Sim7080::flushInput() {
  _lineLen = 0;
  for (size_t n = 0; n < FLUSH_MAX_BYTES && _at.available(); n++) {
    char c = _at.read();
    if (c == '\n') {
      _line[_lineLen] = '\0';
      _lineLen = 0;
      if (_line[0]) TRACE("<< ", _line);
      handleUrc();
    } else if (c != '\r' && c != ' ' && _lineLen < sizeof(_line) - 1) {
      _line[_lineLen++] = c;
    }
  }
  _lineLen = 0;
}

void Sim7080::sendCmd(const char* cmd) {
  flushInput();  // scarta le risposte tardive del comando precedente
  TRACE(">> ", cmd);
  _at.print(cmd);
  _at.print("\r");
}

// Legge righe fino a una che inizia con ok (true) oppure con fail o
// che contiene ERROR (false). Le altre righe, URC compresi, sono ignorate.
bool Sim7080::waitLine(const char* ok, const char* fail, uint32_t timeoutMs) {
  _lineLen = 0;
  uint32_t start = xTaskGetTickCount();
  while (xTaskGetTickCount() - start < ms2tick(timeoutMs)) {
    if (!_at.available()) {
      delay(POLL_MS);  // cede la CPU al task di campionamento
      continue;
    }
    char c = _at.read();
    if (c == '\r' || c == ' ') continue;
    if (c != '\n') {
      if (_lineLen < sizeof(_line) - 1) _line[_lineLen++] = c;
      continue;
    }
    _line[_lineLen] = '\0';
    _lineLen = 0;
    if (_line[0] == '\0') continue;
    TRACE("<< ", _line);
    if (lineStartsWith(ok)) return true;
    if (fail && lineStartsWith(fail)) return false;
    if (strstr(_line, "ERROR")) return false;
    handleUrc();
  }
  return false;
}

bool Sim7080::command(const char* cmd, uint32_t timeoutMs) {
  sendCmd(cmd);
  return waitLine("OK", nullptr, timeoutMs);
}

// true se la risposta contiene una riga che inizia con expected, prima di OK.
// Si legge comunque fino all'OK finale: le righe rimaste, arrivate dopo,
// sarebbero prese per la risposta al comando successivo (visto sul modem vero:
// il resto di AT+CGDCONT? letto come risposta ad AT+CFUN?).
bool Sim7080::query(const char* cmd, const char* expected, uint32_t timeoutMs) {
  sendCmd(cmd);
  if (!waitLine(expected, "OK", timeoutMs)) return false;
  char found[sizeof(_line)];
  memcpy(found, _line, sizeof(found));
  waitLine("OK", nullptr, timeoutMs);
  memcpy(_line, found, sizeof(_line));
  return true;
}

// ── Accensione e spegnimento ─────────────────────────────────
// Piu' tentativi: un impulso a un modem solo lento lo spegnerebbe
bool Sim7080::isAlive() {
  for (uint8_t i = 0; i < 3; i++) {
    if (command("AT", 500)) return true;
  }
  return false;
}

bool Sim7080::waitAlive(uint32_t timeoutMs) {
  uint32_t start = xTaskGetTickCount();
  while (xTaskGetTickCount() - start < ms2tick(timeoutMs)) {
    if (isAlive()) return true;
    delay(500);
  }
  return false;
}

// Accende o risveglia il modem se non risponde
bool Sim7080::wake() {
  if (isAlive()) return true;
  pulsePwrkey();
  // Se il modem era acceso ma non rispondeva, l'impulso l'ha spento
  // (NORMAL POWER DOWN): un secondo impulso lo riaccende subito
  if (waitAlive(BOOT_TIMEOUT_MS)) return true;
  pulsePwrkey();
  if (waitAlive(BOOT_TIMEOUT_MS)) return true;
  // Modem bloccato: nessuna risposta nemmeno ai due impulsi brevi
  Log.println("SIM7080: bloccato, PWRKEY tenuto 15 s");
  pulsePwrkey(PWRKEY_RESET_MS);
  if (waitAlive(BOOT_TIMEOUT_MS)) return true;
  // Se il reset l'ha lasciato spento, un impulso breve lo riaccende
  pulsePwrkey();
  return waitAlive(BOOT_TIMEOUT_MS);
}

void Sim7080::pulsePwrkey(uint32_t ms) {
  Log.println("SIM7080: impulso PWRKEY");
  pinMode(_pwrkeyPin, OUTPUT);
  digitalWrite(_pwrkeyPin, _pwrkeyActive);
  delay(ms);
  // Attivo basso: a riposo la linea resta flottante, mai forzata a 3.3 V
  if (_pwrkeyActive == LOW) pinMode(_pwrkeyPin, INPUT);
  else                      digitalWrite(_pwrkeyPin, LOW);
}

void Sim7080::standby() {
  _connected = false;
  Log.println("SIM7080: in standby, entrera' in PSM");
}

void Sim7080::powerOff() {
  sendCmd("AT+CPOWD=1");
  // Se non risponde e' gia' spento oppure bloccato: un impulso potrebbe
  // accenderlo, quindi si insiste solo se risponde ancora ai comandi.
  if (!waitLine("NORMAL POWER DOWN", nullptr, POWER_OFF_MS) && isAlive()) {
    pulsePwrkey();
  }
  _connected = false;
  Log.println("SIM7080: spento");
}

// ── Rete ─────────────────────────────────────────────────────
// Non e' un errore bloccante: senza PSM il modem funziona, consumando di piu'
void Sim7080::configurePsm() {
  char cmd[64];
  snprintf(cmd, sizeof(cmd), "+CPSMS: 1,,,\"%s\",\"%s\"", PSM_PERIODIC_TAU, PSM_ACTIVE_TIME);
  if (query("AT+CPSMS?", cmd)) return;

  snprintf(cmd, sizeof(cmd), "AT+CPSMS=1,,,\"%s\",\"%s\"", PSM_PERIODIC_TAU, PSM_ACTIVE_TIME);
  if (!command(cmd)) Log.println("SIM7080: configurazione PSM fallita");
}

bool Sim7080::configureNetwork(const char* apn, const char* networkMode) {
  char expectedMode[16];
  snprintf(expectedMode, sizeof(expectedMode), "+CMNB: %s", networkMode);
  char expectedApn[96];
  snprintf(expectedApn, sizeof(expectedApn), "+CGDCONT: 1,\"IP\",\"%s\"", apn);

  // Sono salvati nel modem: riscriverli a ogni accensione costringerebbe a ripetere CFUN e
  // allungherebbe la registrazione. Se una lettura non da' OK il modem non e' ancora pronto,
  // e non si puo' dire che i valori siano diversi: si riprova al prossimo avvio.
  const char* const reads[][2] = {
    {"AT+CMNB?", expectedMode},
    {"AT+CBANDCFG?", "+CBANDCFG: \"NB-IOT\"," NB_IOT_BANDS},
    {"AT+CGDCONT?", expectedApn},
  };
  // Una risposta con caratteri persi sembrerebbe un valore diverso: si
  // riscrive solo se anche una seconda lettura lo conferma.
  bool different = false;
  for (const auto& read : reads) {
    if (query(read[0], read[1])) continue;
    if (!lineStartsWith("OK")) return true;
    if (query(read[0], read[1])) continue;
    if (!lineStartsWith("OK")) return true;
    different = true;
  }
  if (!different) return true;

  char writeMode[16];
  snprintf(writeMode, sizeof(writeMode), "AT+CMNB=%s", networkMode);
  char writeApn[96];
  snprintf(writeApn, sizeof(writeApn), "AT+CGDCONT=1,\"IP\",\"%s\"", apn);
  // Alcuni operatori richiedono l'APN gia' in fase di registrazione.
  // La radio va riaccesa anche se una scrittura fallisce: spenta, il modem
  // non si registrerebbe piu' fino al riavvio della radio in waitAttach.
  if (!command("AT+CFUN=0", CFUN_TIMEOUT_MS)) return false;
  bool written = command(writeMode)
              && command("AT+CBANDCFG=\"NB-IOT\"," NB_IOT_BANDS)
              && command(writeApn);
  bool radioOn = command("AT+CFUN=1", CFUN_TIMEOUT_MS);
  return written && radioOn;
}

bool Sim7080::waitSimReady(uint32_t timeoutMs) {
  uint32_t start = xTaskGetTickCount();
  while (xTaskGetTickCount() - start < ms2tick(timeoutMs)) {
    if (query("AT+CPIN?", "+CPIN: READY")) return true;
    delay(500);
  }
  return false;
}

void Sim7080::logRadioStatus() {
  if (query("AT+CSQ", "+CSQ:")) {
    Log.print("SIM7080: segnale ");
    Log.println(_line);
  }
  if (query("AT+CEREG?", "+CEREG:")) {
    Log.print("SIM7080: registrazione ");
    Log.println(_line);
  }
}

// A volte il modem resta a cercare la rete senza trovarla, mentre dopo un
// riavvio si registra subito: a meta' attesa la radio viene spenta e
// riaccesa, e la ricerca riparte da capo.
bool Sim7080::waitAttach(uint32_t timeoutMs) {
  uint32_t start = xTaskGetTickCount();
  bool restarted = false;
  for (uint32_t poll = 0; xTaskGetTickCount() - start < ms2tick(timeoutMs); poll++) {
    if (query("AT+CGATT?", "+CGATT: 1")) return true;
    if (!restarted && xTaskGetTickCount() - start >= ms2tick(ATTACH_RESTART_MS)) {
      restarted = true;
      Log.println("SIM7080: rete non trovata, riavvio la radio");
      command("AT+CFUN=0", CFUN_TIMEOUT_MS);
      command("AT+CFUN=1", CFUN_TIMEOUT_MS);
      continue;
    }
    // Ogni 30 s segnale e stato della registrazione: dicono se il modem non
    // sente la rete (CSQ 99), la sta cercando (CEREG 2) o e' rifiutato (CEREG 3)
    if (poll % 15 == 14) logRadioStatus();
    delay(2000);
  }
  return false;
}

bool Sim7080::activatePdp(const char* apn) {
  if (query("AT+CNACT?", "+CNACT: 0,1")) return true;

  char cmd[96];
  snprintf(cmd, sizeof(cmd), "AT+CNCFG=0,1,\"%s\"", apn);

  // Dopo il PSM AT+CGATT? riporta 1 anche se la radio non e' ancora pronta: i primi
  // tentativi falliscono con DEACTIVE, per circa 4 s nelle prove con il modem vero.
  // Allo stesso modo AT+CNCFG a volte resta qualche secondo senza risposta.
  bool configured = false;
  uint8_t unanswered = 0;
  uint32_t start = xTaskGetTickCount();
  while (xTaskGetTickCount() - start < ms2tick(PDP_TIMEOUT_MS)) {
    if (!configured && !(configured = command(cmd))) {
      // Visto sul modem vero: dopo SMS Ready ed EXITPSM a volte smette di
      // rispondere del tutto e resta muto anche ai cicli successivi
      if (++unanswered >= 2 && !isAlive()) {
        _silent = true;
        return false;
      }
      delay(PDP_RETRY_MS);
      continue;
    }
    sendCmd("AT+CNACT=0,1");
    if (waitLine("+APP PDP: 0,ACTIVE", "+APP PDP: 0,DEACTIVE", PDP_RESPONSE_MS)) return true;
    delay(PDP_RETRY_MS);
  }
  return false;
}

// Se il modem diventa muto a meta' connessione lo si spegne con un impulso,
// e il secondo tentativo lo trova spento e lo riaccende.
bool Sim7080::connect(const char* apn, const char* host, uint16_t port, const char* networkMode) {
  if (connectOnce(apn, host, port, networkMode)) return true;
  if (!_silent) return false;
  Log.println("SIM7080: modem muto, lo riavvio");
  // Durante lo spegnimento risponde ancora per un attimo: senza attesa
  // sembrerebbe acceso e non verrebbe riacceso
  pulsePwrkey();
  delay(POWER_OFF_MS);
  return connectOnce(apn, host, port, networkMode);
}

bool Sim7080::connectOnce(const char* apn, const char* host, uint16_t port, const char* networkMode) {
  _connected = false;
  _silent = false;

  if (!wake()) {
    Log.println("SIM7080: nessuna risposta AT");
    return false;
  }
  command("ATE0");

  if (!configureNetwork(apn, networkMode)) {
    Log.println("SIM7080: configurazione rete fallita");
    return false;
  }
  // Una configurazione interrotta puo' aver lasciato la radio spenta: con
  // CFUN=0 la SIM risponde ERROR e il modem non si registrerebbe mai
  if (!query("AT+CFUN?", "+CFUN: 1") && lineStartsWith("OK")) {
    Log.println("SIM7080: radio spenta, la riaccendo");
    // Visto sul modem vero: una ricerca GNSS interrotta (XIAO riavviata) lascia
    // acceso anche il GNSS, e con il GNSS acceso la radio non trova la rete
    command("AT+CGNSPWR=0");
    command("AT+CFUN=1", CFUN_TIMEOUT_MS);
  }
  if (!waitSimReady(SIM_TIMEOUT_MS)) {
    Log.println("SIM7080: SIM non pronta");
    return false;
  }
  if (!waitAttach(ATTACH_TIMEOUT_MS)) {
    Log.println("SIM7080: rete non disponibile");
    return false;
  }
  // Solo ora: appena sveglio il modem risponde ad AT ma AT+CPSMS? da' ERROR
  configurePsm();
  if (!activatePdp(apn)) {
    Log.println("SIM7080: attivazione PDP fallita");
    return false;
  }

  command("AT+CCOAPTERM");  // da' ERROR se l'oggetto CoAP non esiste ancora

  char cmd[96];
  snprintf(cmd, sizeof(cmd), "AT+CCOAPURL=\"coap://%s:%u\"", host, port);
  if (!command("AT+CCOAPINIT") || !command(cmd)) {
    Log.println("SIM7080: inizializzazione CoAP fallita");
    return false;
  }

  // Il quarto valore e' l'active time assegnato dalla rete: 0 = PSM non supportato
  if (query("AT+CPSMRDP", "+CPSMRDP:")) Log.println(_line);

  Log.println("SIM7080: connesso");
  _connected = true;
  return true;
}

// ── Ora ──────────────────────────────────────────────────────
// Il manuale non indica il formato dell'ora restituita da AT+CNTP, mentre quello di
// AT+CCLK e' documentato: si sincronizza il modem con NTP e poi si legge il suo orologio.
bool Sim7080::syncTime(const char* ntpServer, uint32_t& unixSeconds) {
  char cmd[96];
  snprintf(cmd, sizeof(cmd), "AT+CNTP=\"%s\",0,0,0", ntpServer);
  if (!command(cmd)) return false;

  // Nelle prove, al risveglio dal PSM, AT+CNTP risponde a volte 62 (errore DNS)
  // e riesce al ciclo dopo: qualche tentativo evita di perdere il report.
  bool synced = false;
  for (int attempt = 0; attempt < NTP_ATTEMPTS && !synced; attempt++) {
    if (attempt > 0) delay(NTP_RETRY_MS);
    sendCmd("AT+CNTP");
    synced = waitLine("+CNTP: 1", "+CNTP:", NTP_TIMEOUT_MS);
  }
  if (!synced) return false;

  sendCmd("AT+CCLK?");
  if (!waitLine("+CCLK:", "OK", 2000)) return false;
  return parseModemClock(_line + strlen("+CCLK:"), unixSeconds);
}

// ── GNSS ─────────────────────────────────────────────────────
Sim7080::GnssResult Sim7080::gnssFix(GnssPosition& pos, uint32_t timeoutMs) {
  _connected = false;
  if (!wake()) {
    Log.println("SIM7080: nessuna risposta AT");
    return GNSS_NO_MODEM;
  }
  command("ATE0");

  // Con la rete attiva il GNSS non riceve: la radio cellulare va spenta
  command("AT+CFUN=0", CFUN_TIMEOUT_MS);
  bool fixed = false;
  if (command("AT+CGNSPWR=1")) {
    Log.println("SIM7080: GNSS acceso, cerco la posizione");
    uint32_t start = xTaskGetTickCount();
    for (uint32_t n = 0; xTaskGetTickCount() - start < ms2tick(timeoutMs); n++) {
      bool answered = query("AT+CGNSINF", "+CGNSINF:");
      // Per la diagnosi: il 15° campo e' il numero di satelliti in vista, il 17° l'errore
      if (answered && n % GNSS_LOG_EVERY == 0) {
        Log.print("GNSS: ");
        Log.println(_line);
      }
      GnssPosition p;
      if (answered && parseGnssInfo(_line + strlen("+CGNSINF:"), p) && (!fixed || p.hpa < pos.hpa)) {
        pos = p;
        fixed = true;
        if (pos.hpa <= GNSS_TARGET_HPA_M) {
          Log.print("GNSS: ");
          Log.println(_line);
          break;
        }
      }
      delay(GNSS_POLL_MS);
    }
    // Allo scadere si tiene comunque il fix migliore trovato
    command("AT+CGNSPWR=0");
  }
  // Sempre, anche dopo un errore: con la radio spenta il modem non si registrerebbe piu'
  command("AT+CFUN=1", CFUN_TIMEOUT_MS);
  Log.println(fixed ? "SIM7080: posizione trovata" : "SIM7080: posizione non trovata");
  return fixed ? GNSS_FIX : GNSS_NO_FIX;
}

// ── CoAP ─────────────────────────────────────────────────────
bool Sim7080::coapPost(uint16_t messageId, const char* path, uint8_t contentFormat,
                       const char* payload, bool confirmable) {
  flushInput();  // un URC arrivato tra due invii puo' segnalare la rete persa
  if (!_connected) return false;

  char cmd[AT_LINE_MAX + 1];
  int n = snprintf(cmd, sizeof(cmd),
                   "AT+CCOAPPARA=\"CODE\",%d,\"TYPE\",\"%s\",\"MID\",%u,"
                   "\"URI-PATH\",0,\"%s\",\"CONTENT-FORMAT\",%u,\"PAYLOAD\",1,\"",
                   COAP_CODE_POST, confirmable ? "CON" : "NON", messageId % COAP_MID_LIMIT,
                   path, contentFormat);

  // Il payload e' passato in esadecimale: le virgolette del JSON
  // chiuderebbero la stringa del comando AT.
  size_t payloadLen = strlen(payload);
  if (n < 0 || (size_t)n + payloadLen * 2 + 2 > sizeof(cmd)) return false;
  for (size_t i = 0; i < payloadLen; i++) {
    n += snprintf(cmd + n, sizeof(cmd) - n, "%02x", (uint8_t)payload[i]);
  }
  cmd[n++] = '"';
  cmd[n]   = '\0';

  bool sent = command(cmd);
  if (sent) {
    // Indica alla rete che puo' rilasciare subito la connessione, cosi' il PSM
    // arriva prima. Il manuale lo prevede solo per NB-IoT: l'esito non conta.
    command(confirmable ? "AT+CRAI=2,0" : "AT+CRAI=1,0");

    sendCmd("AT+CCOAPACTION");
    sent = waitLine("+CCOAPACTION: 0,", "+CCOAPACTION:", ACTION_TIMEOUT_MS);
  }
  if (sent && confirmable) {
    sent = waitLine("+CCOAPRECV:", "+CCOAPACTION:", COAP_ACK_MS);
    command("AT+CCOAPACTION=5");  // la risposta non serve: libera la coda
  }

  if (!sent) _connected = false;
  return sent;
}
