/*
  Angelsimulator "Fisch-Box" – Sketch fuer das GROSSE DISPLAY (Guition JC8048W550)

  Zusaetzliches Bedienteil neben dem Pult: zeigt den Spielstand gross an und
  steuert die Box per Touch (Angelart, Weite, Auswerfen, Aufgeben, Fangbuch).
  Funk per ESP-NOW, genau wie das Pult. Startet das Pult eine Runde, laeuft
  dieses Display automatisch mit, und umgekehrt.

  Board in der Arduino IDE: "ESP32S3 Dev Module", Arduino-ESP32-Core 3.x
    Flash Size: 16MB, PSRAM: "OPI PSRAM", Partition Scheme: 16M Flash (3MB APP/9.9MB FATFS)
  Bibliotheken (Bibliotheksverwalter):
    "GFX Library for Arduino" (moononournation, ab 1.4.7)
    "TAMC_GT911"

  Hast du fuer dein Kassenbuch-Display schon einen funktionierenden Sketch,
  vergleiche die Display-Pins und Timings unten damit und uebernimm sie im Zweifel.
*/

#include <Arduino_GFX_Library.h>
#include <TAMC_GT911.h>
#include <WiFi.h>
#include <esp_now.h>
#include <Preferences.h>

// ---------------- Display JC8048W550 (800 x 480, ST7262, RGB) ----------------
#define PIN_BACKLIGHT 2
// Bildeinstellungen - immer nur EINE Sache aendern und testen:
// PIXELTAKT: 16000000 laeuft sicher. Gegen Flackern 18000000 oder 20000000 probieren
//            (mehr Takt = hoehere Bildwiederholrate). Bleibt das Bild weiss: zurueck auf 16000000.
// BOUNCE_ZEILEN: 0 = aus (laeuft sicher). 10 kann Flackern beim Zeichnen verringern.
//            Bleibt das Bild damit weiss: zurueck auf 0.
#define PIXELTAKT 16000000
#define BOUNCE_ZEILEN 0
Arduino_ESP32RGBPanel *rgbpanel = new Arduino_ESP32RGBPanel(
  40 /* DE */, 41 /* VSYNC */, 39 /* HSYNC */, 42 /* PCLK */,
  45 /* R0 */, 48 /* R1 */, 47 /* R2 */, 21 /* R3 */, 14 /* R4 */,
  5 /* G0 */, 6 /* G1 */, 7 /* G2 */, 15 /* G3 */, 16 /* G4 */, 4 /* G5 */,
  8 /* B0 */, 3 /* B1 */, 46 /* B2 */, 9 /* B3 */, 1 /* B4 */,
  0 /* hsync_polarity */, 8 /* hsync_front_porch */, 4 /* hsync_pulse_width */, 8 /* hsync_back_porch */,
  0 /* vsync_polarity */, 8 /* vsync_front_porch */, 4 /* vsync_pulse_width */, 8 /* vsync_back_porch */,
  1 /* pclk_active_neg */, PIXELTAKT /* prefer_speed */,
  false /* useBigEndian */, 0 /* de_idle_high */, 0 /* pclk_idle_high */,
  800 * BOUNCE_ZEILEN /* bounce_buffer_size_px */);
Arduino_RGB_Display *gfx = new Arduino_RGB_Display(800, 480, rgbpanel, 0 /* rotation */, true /* auto_flush */);

// Touch GT911: SDA 19, SCL 20, INT 18 (meist nicht verbunden), RST 38
TAMC_GT911 touch(19, 20, 18, 38, 800, 480);
const uint8_t TOUCH_DREHUNG = ROTATION_NORMAL;
// Treffen die Tipps die falschen Knoepfe, hier spiegeln (Koordinaten stehen im Seriellen Monitor):
const bool TOUCH_X_SPIEGELN = true;   // links/rechts vertauscht
const bool TOUCH_Y_SPIEGELN = true;    // oben/unten vertauscht

// ---------------- Funk (muss in Box und Pult gleich sein) ----------------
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

// ---------------- Farben (RGB565) ----------------
const uint16_t C_BG = 0x0000, C_TEXT = 0xFFFF, C_GRAU = 0x9CF3, C_KOPF = 0x0A6F, C_WAHL = 0x1C9F,
               C_GRUEN = 0x2EA6, C_ROT = 0xE8A4, C_GELB = 0xFE60, C_BALKEN = 0x2945,
               C_HIMMEL = 0x5D7F, C_WASSER = 0x0A0F, C_WASSER2 = 0x1310, C_FISCH = 0xFD20, C_SCHNUR = 0xFFFF;

