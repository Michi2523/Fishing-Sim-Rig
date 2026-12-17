/*
  Angelsimulator "Fisch-Box" – Sketch fuer die BOX (ESP32 Nr. 1)

  Hardware: ESP32 DevKitC (30 oder 38 Pins), BTS7960, 775-Motor, AS5600 an der Trommelwelle.
  Board in der Arduino IDE: "ESP32 Dev Module", Arduino-ESP32-Core 3.x.
  Bibliotheken: keine zusaetzlichen (Wire, WiFi und esp_now sind im Core).

  Die Box regelt die Kraft (1000-mal pro Sekunde) und spielt die Fische.
  Das Display-Pult (angelsimulator_pult.ino) schickt per ESP-NOW "Auswerfen"
  mit Angelart und Weite; die Box schickt 20-mal pro Sekunde ihren Zustand zurueck.

  Kraftregelung:  Spannung = V_PRO_N * Kraft + V_PRO_MPS * Schnurtempo
  Beide Werte misst der Kalibriermodus: Taster beim Einschalten gedrueckt halten.

  ERSTER TEST: MAX_KRAFT_N auf 10 lassen, Rollenbremse locker, Schutzbrille!
*/

#include <Wire.h>
#include <WiFi.h>
#include <esp_now.h>

// ---------------- Kalibrierwerte (aus dem Kalibriermodus) ----------------
float V_PRO_N   = 0.16;   // Volt je Newton Zug im Stillstand
float V_PRO_MPS = 3.2;    // Volt, die der Motor je m/s Schnurtempo selbst erzeugt

// ---------------- Einstellungen ----------------
const float MAX_KRAFT_N     = 10.0;  // harte Obergrenze (spaeter 20-25)
const float WARTE_ZUG_N     = 1.0;   // Grundspannung, damit die Schnur nie durchhaengt
const float WURF_ZUG_N      = 3.0;   // Zug beim Auswerfen
const float WURF_TEMPO      = 2.0;   // m/s beim Auswerfen
const float RUHE_TEMPO      = 0.5;   // m/s, so schnell schwimmt ein Fisch ohne Flucht
const float KOEDER_ZUG_N    = 2.0;   // Widerstand des Koeders beim Raubfischen
const float WOBBLER_N       = 0.8;   // Vibration des Wobblers
const float WOBBLER_HZ      = 12.0;

const float ANHIEB_TEMPO    = 1.2;   // m/s Ruck Richtung Rute = Anhieb
const float REISS_TEMPO     = 2.0;   // m/s Ruck Richtung Rute im Drill = Schnurbruch
const float SCHLAFF_TEMPO   = 0.35;  // m/s Schnur laeuft ohne Widerstand zur Trommel

const float MAX_STROM_A     = 15.0;
const float BREMS_EIN_V     = 14.5;
const float BREMS_AUS_V     = 13.5;
const float BUS_MAX_V       = 15.5;

const float TROMMEL_D_M     = 0.030;
const int   ENCODER_RICHTUNG = 1;    // auf -1, falls die Schnurlaenge beim Einziehen sinkt
const float TEILER_FAKTOR   = (10.0 + 2.2) / 2.2;
const float IS_A_PRO_V      = 8.5;

// Pins Box (siehe Verkabelungsplan)
const int PIN_RPWM   = 25;
const int PIN_LPWM   = 26;
const int PIN_EN     = 33;
const int PIN_RIS    = 34;
const int PIN_LIS    = 35;
const int PIN_BUS    = 32;
const int PIN_BREMS  = 23;
const int PIN_TASTER = 27;
const int PIN_SDA    = 21;
const int PIN_SCL    = 22;

const int PWM_FREQ = 20000;
const int PWM_BITS = 10;
const int PWM_MAX  = (1 << PWM_BITS) - 1;

