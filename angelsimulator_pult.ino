/*
  Angelsimulator "Fisch-Box" – Sketch fuer das DISPLAY-PULT (ESP32 Nr. 2)

  Hardware: ESP32 DevKitC (30 oder 38 Pins), 2-Zoll-Display ST7789 (320 x 240)
  mit EC11-Drehgeber und Taste KO, passiver Piezo-Summer.
  Board in der Arduino IDE: "ESP32 Dev Module", Arduino-ESP32-Core 3.x.
  Bibliotheken (Bibliotheksverwalter): "Adafruit ST7735 and ST7789 Library"
  und "Adafruit GFX Library". Keine Konfigurationsdatei noetig.

  Bedienung: Drehen = waehlen, Druecken = bestaetigen, KO = zurueck / aufgeben.
  Das Pult schickt "Auswerfen" per ESP-NOW an die Box und zeigt deren Zustand an.
*/

#include <SPI.h>
#include <Adafruit_GFX.h>
#include <Adafruit_ST7789.h>
#include <WiFi.h>
#include <esp_now.h>
#include <Preferences.h>

// ---------------- Pins Pult (siehe Verkabelungsplan) ----------------
const int PIN_SCK    = 14;   // Display SCL
const int PIN_MOSI   = 13;   // Display SDA
const int PIN_RES    = 33;
const int PIN_DC     = 32;
const int PIN_CS     = 25;
const int PIN_BLK    = 4;
const int PIN_A      = 18;
const int PIN_B      = 19;
const int PIN_PUSH   = 5;
const int PIN_KO     = 27;
const int PIN_SUMMER = 2;

const int ENC_RICHTUNG = 1;   // auf -1, falls der Drehgeber verkehrt herum waehlt
const int DISPLAY_DREHUNG = 1; // 1 oder 3: Display um 180 Grad drehen

// ---------------- Funk (muss im Box-Sketch gleich sein) ----------------
const uint16_t FUNK_ID = 0x4642;
enum BefehlTyp : uint8_t { CMD_AUSWERFEN = 1, CMD_ABBRUCH = 2 };
struct __attribute__((packed)) BefehlPaket {
  uint16_t id; uint8_t typ; uint8_t art; uint8_t weite;
};
struct __attribute__((packed)) StatusPaket {
  uint16_t id; uint8_t zustand; uint8_t art; uint8_t fisch; uint8_t ergebnis; uint8_t biss;
  float entfernung; float tempo; float zug; float maxZug; float ausdauer; float gewicht;
};
enum Zustand : uint8_t { BEREIT, AUSWERFEN, WARTEN, EINHOLEN, ANBISS, DRILL, ENDE, FEHLER };
enum Ergebnis : uint8_t { E_KEIN, E_GELANDET, E_SCHNURBRUCH, E_BREMSE_ZU_FEST, E_AUSGESCHLITZT,
                          E_FISCH_WEG, E_KOEDER_ZURUECK, E_ABGEBROCHEN };
const uint8_t BROADCAST[6] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};

// ---------------- Fische (gleiche Reihenfolge wie in der Box) ----------------
struct FischInfo { const char* name; uint8_t art; float wMin, wMax, vMin, vMax; };
const FischInfo FISCHE[] = {
  {"Karpfen", 0, 2.0, 15, 0, 0}, {"Brachse", 0, 0.5, 4, 0, 0}, {"Schleie", 0, 0.5, 3, 0, 0},
  {"Graskarpfen", 0, 3.0, 20, 0, 0}, {"Schwarzer Amur", 0, 5.0, 30, 0, 0},
  {"Hecht", 1, 2.0, 15, 0.5, 1.0}, {"Zander", 1, 1.0, 8, 0.3, 0.6}, {"Barsch", 1, 0.2, 1.5, 0.4, 0.9},
  {"Rapfen", 1, 1.0, 6, 1.0, 1.5}, {"Wels", 1, 5.0, 60, 0.2, 0.5},
};
const int ANZAHL_FISCHE = sizeof(FISCHE) / sizeof(FISCHE[0]);