// ---------------- Zustand ----------------
Preferences speicher;
enum Ui { UI_MENU, UI_FANGBUCH, UI_SPIEL, UI_ERGEBNIS };
Ui ui = UI_MENU;
bool neuZeichnen = true;
int art = 0, weite = 25;

StatusPaket st, stEingang, ergebnisStatus;
volatile bool statusNeu = false;
volatile int rssiEingang = -100;
unsigned long letzterStatus = 0;
uint8_t letzterZustand = 255;
bool rundeLaeuft = false;
int ergebnisPlatz = -1;
bool loeschenBestaetigen = false;
uint16_t kopfFarbe = C_KOPF;
int gezeigtesIcon = -1;
int fischPxGezeigt = -1;

struct Fang { uint8_t fisch; float gewicht; };
Fang fangbuch[10];
int fangAnzahl = 0;

struct Knopf { int x, y, w, h; };

// Eigene Deklarationen mit Standardwerten (die Arduino IDE erzeugt sonst fehlerhafte)
void verbindungsIcon(bool erzwingen = false);
void kopf(const char* titel, uint16_t farbe = 0x0A6F);
void knopf(const Knopf& k, const char* text, uint16_t farbe, bool voll, uint8_t groesse = 3);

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
  BefehlPaket b{FUNK_ID, typ, (uint8_t)art, (uint8_t)weite};
  for (int i = 0; i < 3; i++) { esp_now_send(BROADCAST, (uint8_t*)&b, sizeof(b)); delay(5); }
}

bool verbunden() { return millis() - letzterStatus < 1000; }

// ---------------- Fangbuch (eigenes, unabhaengig vom Pult) ----------------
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

int trageEin(uint8_t fisch, float gewicht) {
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
  gfx->setCursor(x, y);
  gfx->setTextSize(groesse);
  gfx->setTextColor(farbe, hinten);
  for (const uint8_t* p = (const uint8_t*)s; *p; p++) {    // UTF-8-Umlaute fuer die Display-Schrift
    if (*p == 0xC3 && p[1]) {
      p++;
      uint8_t c = '?';
      switch (*p) {
        case 0xA4: c = 0x84; break; case 0xB6: c = 0x94; break; case 0xBC: c = 0x81; break;
        case 0x84: c = 0x8E; break; case 0x96: c = 0x99; break; case 0x9C: c = 0x9A; break;
        case 0x9F: gfx->write('s'); c = 's'; break;   // Ã als ss
      }
      gfx->write(c);
    } else gfx->write(*p);
  }
}

void zentriert(int cx, int y, const char* s, uint8_t groesse, uint16_t farbe, uint16_t hinten) {
  int n = 0;
  for (const uint8_t* p = (const uint8_t*)s; *p; p++) { if (*p != 0xC3) n++; if (*p == 0x9F && p > (const uint8_t*)s && p[-1] == 0xC3) n++; }
  schreib(cx - n * 6 * groesse / 2, y, s, groesse, farbe, hinten);
}

void zahl(char* puffer, size_t n, const char* format, float wert) {
  snprintf(puffer, n, format, wert);
  for (char* p = puffer; *p; p++) if (*p == '.') *p = ',';
}

int funkStufe() {                       // mit Hysterese, damit das Icon nicht staendig wechselt
  static int stufe = 1;
  if (!verbunden()) return 0;
  int r = rssiEingang;
  if (stufe < 1) stufe = 1;
  if (stufe == 1 && r > -72) stufe = 2;
  else if (stufe == 2 && r > -57) stufe = 3;
  else if (stufe == 2 && r < -78) stufe = 1;
  else if (stufe == 3 && r < -63) stufe = 2;
  return stufe;
}

// Obere Kreishaelfte (Arduino_GFX kennt kein drawCircleHelper)
void bogen(int cx, int cy, int r, uint16_t farbe) {
  int vx = cx + r, vy = cy;
  for (int a = 6; a <= 180; a += 6) {
    float w = a * PI / 180.0f;
    int x = cx + (int)lroundf(r * cosf(w)), y = cy - (int)lroundf(r * sinf(w));
    gfx->drawLine(vx, vy, x, y, farbe);
    vx = x; vy = y;
  }
}