// ---------------- Funk (muss im Pult-Sketch gleich sein) ----------------
const uint16_t FUNK_ID = 0x4642;
enum BefehlTyp : uint8_t { CMD_AUSWERFEN = 1, CMD_ABBRUCH = 2 };
struct __attribute__((packed)) BefehlPaket {
  uint16_t id; uint8_t typ; uint8_t art; uint8_t weite;
};
struct __attribute__((packed)) StatusPaket {
  uint16_t id; uint8_t zustand; uint8_t art; uint8_t fisch; uint8_t ergebnis; uint8_t biss;
  float entfernung; float tempo; float zug; float maxZug; float ausdauer; float gewicht;
};
// Zustaende und Ergebnisse (gleiche Nummern im Pult)
enum Zustand : uint8_t { BEREIT, AUSWERFEN, WARTEN, EINHOLEN, ANBISS, DRILL, ENDE, FEHLER };
enum Ergebnis : uint8_t { E_KEIN, E_GELANDET, E_SCHNURBRUCH, E_BREMSE_ZU_FEST, E_AUSGESCHLITZT,
                          E_FISCH_WEG, E_KOEDER_ZURUECK, E_ABGEBROCHEN };
enum Art : uint8_t { GRUND = 0, RAUB = 1 };

// ---------------- Fische (Reihenfolge = Nummer, gleich im Pult) ----------------
enum Biss : uint8_t { RUN, ZUPF, ZUPF_RUN, EINSCHLAG };
struct Fisch {
  const char* name; Art art; float wMin, wMax; float kraft; float ausdauerSek; float flucht;
  uint8_t anteil; Biss biss; float vMin, vMax; float kopfAmp; float kopfHz;
};
const Fisch FISCHE[] = {
  // Grundfischen
  {"Karpfen",        GRUND, 2.0, 15, 22,  90, 2.0, 30, RUN,       0, 0, 0.06, 3},
  {"Brachse",        GRUND, 0.5,  4,  8,  25, 1.0, 30, ZUPF,      0, 0, 0.05, 4},
  {"Schleie",        GRUND, 0.5,  3,  9,  30, 1.0, 15, ZUPF,      0, 0, 0.05, 4},
  {"Graskarpfen",    GRUND, 3.0, 20, 24, 100, 2.5, 15, RUN,       0, 0, 0.06, 3},
  {"Schwarzer Amur", GRUND, 5.0, 30, 25, 140, 1.8, 10, ZUPF_RUN,  0, 0, 0.06, 3},
  // Raubfischen
  {"Hecht",          RAUB,  2.0, 15, 20,  50, 3.0, 35, EINSCHLAG, 0.5, 1.0, 0.25, 5},
  {"Zander",         RAUB,  1.0,  8, 14,  40, 2.0, 25, EINSCHLAG, 0.3, 0.6, 0.12, 6},
  {"Barsch",         RAUB,  0.2, 1.5, 6,  15, 1.5, 20, EINSCHLAG, 0.4, 0.9, 0.15, 7},
  {"Rapfen",         RAUB,  1.0,  6, 15,  35, 3.0, 12, EINSCHLAG, 1.0, 1.5, 0.10, 6},
  {"Wels",           RAUB,  5.0, 60, 25, 180, 1.5,  8, EINSCHLAG, 0.2, 0.5, 0.08, 2},
};
const int ANZAHL_FISCHE = sizeof(FISCHE) / sizeof(FISCHE[0]);

// ---------------- Zustand ----------------
Zustand zustand = BEREIT;
unsigned long zustandSeit = 0;
Art art = GRUND;
float weite = 25;
Ergebnis ergebnis = E_KEIN;
const char* fehlerText = "";

int   fischNr = -1;
float gewicht = 0, maxKraft = 0, ausdauerSek = 0, ausdauer = 1;
float rauschen = 0;
bool  flucht = false;
unsigned long fluchtEnde = 0, stillstandSeit = 0, reissSeit = 0, schlaffSeit = 0;
uint8_t bissSignal = 0;          // 1 = Biss laeuft (Pult piept)

int   zupferUebrig = 0;
bool  runNachZupfern = false;
unsigned long naechsterZupfer = 0, zupferEnde = 0, runEnde = 0, anhiebFensterEnde = 0;
unsigned long naechsterBissCheck = 0;
float tempoMittel = 0, ruckeln = 0;   // Einholtempo (positiv = einholen)

// Regelung
float sollKraft = 0;
float tempoGrenze = 99;
float busSpannung = 12.0, motorStrom = 0;
long  zaehler = 0, zaehlerNull = 0;
int   letzterWinkel = -1, encoderFehler = 0;
float schnurAufTrommel = 0, schnurTempo = 0;