// ---------------- Farben ----------------
const uint16_t C_BG    = 0x0000;   // schwarz
const uint16_t C_TEXT  = 0xFFFF;
const uint16_t C_GRAU  = 0x9CF3;
const uint16_t C_KOPF  = 0x0A6F;   // dunkles Wasserblau
const uint16_t C_WAHL  = 0x1C9F;   // hellblau
const uint16_t C_GRUEN = 0x2EA6;
const uint16_t C_ROT   = 0xE8A4;
const uint16_t C_GELB  = 0xFE60;
const uint16_t C_BALKEN = 0x2945;

// ---------------- Objekte und Zustand ----------------
SPIClass hspi(HSPI);
Adafruit_ST7789 tft(&hspi, PIN_CS, PIN_DC, PIN_RES);
Preferences speicher;

enum Ui { UI_ART, UI_WEITE, UI_FANGBUCH, UI_SPIEL, UI_ERGEBNIS };
Ui ui = UI_ART;
bool neuZeichnen = true;
int wahlArt = 0;         // 0 Grund, 1 Raub, 2 Fangbuch
int weite = 25;

StatusPaket st;                      // letzter Status der Box
volatile bool statusNeu = false;
StatusPaket stEingang;
unsigned long letzterStatus = 0;
volatile int rssiEingang = -100;   // Signalstaerke des letzten Pakets in dBm
uint16_t kopfFarbe = 0x0A6F;
int gezeigtesIcon = -1;
uint8_t letzterZustand = 255;
bool rundeLaeuft = false;            // Box hat nach dem Auswerfen schon reagiert
StatusPaket ergebnisStatus;
int ergebnisPlatz = -1;

struct Fang { uint8_t fisch; float gewicht; };
Fang fangbuch[10];
int fangAnzahl = 0;

// Eigene Deklarationen mit Standardwerten (die Arduino IDE erzeugt sonst fehlerhafte)
void verbindungsIcon(bool erzwingen = false);
void kopf(const char* titel, uint16_t farbe = 0x0A6F);

// ---------------- Drehgeber und Tasten ----------------
volatile int encRoh = 0;
volatile uint8_t encZustand = 0;
const int8_t QEM[16] = {0, -1, 1, 0, 1, 0, 0, -1, -1, 0, 0, 1, 0, 1, -1, 0};

void IRAM_ATTR encISR() {
  encZustand = ((encZustand << 2) | (digitalRead(PIN_A) << 1) | digitalRead(PIN_B)) & 0x0F;
  encRoh += QEM[encZustand];
}

int drehSchritte() {               // ganze Rasten seit dem letzten Aufruf
  static int gemerkt = 0;
  int jetzt = encRoh;
  int raster = (jetzt - gemerkt) / 4;
  gemerkt += raster * 4;
  return raster * ENC_RICHTUNG;
}

struct Taste {
  int pin; bool vorher = HIGH; unsigned long seit = 0;
  bool gedrueckt() {
    bool jetzt = digitalRead(pin);
    bool ereignis = (vorher == HIGH && jetzt == LOW && millis() - seit > 150);
    if (jetzt != vorher) seit = millis();
    vorher = jetzt;
    return ereignis;
  }
};
Taste tPush{PIN_PUSH}, tKo{PIN_KO};

void piep(int hz, int ms) { tone(PIN_SUMMER, hz, ms); }

// ---------------- Funk ----------------
void beiEmpfang(const esp_now_recv_info_t* info, const uint8_t* daten, int len) {
  if (len != sizeof(StatusPaket)) return;
  StatusPaket p;
  memcpy(&p, daten, sizeof(p));
  if (p.id != FUNK_ID) return;
  stEingang = p;
  if (info && info->rx_ctrl) rssiEingang = info->rx_ctrl->rssi;
  statusNeu = true;
}

void sende(uint8_t typ) {
  BefehlPaket b{FUNK_ID, typ, (uint8_t)wahlArt, (uint8_t)weite};
  for (int i = 0; i < 3; i++) { esp_now_send(BROADCAST, (uint8_t*)&b, sizeof(b)); delay(5); }
}

bool verbunden() { return millis() - letzterStatus < 1000; }

// ---------------- Fangbuch ----------------
void ladeFangbuch() {
  speicher.begin("fangbuch", true);
  fangAnzahl = speicher.getInt("n", 0);
  if (fangAnzahl > 0) speicher.getBytes("liste", fangbuch, sizeof(Fang) * fangAnzahl);
  speicher.end();
}