void verbindungsIcon(bool erzwingen) {
  int stufe = funkStufe();
  if (!erzwingen && stufe == gezeigtesIcon) return;
  gezeigtesIcon = stufe;
  const int cx = 765, cy = 46;
  gfx->fillRect(730, 2, 68, 54, kopfFarbe);
  for (int i = 1; i <= 3; i++) {
    uint16_t farbe = (stufe == 0) ? C_GRAU : (i <= stufe ? C_GRUEN : C_BALKEN);
    int r = 6 + i * 9;
    for (int d = 0; d < 3; d++) bogen(cx, cy, r - d, farbe);
  }
  gfx->fillCircle(cx, cy, 4, stufe == 0 ? C_GRAU : C_GRUEN);
  if (stufe == 0)
    for (int d = -2; d <= 2; d++) { gfx->drawLine(742 + d, 10, 788 + d, 50, C_ROT); gfx->drawLine(788 + d, 10, 742 + d, 50, C_ROT); }
}

void kopf(const char* titel, uint16_t farbe) {
  kopfFarbe = farbe;
  gfx->fillScreen(C_BG);
  gfx->fillRect(0, 0, 800, 58, farbe);
  schreib(20, 17, titel, 3, C_TEXT, farbe);
  verbindungsIcon(true);
}

bool drin(const Knopf& k, int px, int py) { return px >= k.x && px < k.x + k.w && py >= k.y && py < k.y + k.h; }

void knopf(const Knopf& k, const char* text, uint16_t farbe, bool voll, uint8_t groesse) {
  gfx->fillRoundRect(k.x, k.y, k.w, k.h, 12, voll ? farbe : C_BG);
  gfx->drawRoundRect(k.x, k.y, k.w, k.h, 12, farbe);
  gfx->drawRoundRect(k.x + 1, k.y + 1, k.w - 2, k.h - 2, 11, farbe);
  zentriert(k.x + k.w / 2, k.y + k.h / 2 - 4 * groesse, text, groesse, C_TEXT, voll ? farbe : C_BG);
}

void balken(int x, int y, int w, int h, float anteil, uint16_t farbe) {
  anteil = constrain(anteil, 0.0f, 1.0f);
  int voll = (int)(anteil * (w - 4));
  gfx->drawRect(x, y, w, h, C_GRAU);
  gfx->fillRect(x + 2, y + 2, voll, h - 4, farbe);
  gfx->fillRect(x + 2 + voll, y + 2, w - 4 - voll, h - 4, C_BALKEN);
}

void fuss(const char* text) {
  gfx->fillRect(0, 456, 800, 24, C_BG);
  schreib(20, 462, text, 2, C_GRAU, C_BG);
}

// ---------------- Knoepfe ----------------
const Knopf K_GRUND{20, 100, 370, 90}, K_RAUB{410, 100, 370, 90};
const Knopf K_MINUS{20, 270, 120, 90}, K_PLUS{660, 270, 120, 90};
const Knopf K_FANGBUCH{20, 376, 250, 72}, K_AUSWERFEN{290, 376, 490, 72};
const Knopf K_AUFGEBEN{520, 7, 190, 44};
const Knopf K_NOCHMAL{20, 376, 370, 72}, K_MENU{410, 376, 370, 72};
const Knopf K_ZURUECK{20, 400, 370, 64}, K_LOESCHEN{410, 400, 370, 64};