// Funk
volatile bool neuerBefehl = false;
BefehlPaket befehl;
const uint8_t BROADCAST[6] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};

// ---------------- Hilfsfunktionen ----------------
float zufall() { return random(0, 10000) / 10000.0; }
float zufall(float a, float b) { return a + (b - a) * zufall(); }

void wechsle(Zustand z) { zustand = z; zustandSeit = millis(); }

void beende(Ergebnis e) {
  ergebnis = e;
  bissSignal = 0;
  flucht = false;
  wechsle(ENDE);
  Serial.printf("*** Ende: %d (%s, %.2f kg)\n", e, fischNr >= 0 ? FISCHE[fischNr].name : "-", gewicht);
}

int leseWinkel() {
  Wire.beginTransmission(0x36);
  Wire.write(0x0C);
  if (Wire.endTransmission(false) != 0) return -1;
  if (Wire.requestFrom(0x36, 2) != 2) return -1;
  int hi = Wire.read(), lo = Wire.read();
  return ((hi << 8) | lo) & 0x0FFF;
}

void motorAus() { ledcWrite(PIN_RPWM, 0); ledcWrite(PIN_LPWM, 0); }

void setzeSpannung(float volt) {
  float duty = volt / max(busSpannung, 6.0f);
  if (busSpannung > BUS_MAX_V && duty < 0) duty = 0;
  duty = constrain(duty, -0.95, 0.95);
  int wert = (int)(fabs(duty) * PWM_MAX);
  if (duty >= 0) { ledcWrite(PIN_LPWM, 0); ledcWrite(PIN_RPWM, wert); }
  else           { ledcWrite(PIN_RPWM, 0); ledcWrite(PIN_LPWM, wert); }
}

void fehler(const char* text) {
  digitalWrite(PIN_EN, LOW);
  motorAus();
  fehlerText = text;
  wechsle(FEHLER);
}

// ---------------- 1-kHz-Regelung ----------------
void regelTakt(float dt) {
  int w = leseWinkel();
  if (w < 0) {
    if (++encoderFehler > 20) fehler("AS5600 antwortet nicht");
  } else {
    encoderFehler = 0;
    int d = 0;
    if (letzterWinkel >= 0) {
      d = w - letzterWinkel;
      if (d > 2048) d -= 4096;
      if (d < -2048) d += 4096;
    }
    letzterWinkel = w;
    zaehler += ENCODER_RICHTUNG * d;
    float umfang = PI * TROMMEL_D_M;
    float tempoRoh = (ENCODER_RICHTUNG * d / 4096.0) * umfang / dt;
    schnurTempo += (tempoRoh - schnurTempo) * 0.1;
    schnurAufTrommel = (zaehler - zaehlerNull) / 4096.0 * umfang;
  }

  float bus = analogReadMilliVolts(PIN_BUS) / 1000.0 * TEILER_FAKTOR;
  busSpannung += (bus - busSpannung) * 0.05;
  if (busSpannung > BREMS_EIN_V) digitalWrite(PIN_BREMS, HIGH);
  if (busSpannung < BREMS_AUS_V) digitalWrite(PIN_BREMS, LOW);

  float is = max(analogReadMilliVolts(PIN_RIS), analogReadMilliVolts(PIN_LIS)) / 1000.0;
  motorStrom += (is * IS_A_PRO_V - motorStrom) * 0.05;
  if (motorStrom > MAX_STROM_A) fehler("Ueberstrom");

  if (zustand == FEHLER) { motorAus(); return; }

  float kraft = constrain((float)sollKraft, 0.0f, MAX_KRAFT_N);
  if (schnurTempo > tempoGrenze) kraft -= (schnurTempo - tempoGrenze) * 20.0;
  kraft = max(kraft, 0.0f);
  setzeSpannung(V_PRO_N * kraft + V_PRO_MPS * schnurTempo);
}

// ---------------- Funk ----------------
void beiEmpfang(const esp_now_recv_info_t* info, const uint8_t* daten, int len) {
  if (len != sizeof(BefehlPaket)) return;
  BefehlPaket p;
  memcpy(&p, daten, sizeof(p));
  if (p.id != FUNK_ID) return;
  befehl = p;
  neuerBefehl = true;
}