void speichereFangbuch() {
  speicher.begin("fangbuch", false);
  speicher.putInt("n", fangAnzahl);
  speicher.putBytes("liste", fangbuch, sizeof(Fang) * fangAnzahl);
  speicher.end();
}

int trageEin(uint8_t fisch, float gewicht) {   // Platz 0..9 oder -1
  int platz = fangAnzahl;
  while (platz > 0 && fangbuch[platz - 1].gewicht < gewicht) platz--;
  if (platz >= 10) return -1;
  int ende = min(fangAnzahl, 9);
  for (int i = ende; i > platz; i--) fangbuch[i] = fangbuch[i - 1];
  fangbuch[platz] = {fisch, gewicht};
  fangAnzahl = min(fangAnzahl + 1, 10);
  speichereFangbuch();
  return platz;
}

// ---------------- Zeichnen ----------------
void schreib(int x, int y, const char* s, uint8_t groesse, uint16_t farbe, uint16_t hinten) {
  tft.setCursor(x, y);
  tft.setTextSize(groesse);
  tft.setTextColor(farbe, hinten);
  for (const uint8_t* p = (const uint8_t*)s; *p; p++) {   // UTF-8-Umlaute fuer die Display-Schrift
    if (*p == 0xC3 && p[1]) {
      p++;
      uint8_t c = '?';
      switch (*p) {
        case 0xA4: c = 0x84; break; case 0xB6: c = 0x94; break; case 0xBC: c = 0x81; break;
        case 0x84: c = 0x8E; break; case 0x96: c = 0x99; break; case 0x9C: c = 0x9A; break;
        case 0x9F: c = 0xE1; break;
      }
      tft.write(c);
    } else tft.write(*p);
  }
}

void zahl(char* puffer, size_t n, const char* format, float wert) {   // Dezimalkomma
  snprintf(puffer, n, format, wert);
  for (char* p = puffer; *p; p++) if (*p == '.') *p = ',';
}

void kopf(const char* titel, uint16_t farbe) {
  kopfFarbe = farbe;
  tft.fillScreen(C_BG);
  tft.fillRect(0, 0, 320, 32, farbe);
  schreib(10, 8, titel, 2, C_TEXT, farbe);
  verbindungsIcon(true);
}

// Funk-Symbol rechts oben im Kopf: Boegen = Signalstaerke, rot durchgestrichen = keine Verbindung
int funkStufe() {
  if (!verbunden()) return 0;
  if (rssiEingang > -60) return 3;
  if (rssiEingang > -75) return 2;
  return 1;
}

void verbindungsIcon(bool erzwingen) {
  int stufe = funkStufe();
  if (!erzwingen && stufe == gezeigtesIcon) return;
  gezeigtesIcon = stufe;
  const int cx = 300, cy = 25;
  tft.fillRect(278, 1, 42, 30, kopfFarbe);
  for (int i = 1; i <= 3; i++) {
    uint16_t farbe = (stufe == 0) ? C_GRAU : (i <= stufe ? C_GRUEN : C_BALKEN);
    int r = 4 + i * 5;
    tft.drawCircleHelper(cx, cy, r, 0x3, farbe);
    tft.drawCircleHelper(cx, cy, r - 1, 0x3, farbe);
  }
  tft.fillCircle(cx, cy, 2, stufe == 0 ? C_GRAU : C_GRUEN);
  if (stufe == 0) {                        // rotes Kreuz ueber dem Symbol
    for (int d = -1; d <= 1; d++) {
      tft.drawLine(288 + d, 6, 312 + d, 28, C_ROT);
      tft.drawLine(312 + d, 6, 288 + d, 28, C_ROT);
    }
  }
}

void fuss(const char* text) {
  tft.fillRect(0, 222, 320, 18, C_BG);
  schreib(10, 228, text, 1, C_GRAU, C_BG);
}

void balken(int x, int y, int w, int h, float anteil, uint16_t farbe) {
  anteil = constrain(anteil, 0.0f, 1.0f);
  int voll = (int)(anteil * (w - 2));
  tft.drawRect(x, y, w, h, C_GRAU);
  tft.fillRect(x + 1, y + 1, voll, h - 2, farbe);
  tft.fillRect(x + 1 + voll, y + 1, w - 2 - voll, h - 2, C_BALKEN);
}