// ---------------- Bildschirme ----------------
void zeigeMenu() {
  static int gezeigteArt = -1, gezeigteWeite = -1;
  bool alles = neuZeichnen;
  if (alles) {
    kopf("Fisch-Box");
    schreib(20, 74, "Angelart", 2, C_GRAU, C_BG);
    schreib(20, 244, "Auswurfweite", 2, C_GRAU, C_BG);
    knopf(K_MINUS, "-", C_WAHL, false, 6);
    knopf(K_PLUS, "+", C_WAHL, false, 6);
    knopf(K_FANGBUCH, "Fangbuch", C_WAHL, false);
    neuZeichnen = false;
    gezeigteArt = gezeigteWeite = -1;
  }
  if (art != gezeigteArt) {
    gezeigteArt = art;
    knopf(K_GRUND, "Grundfischen", C_WAHL, art == 0);
    knopf(K_RAUB, "Raubfischen", C_WAHL, art == 1);
    gfx->fillRect(0, 198, 800, 40, C_BG);
    schreib(20, 206, art == 0 ? "Karpfen, Brachse, Schleie, Amur, Schwarzer Amur" : "Hecht, Zander, Barsch, Rapfen, Wels", 2, C_TEXT, C_BG);
  }
  if (weite != gezeigteWeite) {
    gezeigteWeite = weite;
    char t[12];
    snprintf(t, sizeof(t), "%2d m", weite);
    gfx->fillRect(150, 262, 500, 104, C_BG);
    zentriert(400, 270, t, 8, C_TEXT, C_BG);
    int x = 170 + (weite - 10) * 460 / 40;
    gfx->fillRoundRect(170, 346, 460, 8, 4, C_BALKEN);
    gfx->fillRoundRect(170, 346, x - 170, 8, 4, C_WAHL);
    gfx->fillCircle(x, 350, 10, C_WAHL);
  }
  static int gezeigtVerbunden = -1;
  if ((int)verbunden() != gezeigtVerbunden || alles) {
    gezeigtVerbunden = verbunden();
    knopf(K_AUSWERFEN, verbunden() ? "Auswerfen" : "Box nicht verbunden", verbunden() ? C_GRUEN : C_GRAU, verbunden());
  }
}

void zeigeFangbuch() {
  if (!neuZeichnen) return;
  neuZeichnen = false;
  kopf("Fangbuch");
  if (fangAnzahl == 0) schreib(20, 90, "Noch keine F\xC3\xA4nge", 3, C_GRAU, C_BG);
  for (int i = 0; i < fangAnzahl; i++) {
    char zeile[40], kg[16];
    snprintf(zeile, sizeof(zeile), "%2d. %s", i + 1, FISCHE[fangbuch[i].fisch].name);
    zahl(kg, sizeof(kg), "%6.2f kg", fangbuch[i].gewicht);
    schreib(30, 72 + i * 32, zeile, 3, C_TEXT, C_BG);
    schreib(560, 72 + i * 32, kg, 3, C_GELB, C_BG);
  }
  knopf(K_ZURUECK, "Zur\xC3\xBC" "ck", C_WAHL, false);
  knopf(K_LOESCHEN, loeschenBestaetigen ? "Wirklich l\xC3\xB6schen?" : "Fangbuch l\xC3\xB6schen", C_ROT, loeschenBestaetigen);
}

// Wasserszene: Rute links, Schnur zum Fisch, Fisch je nach Entfernung
void zeichneSzene(bool erzwingen) {
  int px = 110 + (int)(constrain(st.entfernung, 0.0f, 50.0f) / 50.0f * 640);
  bool zappelt = (st.zustand == DRILL || st.zustand == ANBISS);
  if (zappelt) px += (millis() / 90) % 2 ? 3 : -3;
  if (!erzwingen && abs(px - fischPxGezeigt) < 2 && !zappelt) return;
  fischPxGezeigt = px;
  const int y0 = 300, wasser = 360, fy = 415;
  gfx->fillRect(0, y0, 800, wasser - y0, C_HIMMEL);
  gfx->fillRect(0, wasser, 800, 456 - wasser, C_WASSER);
  for (int x = 0; x < 800; x += 40) gfx->drawLine(x, wasser + 6, x + 20, wasser + 6, C_WASSER2);
  gfx->drawLine(20, 440, 90, y0 + 6, 0x8410);               // Rute
  gfx->drawLine(21, 440, 91, y0 + 6, 0x8410);
  bool fischDa = st.zustand == ANBISS || st.zustand == DRILL;
  int ky = fischDa ? fy : (st.art == 0 ? 440 : fy);           // Koeder am Grund oder im Mittelwasser
  gfx->drawLine(90, y0 + 6, px, ky, C_SCHNUR);
  if (fischDa) {
    gfx->fillEllipse(px + 22, fy, 26, 11, C_FISCH);
    gfx->fillTriangle(px + 46, fy, px + 64, fy - 12, px + 64, fy + 12, C_FISCH);
    gfx->fillCircle(px + 8, fy - 3, 3, C_BG);
  } else {
    gfx->fillCircle(px, ky, 6, st.art == 0 ? C_GRAU : C_GELB);  // Blei bzw. Koeder
  }
}