void sendeStatus() {
  StatusPaket s;
  s.id = FUNK_ID;
  s.zustand = zustand;
  s.art = art;
  s.fisch = fischNr < 0 ? 255 : fischNr;
  s.ergebnis = ergebnis;
  s.biss = bissSignal;
  s.entfernung = max(schnurAufTrommel, 0.0f);
  s.tempo = tempoMittel;
  s.zug = sollKraft;
  s.maxZug = maxKraft > 0 ? min(maxKraft, MAX_KRAFT_N) : MAX_KRAFT_N;
  s.ausdauer = ausdauer;
  s.gewicht = gewicht;
  esp_now_send(BROADCAST, (uint8_t*)&s, sizeof(s));
}

// ---------------- Taster ----------------
bool tasterGedrueckt() {
  static bool vorher = HIGH;
  static unsigned long letzte = 0;
  bool jetzt = digitalRead(PIN_TASTER);
  bool gedrueckt = (vorher == HIGH && jetzt == LOW && millis() - letzte > 200);
  if (gedrueckt) letzte = millis();
  vorher = jetzt;
  return gedrueckt;
}

// ---------------- Fische ----------------
void setzeFisch(int nr) {
  fischNr = nr;
  const Fisch& f = FISCHE[nr];
  float r = zufall();
  gewicht = f.wMin + (f.wMax - f.wMin) * r * r;        // kleine Fische haeufiger
  float anteilGross = (gewicht - f.wMin) / (f.wMax - f.wMin);
  maxKraft = f.kraft * (0.55 + 0.45 * anteilGross);
  ausdauerSek = f.ausdauerSek * (0.6 + 0.4 * anteilGross);
  ausdauer = 1.0;
  flucht = false;
  rauschen = 0;
  stillstandSeit = reissSeit = schlaffSeit = 0;
}

int waehleGrundfisch() {
  int summe = 0;
  for (int i = 0; i < ANZAHL_FISCHE; i++) if (FISCHE[i].art == GRUND) summe += FISCHE[i].anteil;
  int z = random(summe);
  for (int i = 0; i < ANZAHL_FISCHE; i++) {
    if (FISCHE[i].art != GRUND) continue;
    if (z < FISCHE[i].anteil) return i;
    z -= FISCHE[i].anteil;
  }
  return 0;
}

// ---------------- Spielschritte ----------------
void starteRunde(Art a, float w) {
  art = a;
  weite = constrain(w, 10.0f, 50.0f);
  zaehlerNull = zaehler;
  fischNr = -1; gewicht = 0; maxKraft = 0; ausdauer = 1;
  ergebnis = E_KEIN;
  Serial.printf("Auswerfen: %s, %.0f m. Buegel oeffnen!\n", art == GRUND ? "Grund" : "Raub", weite);
  wechsle(AUSWERFEN);
}

void schrittBereit() {
  sollKraft = WARTE_ZUG_N;
  tempoGrenze = RUHE_TEMPO;
  if (tasterGedrueckt()) starteRunde(art, weite);      // ohne Pult: letzte Einstellung
}

void schrittAuswerfen() {
  sollKraft = WURF_ZUG_N;
  tempoGrenze = WURF_TEMPO;
  if (schnurAufTrommel >= weite || millis() - zustandSeit > 30000) {
    if (art == GRUND) {
      wechsle(WARTEN);
      zustandSeit = millis() + (unsigned long)zufall(15000, 90000);
    } else {
      tempoMittel = 0; ruckeln = 0;
      naechsterBissCheck = millis() + 3000;            // 3 s zum Buegel schliessen
      wechsle(EINHOLEN);
    }
  }
}

void starteAnbiss() {
  const Fisch& f = FISCHE[fischNr];
  unsigned long jetzt = millis();
  zupferUebrig = 0; runNachZupfern = false; runEnde = 0;
  if (f.biss == ZUPF || f.biss == ZUPF_RUN) {
    zupferUebrig = random(2, 6);
    runNachZupfern = (f.biss == ZUPF_RUN);
    naechsterZupfer = jetzt;
  } else if (f.biss == RUN) {
    runEnde = jetzt + 1500;
    anhiebFensterEnde = jetzt + 2500;
  } else {                                             // EINSCHLAG
    zupferEnde = jetzt + 300;
    anhiebFensterEnde = jetzt + 1200;
  }
  bissSignal = 1;
  wechsle(ANBISS);
}