// ---------------- Bildschirme ----------------
void zeigeArt() {
  static int gezeigt = -1;
  if (neuZeichnen) { kopf("Angelart"); fuss("Drehen: w\xC3\xA4hlen   Dr\xC3\xBC" "cken: weiter"); neuZeichnen = false; gezeigt = -1; }
  if (gezeigt == wahlArt) return;
  gezeigt = wahlArt;
  const char* namen[3] = {"Grundfischen", "Raubfischen", "Fangbuch"};
  for (int i = 0; i < 3; i++) {
    uint16_t bg = (i == wahlArt) ? C_WAHL : C_BG;
    tft.fillRoundRect(10, 42 + i * 36, 300, 30, 6, bg);
    if (i != wahlArt) tft.drawRoundRect(10, 42 + i * 36, 300, 30, 6, C_BALKEN);
    schreib(22, 50 + i * 36, namen[i], 2, C_TEXT, bg);
  }
  tft.fillRect(0, 152, 320, 68, C_BG);
  if (wahlArt == 2) {
    schreib(10, 160, "Deine zehn schwersten F\xC3\xA4nge", 1, C_GRAU, C_BG);
  } else {
    schreib(10, 160, "M\xC3\xB6gliche Fische:", 1, C_GRAU, C_BG);
    schreib(10, 176, wahlArt == 0 ? "Karpfen, Brachse, Schleie," : "Hecht, Zander, Barsch,", 2, C_TEXT, C_BG);
    schreib(10, 198, wahlArt == 0 ? "Amur, Schwarzer Amur" : "Rapfen, Wels", 2, C_TEXT, C_BG);
  }
}

int gezeigteWeite = -1;

void zeigeWeite() {
  if (neuZeichnen) {
    kopf("Auswurfweite");
    schreib(6, 182, "B\xC3\xBCgel \xC3\xB6" "ffnen, dann dr\xC3\xBC" "cken", 2, C_TEXT, C_BG);
    fuss("Dr\xC3\xBC" "cken: auswerfen   KO: zur\xC3\xBC" "ck");
    schreib(30, 156, "10 m", 1, C_GRAU, C_BG);
    schreib(266, 156, "50 m", 1, C_GRAU, C_BG);
    neuZeichnen = false;
    gezeigteWeite = -1;
  }
  if (!verbunden()) fuss("Keine Verbindung zur Box - ist sie eingeschaltet?");
  if (gezeigteWeite == weite) return;
  gezeigteWeite = weite;
  char t[12];
  snprintf(t, sizeof(t), "%2d m", weite);
  schreib(88, 56, t, 6, C_TEXT, C_BG);
  tft.fillRect(20, 128, 284, 24, C_BG);
  int x = 30 + (weite - 10) * 260 / 40;
  tft.fillRoundRect(30, 138, 260, 5, 2, C_BALKEN);
  tft.fillRoundRect(30, 138, x - 30, 5, 2, C_WAHL);
  tft.fillCircle(x, 140, 9, C_WAHL);
}

void zeigeFangbuch() {
  if (!neuZeichnen) return;
  kopf("Fangbuch");
  if (fangAnzahl == 0) schreib(10, 60, "Noch keine F\xC3\xA4nge", 2, C_GRAU, C_BG);
  for (int i = 0; i < fangAnzahl; i++) {
    char zeile[40], kg[12];
    zahl(kg, sizeof(kg), "%5.2f kg", fangbuch[i].gewicht);
    snprintf(zeile, sizeof(zeile), "%2d. %-15s", i + 1, FISCHE[fangbuch[i].fisch].name);
    schreib(10, 40 + i * 18, zeile, 2, C_TEXT, C_BG);
    schreib(214, 40 + i * 18, kg, 2, C_GELB, C_BG);
  }
  fuss("Dr\xC3\xBC" "cken: zur\xC3\xBC" "ck   KO 3 s halten: Fangbuch l\xC3\xB6schen");
  neuZeichnen = false;
}