void zeigeEntfernung(const char* label) {
  char t[16];
  zahl(t, sizeof(t), "%5.1f m", st.entfernung);
  schreib(20, 78, t, 9, C_TEXT, C_BG);
  schreib(24, 152, label, 2, C_GRAU, C_BG);
}

void zeigeSpiel() {
  bool wechsel = (st.zustand != letzterZustand) || neuZeichnen;
  letzterZustand = st.zustand;
  neuZeichnen = false;

  if (st.zustand == ANBISS) {
    if (wechsel) {
      gfx->fillScreen(C_ROT);
      zentriert(400, 150, "BISS!", 14, C_TEXT, C_ROT);
      zentriert(400, 310, "Anhieb setzen!", 5, C_TEXT, C_ROT);
      gezeigtesIcon = -1;
    }
    return;
  }

  if (wechsel) {
    const char* titel = "Verbinde ...";
    switch (st.zustand) {
      case AUSWERFEN: titel = "Auswerfen"; break;
      case WARTEN:    titel = "Grundfischen"; break;
      case EINHOLEN:  titel = "Raubfischen"; break;
      case DRILL:     titel = "Drill"; break;
      case FEHLER:    titel = "Fehler in der Box"; break;
      default: break;
    }
    kopf(titel, st.zustand == FEHLER ? C_ROT : C_KOPF);
    if (st.zustand != FEHLER) knopf(K_AUFGEBEN, "Aufgeben", C_ROT, false, 2);
    fischPxGezeigt = -1;
    switch (st.zustand) {
      case AUSWERFEN: schreib(430, 90, "B\xC3\xBCgel offen lassen ...", 3, C_TEXT, C_BG); break;
      case WARTEN:    schreib(430, 90, "Warte auf einen Biss ...", 3, C_TEXT, C_BG);
                      schreib(430, 130, "Schnur leicht gespannt halten", 2, C_GRAU, C_BG); break;
      case DRILL:     schreib(430, 76, "Schnurzug", 2, C_GRAU, C_BG);
                      schreib(430, 156, "Ausdauer des Fisches", 2, C_GRAU, C_BG); break;
      case EINHOLEN:  for (int i = 5; i < ANZAHL_FISCHE; i++) schreib(430, 128 + (i - 5) * 30, FISCHE[i].name, 2, C_GRAU, C_BG); break;
      case FEHLER:    schreib(20, 100, "Die Box hat abgeschaltet.", 3, C_TEXT, C_BG);
                      schreib(20, 140, "Seriellen Monitor der Box ansehen und neu starten.", 2, C_GRAU, C_BG);
                      knopf(K_MENU, "Men\xC3\xBC", C_WAHL, false); break;
      default: break;
    }
  }
  if (st.zustand == FEHLER) return;

  switch (st.zustand) {
    case AUSWERFEN: zeigeEntfernung("Schnur drau\xC3\x9F" "en"); break;
    case WARTEN:    zeigeEntfernung("Entfernung zum K\xC3\xB6" "der"); break;
    case EINHOLEN: {
      zeigeEntfernung("Entfernung zum K\xC3\xB6" "der");
      char t[24];
      zahl(t, sizeof(t), "Tempo %4.2f m/s ", max(st.tempo, 0.0f));
      schreib(430, 80, t, 3, C_TEXT, C_BG);
      const int x0 = 590, w = 190;
      int xm = x0 + (int)(constrain(st.tempo, 0.0f, 1.5f) / 1.5f * w);
      for (int i = 5; i < ANZAHL_FISCHE; i++) {
        int y = 124 + (i - 5) * 30;
        gfx->fillRect(x0, y, w + 4, 22, C_BALKEN);
        int a = x0 + (int)(FISCHE[i].vMin / 1.5 * w), b = x0 + (int)(FISCHE[i].vMax / 1.5 * w);
        bool treffer = st.tempo >= FISCHE[i].vMin && st.tempo <= FISCHE[i].vMax;
        gfx->fillRect(a, y, b - a, 22, treffer ? C_GRUEN : 0x3B2C);
        gfx->fillRect(xm - 2, y - 3, 4, 28, C_GELB);
      }
      break;
    }
    case DRILL: {
      zeigeEntfernung("Entfernung zum Fisch");
      float zugAnteil = st.maxZug > 0 ? st.zug / st.maxZug : 0;
      balken(430, 100, 350, 40, zugAnteil, zugAnteil > 0.85 ? C_ROT : C_WAHL);
      balken(430, 180, 350, 40, st.ausdauer, C_GRUEN);
      if (st.fisch < ANZAHL_FISCHE) {
        const FischInfo& f = FISCHE[st.fisch];
        float rel = (st.gewicht - f.wMin) / (f.wMax - f.wMin);
        schreib(430, 236, rel > 0.6 ? "Der f\xC3\xBChlt sich schwer an! " : rel > 0.25 ? "Ein ordentlicher Fisch.    " : "Eher ein kleiner Fisch.    ",
                2, C_GELB, C_BG);
      }
      break;
    }
    default:
      if (wechsel) schreib(20, 100, "Warte auf die Box ...", 3, C_TEXT, C_BG);
      return;
  }
  zeichneSzene(wechsel);
  if (!verbunden()) fuss("Keine Verbindung zur Box!");
}