void schrittWarten() {
  sollKraft = WARTE_ZUG_N;
  tempoGrenze = RUHE_TEMPO;
  if ((long)(millis() - zustandSeit) > 0) {
    setzeFisch(waehleGrundfisch());
    starteAnbiss();
  }
}

void schrittEinholen(float dt) {
  float t = millis() / 1000.0;
  sollKraft = KOEDER_ZUG_N + WOBBLER_N * sin(2 * PI * WOBBLER_HZ * t);
  tempoGrenze = 0.1;                                   // der Koeder zieht keine Schnur ab

  float v = -schnurTempo;                              // positiv = einholen
  tempoMittel += (v - tempoMittel) * min(1.0f, dt / 1.0f);
  ruckeln += (fabs(v - tempoMittel) - ruckeln) * min(1.0f, dt / 0.5f);

  if (schnurAufTrommel < 2.0) { beende(E_KOEDER_ZURUECK); return; }

  if (millis() < naechsterBissCheck) return;
  naechsterBissCheck = millis() + 500;
  if (ruckeln > 0.3) return;                           // ruckeliges Kurbeln: kein Biss

  int summe = 0;
  for (int i = 0; i < ANZAHL_FISCHE; i++) {
    const Fisch& f = FISCHE[i];
    if (f.art == RAUB && tempoMittel >= f.vMin && tempoMittel <= f.vMax) summe += f.anteil;
  }
  if (summe == 0) return;
  if (zufall() > 0.06 * summe / 100.0 * 2.5) return;   // im passenden Tempo im Schnitt ca. alle 10-20 s
  int z = random(summe);
  for (int i = 0; i < ANZAHL_FISCHE; i++) {
    const Fisch& f = FISCHE[i];
    if (f.art != RAUB || tempoMittel < f.vMin || tempoMittel > f.vMax) continue;
    if (z < f.anteil) { setzeFisch(i); starteAnbiss(); return; }
    z -= f.anteil;
  }
}

void schrittAnbiss() {
  unsigned long jetzt = millis();
  const Fisch& f = FISCHE[fischNr];
  tempoGrenze = RUHE_TEMPO;
  float kraft = WARTE_ZUG_N;

  if (zupferUebrig > 0 && jetzt >= naechsterZupfer) {
    zupferEnde = jetzt + 100;
    naechsterZupfer = jetzt + (unsigned long)zufall(300, 1000);
    zupferUebrig--;
    anhiebFensterEnde = jetzt + 1500;
    if (zupferUebrig == 0 && runNachZupfern) { runEnde = jetzt + 1200; anhiebFensterEnde = jetzt + 2200; }
  }
  if (jetzt < zupferEnde) kraft = maxKraft * (f.biss == EINSCHLAG ? 0.6 : 0.4);
  if (jetzt < runEnde) { kraft = maxKraft * 0.6; tempoGrenze = f.flucht * 0.7; }
  sollKraft = kraft;

  bool anhieb = schnurTempo < -ANHIEB_TEMPO && jetzt >= zupferEnde + 150;
  if (anhieb && jetzt <= anhiebFensterEnde) {
    Serial.printf("Haken sitzt: %s, %.2f kg\n", f.name, gewicht);
    bissSignal = 0;
    wechsle(DRILL);
    return;
  }
  if (zupferUebrig == 0 && jetzt > anhiebFensterEnde && jetzt > runEnde) {
    bissSignal = 0;
    Serial.println("Zu spaet - Fisch weg.");
    if (art == GRUND) {
      wechsle(WARTEN);
      zustandSeit = millis() + (unsigned long)zufall(10000, 40000);
    } else {
      naechsterBissCheck = millis() + 2000;
      wechsle(EINHOLEN);
    }
    fischNr = -1; gewicht = 0;
  }
}