void zeigeEntfernung(const char* label) {
  char t[16];
  zahl(t, sizeof(t), "%5.1f m", st.entfernung);
  schreib(10, 42, t, 5, C_TEXT, C_BG);
  schreib(12, 88, label, 1, C_GRAU, C_BG);
}

void zeigeSpiel() {
  bool wechsel = (st.zustand != letzterZustand) || neuZeichnen;
  letzterZustand = st.zustand;
  neuZeichnen = false;

  switch (st.zustand) {
    case AUSWERFEN:
      if (wechsel) { kopf("Auswerfen"); schreib(10, 130, "B\xC3\xBCgel offen lassen ...", 2, C_TEXT, C_BG); fuss("KO: abbrechen"); }
      zeigeEntfernung("Schnur drau\xC3\x9F" "en");
      break;

    case WARTEN:
      if (wechsel) { kopf("Grundfischen"); schreib(10, 130, "Warte auf einen Biss ...", 2, C_TEXT, C_BG);
                     schreib(10, 160, "Schnur leicht gespannt halten", 1, C_GRAU, C_BG); fuss("KO: abbrechen"); }
      zeigeEntfernung("Entfernung zum K\xC3\xB6" "der");
      break;

    case EINHOLEN: {
      if (wechsel) { kopf("Raubfischen - Einholen"); fuss("Gleichm\xC3\xA4\xC3\x9Fig kurbeln   KO: abbrechen");
                     for (int i = 5; i < ANZAHL_FISCHE; i++) schreib(10, 128 + (i - 5) * 18, FISCHE[i].name, 1, C_GRAU, C_BG); }
      zeigeEntfernung("Entfernung zum K\xC3\xB6" "der");
      char t[24];
      zahl(t, sizeof(t), "Tempo %4.2f m/s ", max(st.tempo, 0.0f));
      schreib(10, 102, t, 2, C_TEXT, C_BG);
      const int x0 = 70, w = 240;
      int xm = x0 + (int)(constrain(st.tempo, 0.0f, 1.5f) / 1.5f * w);
      for (int i = 5; i < ANZAHL_FISCHE; i++) {
        int y = 126 + (i - 5) * 18;
        tft.fillRect(x0, y, w + 4, 12, C_BALKEN);
        int a = x0 + (int)(FISCHE[i].vMin / 1.5 * w), b = x0 + (int)(FISCHE[i].vMax / 1.5 * w);
        bool drin = st.tempo >= FISCHE[i].vMin && st.tempo <= FISCHE[i].vMax;
        tft.fillRect(a, y, b - a, 12, drin ? C_GRUEN : 0x3B2C);
        tft.fillRect(xm - 1, y - 2, 3, 16, C_GELB);
      }
      break;
    }

    case ANBISS:
      if (wechsel) {
        tft.fillScreen(C_ROT);
        gezeigtesIcon = -1;
        schreib(80, 60, "BISS!", 6, C_TEXT, C_ROT);
        schreib(42, 140, "Anhieb setzen!", 3, C_TEXT, C_ROT);
        piep(2600, 120);
      }
      break;

    case DRILL: {
      if (wechsel) { kopf("Drill"); schreib(10, 112, "Schnurzug", 1, C_GRAU, C_BG); schreib(10, 160, "Ausdauer des Fisches", 1, C_GRAU, C_BG);
                     fuss("Pumpen und einholen, Zug nicht zu hoch   KO: aufgeben"); }
      zeigeEntfernung("Entfernung zum Fisch");
      float zugAnteil = st.maxZug > 0 ? st.zug / st.maxZug : 0;
      balken(10, 124, 300, 22, zugAnteil, zugAnteil > 0.85 ? C_ROT : C_WAHL);
      balken(10, 172, 300, 22, st.ausdauer, C_GRUEN);
      if (st.fisch < ANZAHL_FISCHE) {
        const FischInfo& f = FISCHE[st.fisch];
        float rel = (st.gewicht - f.wMin) / (f.wMax - f.wMin);
        schreib(10, 202, rel > 0.6 ? "Der f\xC3\xBChlt sich schwer an!   " : rel > 0.25 ? "Ein ordentlicher Fisch.       " : "Eher ein kleiner Fisch.       ",
                1, C_GELB, C_BG);
      }
      break;
    }

    case FEHLER:
      if (wechsel) { kopf("Fehler", C_ROT); schreib(10, 60, "Die Box hat abgeschaltet.", 2, C_TEXT, C_BG);
                     schreib(10, 90, "Seriellen Monitor der Box ansehen", 1, C_GRAU, C_BG); schreib(10, 106, "und die Box neu starten.", 1, C_GRAU, C_BG);
                     fuss("KO: Men\xC3\xBC"); }
      break;

    default:   // BEREIT oder ENDE vor dem Start der Runde
      if (wechsel) { kopf("Verbinde ..."); schreib(10, 60, "Warte auf die Box ...", 2, C_TEXT, C_BG); fuss("KO: zur\xC3\xBC" "ck"); }
      break;
  }
  if (!verbunden()) fuss("Keine Verbindung zur Box!");
}