void zeigeErgebnis() {
  if (!neuZeichnen) return;
  neuZeichnen = false;
  const StatusPaket& e = ergebnisStatus;
  if (e.ergebnis == E_GELANDET && e.fisch < ANZAHL_FISCHE) {
    kopf("Gefangen!", C_GRUEN);
    schreib(20, 90, FISCHE[e.fisch].name, 6, C_TEXT, C_BG);
    char kg[16];
    zahl(kg, sizeof(kg), "%.2f kg", e.gewicht);
    schreib(20, 180, kg, 9, C_GELB, C_BG);
    if (ergebnisPlatz >= 0) {
      char t[32];
      snprintf(t, sizeof(t), ergebnisPlatz == 0 ? "Neuer Rekord!" : "Platz %d im Fangbuch", ergebnisPlatz + 1);
      schreib(20, 290, t, 4, C_TEXT, C_BG);
    }
  } else {
    const char* titel = "Ende"; const char* z1 = ""; const char* z2 = "";
    switch (e.ergebnis) {
      case E_SCHNURBRUCH:    titel = "Schnur gerissen"; z1 = "Zu heftig gezogen."; z2 = "Gleichm\xC3\xA4\xC3\x9Figer pumpen."; break;
      case E_BREMSE_ZU_FEST: titel = "Schnur gerissen"; z1 = "Die Rollenbremse war bei"; z2 = "der Flucht zu fest."; break;
      case E_AUSGESCHLITZT:  titel = "Ausgeschlitzt";   z1 = "Die Schnur war zu lange locker."; break;
      case E_KOEDER_ZURUECK: titel = "K\xC3\xB6" "der ist zur\xC3\xBC" "ck"; z1 = "Kein Biss. Kurbeltempo auf den"; z2 = "gr\xC3\xBCnen Bereich ausrichten."; break;
      case E_ABGEBROCHEN:    titel = "Abgebrochen"; break;
      default: break;
    }
    kopf(titel);
    schreib(20, 110, z1, 4, C_TEXT, C_BG);
    schreib(20, 160, z2, 4, C_TEXT, C_BG);
  }
  knopf(K_NOCHMAL, "Neu auswerfen", C_GRUEN, true);
  knopf(K_MENU, "Men\xC3\xBC", C_WAHL, false);
}

// ---------------- Touch ----------------
bool leseTipp(int& x, int& y) {          // true einmal pro Beruehrung
  static bool vorher = false;
  static unsigned long letzter = 0;
  touch.read();
  bool jetzt = touch.isTouched;
  bool tipp = jetzt && !vorher && millis() - letzter > 200;
  if (tipp) {
    x = touch.points[0].x; y = touch.points[0].y;
    if (TOUCH_X_SPIEGELN) x = 799 - x;
    if (TOUCH_Y_SPIEGELN) y = 479 - y;
    Serial.printf("Tipp: x=%d y=%d\n", x, y);
    letzter = millis();
  }
  vorher = jetzt;
  return tipp;
}