void schrittDrill(float dt) {
  const Fisch& f = FISCHE[fischNr];
  unsigned long jetzt = millis();
  float t = jetzt / 1000.0;

  rauschen += (zufall(-1, 1) - rauschen) * 0.02;
  if (!flucht && zufall() < 0.15 * ausdauer * dt * (f.flucht / 2.0)) {
    flucht = true;
    fluchtEnde = jetzt + (unsigned long)zufall(2000, 6000);
  }
  if (flucht && jetzt > fluchtEnde) flucht = false;

  float kraft = flucht ? maxKraft * (0.8 + 0.2 * ausdauer)
                       : maxKraft * (0.25 + 0.35 * ausdauer) * (1.0 + 0.25 * rauschen);
  kraft += maxKraft * f.kopfAmp * sin(2 * PI * f.kopfHz * t);
  sollKraft = max(kraft, WARTE_ZUG_N);
  tempoGrenze = flucht ? f.flucht : RUHE_TEMPO;
  tempoMittel += (-schnurTempo - tempoMittel) * min(1.0f, dt / 1.0f);

  float zugAnteil = constrain(sollKraft / maxKraft, 0.0f, 1.5f);
  ausdauer -= dt * zugAnteil * 1.5 / ausdauerSek;
  if (!flucht && schnurTempo > 0.2) ausdauer += dt * 0.01;
  ausdauer = constrain(ausdauer, 0.0f, 1.0f);

  if (schnurAufTrommel < 1.0) { beende(E_GELANDET); return; }

  if (schnurTempo < -REISS_TEMPO) {
    if (!reissSeit) reissSeit = jetzt;
    if (jetzt - reissSeit > 150) { beende(E_SCHNURBRUCH); return; }
  } else reissSeit = 0;

  if (flucht && schnurTempo < 0.2) {
    if (!stillstandSeit) stillstandSeit = jetzt;
    if (jetzt - stillstandSeit > 1500) { beende(E_BREMSE_ZU_FEST); return; }
  } else stillstandSeit = 0;

  if (!flucht && schnurTempo > SCHLAFF_TEMPO) {
    if (!schlaffSeit) schlaffSeit = jetzt;
    if (jetzt - schlaffSeit > 3000) { beende(E_AUSGESCHLITZT); return; }
  } else schlaffSeit = 0;
}

void schrittEnde() {
  sollKraft = WARTE_ZUG_N;
  tempoGrenze = RUHE_TEMPO;
  if (millis() - zustandSeit > 4000) wechsle(BEREIT);
}

// ---------------- Kalibriermodus ----------------
void warteTakt(unsigned long ms) {
  unsigned long ende = millis() + ms, letzter = micros();
  while (millis() < ende) {
    unsigned long jetzt = micros();
    if (jetzt - letzter >= 1000) { regelTakt((jetzt - letzter) / 1e6); letzter = jetzt; }
  }
}

void kalibrieren() {
  Serial.println("\n=== KALIBRIERMODUS ===");
  Serial.println("Schritt 1: Schnur von der Trommel loesen. Start mit Tastendruck.");
  while (digitalRead(PIN_TASTER) == LOW) warteTakt(10);
  while (digitalRead(PIN_TASTER) == HIGH) warteTakt(10);

  float summeV = 0, summeTempo = 0;
  int n = 0;
  unsigned long start = millis();
  while (millis() - start < 3000) {
    unsigned long t0 = micros();
    regelTakt(0.001);
    if (zustand == FEHLER) { Serial.printf("Abbruch: %s\n", fehlerText); while (true) delay(1000); }
    ledcWrite(PIN_LPWM, 0);
    ledcWrite(PIN_RPWM, (int)(0.5 * PWM_MAX));
    if (millis() - start > 2000) { summeV += 0.5 * busSpannung; summeTempo += schnurTempo; n++; }
    while (micros() - t0 < 1000) {}
  }
  motorAus();
  float tempo = summeTempo / max(n, 1);
  if (tempo <= 0) Serial.println("Trommel dreht falsch herum: die zwei Motorkabel am BTS7960 tauschen.");
  else Serial.printf("Leerlauf: %.2f m/s bei %.1f V  ->  V_PRO_MPS = %.2f\n", tempo, summeV / n, (summeV / n) / tempo);

  Serial.println("\nSchritt 2: Schnur an die Kofferwaage, festhalten. Start mit Tastendruck.");
  warteTakt(500);
  while (digitalRead(PIN_TASTER) == HIGH) warteTakt(10);
  Serial.println("Ziehe 5 s mit 10 N - jetzt Waage ablesen!");
  sollKraft = 10.0;
  tempoGrenze = 0.3;
  warteTakt(5000);
  sollKraft = 0;
  motorAus();
  Serial.printf("Neues V_PRO_N = %.3f x 10 / (abgelesene Kraft in N). 1 kg entspricht ca. 10 N.\n", V_PRO_N);
  Serial.println("Werte oben im Sketch eintragen und neu hochladen.");
  while (true) { motorAus(); delay(1000); }
}