void zeigeErgebnis() {
  if (!neuZeichnen) return;
  neuZeichnen = false;
  const StatusPaket& e = ergebnisStatus;
  if (e.ergebnis == E_GELANDET && e.fisch < ANZAHL_FISCHE) {
    kopf("Gefangen!", C_GRUEN);
    schreib(10, 52, FISCHE[e.fisch].name, 3, C_TEXT, C_BG);
    char kg[16];
    zahl(kg, sizeof(kg), "%.2f kg", e.gewicht);
    schreib(10, 96, kg, 5, C_GELB, C_BG);
    if (ergebnisPlatz >= 0) {
      char t[32];
      snprintf(t, sizeof(t), ergebnisPlatz == 0 ? "Neuer Rekord!" : "Platz %d im Fangbuch", ergebnisPlatz + 1);
      schreib(10, 160, t, 2, C_TEXT, C_BG);
    }
  } else {
    const char* titel = "Ende";
    const char* z1 = ""; const char* z2 = "";
    switch (e.ergebnis) {
      case E_SCHNURBRUCH:    titel = "Schnur gerissen"; z1 = "Zu heftig gezogen."; z2 = "Gleichm\xC3\xA4\xC3\x9Figer pumpen."; break;
      case E_BREMSE_ZU_FEST: titel = "Schnur gerissen"; z1 = "Die Rollenbremse war"; z2 = "bei der Flucht zu fest."; break;
      case E_AUSGESCHLITZT:  titel = "Ausgeschlitzt";   z1 = "Die Schnur war zu lange"; z2 = "locker."; break;
      case E_KOEDER_ZURUECK: titel = "K\xC3\xB6" "der ist zur\xC3\xBC" "ck"; z1 = "Kein Biss. Tempo am"; z2 = "gr\xC3\xBCnen Bereich ausrichten."; break;
      case E_ABGEBROCHEN:    titel = "Abgebrochen"; break;
      default: break;
    }
    kopf(titel, C_KOPF);
    schreib(10, 60, z1, 2, C_TEXT, C_BG);
    schreib(10, 84, z2, 2, C_TEXT, C_BG);
  }
  fuss("Dr\xC3\xBC" "cken: neu auswerfen   KO: Men\xC3\xBC");
}

// ---------------- Setup und Loop ----------------
void setup() {
  Serial.begin(115200);
  pinMode(PIN_A, INPUT_PULLUP);
  pinMode(PIN_B, INPUT_PULLUP);
  pinMode(PIN_PUSH, INPUT_PULLUP);
  pinMode(PIN_KO, INPUT_PULLUP);
  pinMode(PIN_BLK, OUTPUT);
  digitalWrite(PIN_BLK, HIGH);
  attachInterrupt(digitalPinToInterrupt(PIN_A), encISR, CHANGE);
  attachInterrupt(digitalPinToInterrupt(PIN_B), encISR, CHANGE);

  hspi.begin(PIN_SCK, -1, PIN_MOSI, PIN_CS);
  tft.init(240, 320);
  tft.setSPISpeed(40000000);
  tft.setRotation(DISPLAY_DREHUNG);
  tft.cp437(true);
  tft.fillScreen(C_BG);

  ladeFangbuch();

  WiFi.mode(WIFI_STA);
  if (esp_now_init() == ESP_OK) {
    esp_now_peer_info_t peer = {};
    memcpy(peer.peer_addr, BROADCAST, 6);
    peer.channel = 0;
    peer.encrypt = false;
    esp_now_add_peer(&peer);
    esp_now_register_recv_cb(beiEmpfang);
  }
  piep(1800, 60);
}