void verarbeiteTipp(int x, int y) {
  switch (ui) {
    case UI_MENU:
      if (drin(K_GRUND, x, y)) art = 0;
      else if (drin(K_RAUB, x, y)) art = 1;
      else if (drin(K_MINUS, x, y)) weite = max(10, weite - 5);
      else if (drin(K_PLUS, x, y)) weite = min(50, weite + 5);
      else if (drin(K_FANGBUCH, x, y)) { ui = UI_FANGBUCH; loeschenBestaetigen = false; neuZeichnen = true; }
      else if (drin(K_AUSWERFEN, x, y) && verbunden()) {
        sende(CMD_AUSWERFEN);
        rundeLaeuft = false; letzterZustand = 255;
        ui = UI_SPIEL; neuZeichnen = true;
      }
      break;
    case UI_FANGBUCH:
      if (drin(K_ZURUECK, x, y)) { ui = UI_MENU; neuZeichnen = true; }
      else if (drin(K_LOESCHEN, x, y)) {
        if (loeschenBestaetigen) { fangAnzahl = 0; speichereFangbuch(); loeschenBestaetigen = false; }
        else loeschenBestaetigen = true;
        neuZeichnen = true;
      }
      break;
    case UI_SPIEL:
      if (st.zustand == FEHLER && drin(K_MENU, x, y)) { ui = UI_MENU; neuZeichnen = true; }
      else if (drin(K_AUFGEBEN, x, y)) {
        if (!rundeLaeuft) { ui = UI_MENU; neuZeichnen = true; }
        else sende(CMD_ABBRUCH);
      }
      break;
    case UI_ERGEBNIS:
      if (drin(K_NOCHMAL, x, y) && verbunden()) {
        art = ergebnisStatus.art;
        sende(CMD_AUSWERFEN);
        rundeLaeuft = false; letzterZustand = 255;
        ui = UI_SPIEL; neuZeichnen = true;
      } else if (drin(K_MENU, x, y)) { ui = UI_MENU; neuZeichnen = true; }
      break;
  }
}

// ---------------- Setup und Loop ----------------
void setup() {
  Serial.begin(115200);
  if (!gfx->begin()) Serial.println("Display startet nicht - Pins und Timings pruefen.");
  pinMode(PIN_BACKLIGHT, OUTPUT);
  digitalWrite(PIN_BACKLIGHT, HIGH);
  gfx->fillScreen(C_BG);

  touch.begin();
  touch.setRotation(TOUCH_DREHUNG);

  ladeFangbuch();

  WiFi.mode(WIFI_STA);
  if (esp_now_init() == ESP_OK) {
    esp_now_peer_info_t peer = {};
    memcpy(peer.peer_addr, BROADCAST, 6);
    peer.channel = 0;
    peer.encrypt = false;
    esp_now_add_peer(&peer);
    esp_now_register_recv_cb(beiEmpfang);
  } else {
    Serial.println("ESP-NOW startet nicht.");
  }
}

void loop() {
  static unsigned long letzteAnzeige = 0;
  static uint8_t vorherBox = BEREIT;
  static bool warVerbunden = false;

  if (statusNeu) { statusNeu = false; st = stEingang; letzterStatus = millis(); }
  if (verbunden() != warVerbunden) { warVerbunden = !warVerbunden; if (ui != UI_MENU) neuZeichnen = true; }

  // Runde wurde am Pult gestartet: automatisch mitlaufen
  bool laeuft = st.zustand >= AUSWERFEN && st.zustand <= DRILL;
  bool lief = vorherBox >= AUSWERFEN && vorherBox <= DRILL;
  if (laeuft && !lief && ui != UI_SPIEL) {
    art = st.art;
    rundeLaeuft = true; letzterZustand = 255;
    ui = UI_SPIEL; neuZeichnen = true;
  }
  vorherBox = st.zustand;

  if (ui == UI_SPIEL) {
    if (laeuft) rundeLaeuft = true;
    if (rundeLaeuft && st.zustand == ENDE) {
      ergebnisStatus = st;
      ergebnisPlatz = (st.ergebnis == E_GELANDET && st.fisch < ANZAHL_FISCHE) ? trageEin(st.fisch, st.gewicht) : -1;
      ui = UI_ERGEBNIS; neuZeichnen = true;
    }
  }

  int tx, ty;
  if (leseTipp(tx, ty)) verarbeiteTipp(tx, ty);

  if (neuZeichnen || millis() - letzteAnzeige > 100) {
    letzteAnzeige = millis();
    switch (ui) {
      case UI_MENU:     zeigeMenu();     break;
      case UI_FANGBUCH: zeigeFangbuch(); break;
      case UI_SPIEL:    zeigeSpiel();    break;
      case UI_ERGEBNIS: zeigeErgebnis(); break;
    }
    if (!(ui == UI_SPIEL && st.zustand == ANBISS)) verbindungsIcon();
  }
}