// ---------------- Setup und Loop ----------------
void setup() {
  Serial.begin(115200);
  pinMode(PIN_EN, OUTPUT);
  pinMode(PIN_BREMS, OUTPUT);
  pinMode(PIN_TASTER, INPUT_PULLUP);
  digitalWrite(PIN_BREMS, LOW);

  ledcAttach(PIN_RPWM, PWM_FREQ, PWM_BITS);
  ledcAttach(PIN_LPWM, PWM_FREQ, PWM_BITS);
  motorAus();
  analogSetAttenuation(ADC_11db);

  Wire.begin(PIN_SDA, PIN_SCL);
  Wire.setClock(400000);
  if (leseWinkel() < 0) Serial.println("WARNUNG: AS5600 nicht gefunden - Verkabelung pruefen.");

  digitalWrite(PIN_EN, HIGH);
  randomSeed(esp_random());

  if (digitalRead(PIN_TASTER) == LOW) kalibrieren();

  WiFi.mode(WIFI_STA);
  if (esp_now_init() == ESP_OK) {
    esp_now_peer_info_t peer = {};
    memcpy(peer.peer_addr, BROADCAST, 6);
    peer.channel = 0;
    peer.encrypt = false;
    esp_now_add_peer(&peer);
    esp_now_register_recv_cb(beiEmpfang);
  } else {
    Serial.println("WARNUNG: ESP-NOW startet nicht - Pult geht nicht, Taster schon.");
  }

  wechsle(BEREIT);
  Serial.println("Fisch-Box bereit. Auswerfen ueber das Pult oder den Taster.");
}

void loop() {
  static unsigned long letzterRegelTakt = micros();
  static unsigned long letzterSpielTakt = 0, letzterStatus = 0, letzteAusgabe = 0;

  unsigned long jetztUs = micros();
  if (jetztUs - letzterRegelTakt < 1000) return;
  regelTakt((jetztUs - letzterRegelTakt) / 1e6);
  letzterRegelTakt = jetztUs;

  if (neuerBefehl) {
    neuerBefehl = false;
    if (befehl.typ == CMD_AUSWERFEN && (zustand == BEREIT || zustand == ENDE))
      starteRunde(befehl.art == RAUB ? RAUB : GRUND, befehl.weite);
    else if (befehl.typ == CMD_ABBRUCH && zustand != BEREIT && zustand != ENDE && zustand != FEHLER)
      beende(E_ABGEBROCHEN);
  }

  unsigned long jetzt = millis();
  if (jetzt - letzterSpielTakt >= 10) {
    float dt = (jetzt - letzterSpielTakt) / 1000.0;
    letzterSpielTakt = jetzt;
    switch (zustand) {
      case BEREIT:    schrittBereit();      break;
      case AUSWERFEN: schrittAuswerfen();   break;
      case WARTEN:    schrittWarten();      break;
      case EINHOLEN:  schrittEinholen(dt);  break;
      case ANBISS:    schrittAnbiss();      break;
      case DRILL:     schrittDrill(dt);     break;
      case ENDE:      schrittEnde();        break;
      case FEHLER:    sollKraft = 0;        break;
    }
  }

  if (jetzt - letzterStatus >= 50) { letzterStatus = jetzt; sendeStatus(); }

  if (jetzt - letzteAusgabe > 500) {
    letzteAusgabe = jetzt;
    if (zustand == FEHLER) Serial.printf("FEHLER: %s - ESP32 neu starten.\n", fehlerText);
    else Serial.printf("Zustand %d | %5.1f m | Soll %4.1f N | %5.2f m/s | Einholen %4.2f | Bus %4.1f V | %4.1f A\n",
                       zustand, schnurAufTrommel, (float)sollKraft, schnurTempo, tempoMittel, busSpannung, motorStrom);
  }
}