void loop() {
  static unsigned long letzteAnzeige = 0, koSeit = 0, letzterBissPiep = 0;

  if (statusNeu) {
    statusNeu = false;
    st = stEingang;
    letzterStatus = millis();
  }

  static bool warVerbunden = false;
  if (verbunden() != warVerbunden) { warVerbunden = !warVerbunden; neuZeichnen = true; }

  // Runde wurde woanders gestartet (z. B. am grossen Display): automatisch mitlaufen
  static uint8_t vorherBox = BEREIT;
  bool laeuft = st.zustand >= AUSWERFEN && st.zustand <= DRILL;
  bool lief = vorherBox >= AUSWERFEN && vorherBox <= DRILL;
  if (laeuft && !lief && ui != UI_SPIEL) {
    wahlArt = st.art;
    rundeLaeuft = true;
    letzterZustand = 255;
    ui = UI_SPIEL; neuZeichnen = true;
  }
  vorherBox = st.zustand;

  int dreh = drehSchritte();
  bool push = tPush.gedrueckt();
  bool ko = tKo.gedrueckt();

  switch (ui) {
    case UI_ART:
      if (dreh) { wahlArt = constrain(wahlArt + dreh, 0, 2); piep(3000, 5); }
      if (push) { ui = (wahlArt == 2) ? UI_FANGBUCH : UI_WEITE; neuZeichnen = true; }
      break;

    case UI_WEITE:
      if (dreh) { weite = constrain(weite + dreh * 5, 10, 50); piep(3000, 5); }
      if (ko) { ui = UI_ART; neuZeichnen = true; }
      if (push && verbunden()) {
        sende(CMD_AUSWERFEN);
        rundeLaeuft = false;
        letzterZustand = 255;
        ui = UI_SPIEL; neuZeichnen = true;
      }
      break;

    case UI_FANGBUCH:
      if (push || ko) { ui = UI_ART; neuZeichnen = true; }
      if (digitalRead(PIN_KO) == LOW) {
        if (!koSeit) koSeit = millis();
        if (millis() - koSeit > 3000) { fangAnzahl = 0; speichereFangbuch(); piep(800, 300); koSeit = 0; ui = UI_ART; neuZeichnen = true; }
      } else koSeit = 0;
      break;

    case UI_SPIEL:
      if (st.zustand != BEREIT && st.zustand != ENDE) rundeLaeuft = true;
      if (ko) {
        if (st.zustand == FEHLER || !rundeLaeuft) { ui = UI_ART; neuZeichnen = true; }
        else sende(CMD_ABBRUCH);
      }
      if (rundeLaeuft && st.zustand == ENDE) {
        ergebnisStatus = st;
        ergebnisPlatz = (st.ergebnis == E_GELANDET && st.fisch < ANZAHL_FISCHE) ? trageEin(st.fisch, st.gewicht) : -1;
        if (st.ergebnis == E_GELANDET) { piep(1500, 100); delay(120); piep(2000, 100); delay(120); piep(2600, 200); }
        else piep(500, 300);
        ui = UI_ERGEBNIS; neuZeichnen = true;
      }
      // Bissanzeiger: Piepen, solange die Box einen Biss meldet
      if (st.biss && millis() - letzterBissPiep > 400) { letzterBissPiep = millis(); piep(2600, 120); }
      break;

    case UI_ERGEBNIS:
      if (push) { ui = UI_WEITE; wahlArt = ergebnisStatus.art; neuZeichnen = true; }
      if (ko)   { ui = UI_ART; neuZeichnen = true; }
      break;
  }

  if (neuZeichnen || millis() - letzteAnzeige > 100) {
    letzteAnzeige = millis();
    switch (ui) {
      case UI_ART:      zeigeArt();      break;
      case UI_WEITE:    zeigeWeite();    break;
      case UI_FANGBUCH: zeigeFangbuch(); break;
      case UI_SPIEL:    zeigeSpiel();    break;
      case UI_ERGEBNIS: zeigeErgebnis(); break;
    }
    if (!(ui == UI_SPIEL && st.zustand == ANBISS)) verbindungsIcon();
  }
}
