/*
 * Boîte aux lettres connectée - objet principal (ESP32 sur batterie)
 * Binôme 14 - ALLOUCHE & RANDRIANARISOA - IoTConso PoC
 *
 * Principe : deep sleep par défaut, aucun réveil périodique.
 *   - EXT0 (ILS du volet)        -> F1 : pesée, puis radio seulement si le poids a changé
 *   - EXT1 (bouton "colis")      -> F2 : LED pour le livreur + événement au serveur
 *   - EXT1 (ILS porte, optionnel)-> remise à zéro du compteur quand le courrier est relevé
 * L'objet n'attend jamais de réponse du serveur : il publie puis se rendort.
 */
#include <Arduino.h>
#include <WiFi.h>
#include <esp_sleep.h>
#include <esp_wifi.h>
#include <driver/rtc_io.h>
#include <driver/gpio.h>
#include <time.h>
#include <HX711.h>

#include "config.h"
#include "secrets.h"

#if defined(TRANSPORT_WIFI)
  #include <PubSubClient.h>
#elif defined(TRANSPORT_ESPNOW)
  #include <esp_now.h>
#else
  #error "Definir TRANSPORT_WIFI ou TRANSPORT_ESPNOW (voir platformio.ini)"
#endif

#if DEBUG_SERIAL
  #define LOG(...) do { Serial.print(SERIAL_PREFIX); Serial.printf("boot #%u - ", bootCount); \
                        Serial.printf(__VA_ARGS__); Serial.println(); } while (0)
#else
  #define LOG(...) do {} while (0)
#endif

// ---------- Données conservées en mémoire RTC entre deux deep sleep ----------
// Elles sont perdues en cas de coupure d'alimentation ou de reset matériel (bouton EN).
RTC_DATA_ATTR uint32_t bootCount = 0;
RTC_DATA_ATTR long     tareBrute = 0;           // valeur brute du HX711 boîte vide
RTC_DATA_ATTR float    dernierPoids = 0.0f;     // dernier poids validé (g)
RTC_DATA_ATTR uint16_t nbPlis = 0;              // plis en attente
RTC_DATA_ATTR bool     voletBloque = false;     // EXT0 réarmé sur la fermeture du volet
RTC_DATA_ATTR bool     boutonBloque = false;    // bouton maintenu : retiré du masque EXT1
RTC_DATA_ATTR bool     porteBloquee = false;
RTC_DATA_ATTR bool     colisDejaSignale = false;
RTC_DATA_ATTR time_t   dernierAppuiColis = 0;   // l'horloge RTC continue pendant le deep sleep
RTC_DATA_ATTR uint8_t  wifiCanal = 0;           // reconnexion rapide (canal + BSSID)
RTC_DATA_ATTR uint8_t  wifiBssid[6] = {0};

HX711 balance;

// =====================================================================
//  Pesée (HX711 + cellule de charge)
// =====================================================================
static void hxAlimenter(bool on) {
#if HX_POWER_MODE == HX_POWER_MOSFET
  pinMode(PIN_HX_POWER, OUTPUT);
  digitalWrite(PIN_HX_POWER, on ? LOW : HIGH);   // P-MOSFET : LOW = passant
#endif
  if (on) {
#if HX_POWER_MODE == HX_POWER_PD
    gpio_hold_dis((gpio_num_t)PIN_HX_SCK);       // libère SCK maintenu haut pendant le sommeil
#endif
    balance.begin(PIN_HX_DOUT, PIN_HX_SCK);
    balance.power_up();                          // SCK à LOW => HX711 actif
  } else {
#if HX_POWER_MODE == HX_POWER_MOSFET
    // HX711 non alimenté : on ne laisse pas SCK à l'état haut (il l'alimenterait par sa broche)
    pinMode(PIN_HX_SCK, INPUT);
    pinMode(PIN_HX_DOUT, INPUT);
#else
    balance.power_down();                        // SCK à HIGH > 60 us => power-down
    gpio_hold_en((gpio_num_t)PIN_HX_SCK);        // maintenu pendant le deep sleep
    gpio_deep_sleep_hold_en();
#endif
  }
}

// Renvoie la valeur brute moyenne, ou false si le HX711 ne répond pas.
static bool lireBrut(long &brut) {
  hxAlimenter(true);
  delay(HX_SETTLE_MS);
  bool ok = balance.wait_ready_timeout(1000);    // évite de bloquer (et vider la batterie)
  if (ok) {
    balance.read();                              // 1re conversion après mise sous tension : ignorée
    brut = balance.read_average(HX_SAMPLES);
  }
  hxAlimenter(false);
  return ok;
}

static bool peser(float &grammes) {
  long brut;
  uint32_t t0 = millis();
  if (!lireBrut(brut)) { LOG("HX711 ne repond pas"); return false; }
  grammes = (brut - tareBrute) / HX_CALIBRATION;
  LOG("pesee : %.1f g (brut %ld) en %lu ms", grammes, brut, millis() - t0);
  return true;
}

// =====================================================================
//  Utilitaires
// =====================================================================
static uint16_t lireBatterieMv() {
#if USE_BATTERY_ADC
  return (uint16_t)(analogReadMilliVolts(PIN_BATTERY) * BATTERY_DIVIDER);
#else
  return 0;
#endif
}

// Attend que la broche repasse à LOW (volet/porte refermé, bouton relâché).
static bool attendreRelachement(int pin, uint32_t timeoutMs) {
  uint32_t t0 = millis();
  while (digitalRead(pin) == HIGH) {
    if (millis() - t0 > timeoutMs) return false;
    delay(20);
  }
  return true;
}

// =====================================================================
//  Transport : WiFi + MQTT, ou ESP-NOW vers la passerelle
// =====================================================================
#if defined(TRANSPORT_WIFI)
static bool connecterWifi() {
  WiFi.persistent(false);                        // pas d'écriture en flash à chaque réveil
  WiFi.mode(WIFI_STA);
#if USE_STATIC_IP
  WiFi.config(IPAddress(STATIC_IP), IPAddress(GATEWAY_IP), IPAddress(SUBNET_MASK), IPAddress(DNS_IP));
#endif
  for (int essai = 0; essai < 2; essai++) {
    uint32_t t0 = millis();
    bool rapide = (essai == 0 && wifiCanal != 0);
    if (rapide) WiFi.begin(WIFI_SSID, WIFI_PASSWORD, wifiCanal, wifiBssid, true);
    else        WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
    while (WiFi.status() != WL_CONNECTED && millis() - t0 < TIMEOUT_WIFI_MS) delay(10);
    if (WiFi.status() == WL_CONNECTED) {
      wifiCanal = WiFi.channel();
      memcpy(wifiBssid, WiFi.BSSID(), 6);
      LOG("WiFi connecte (%s) en %lu ms, RSSI %d dBm", rapide ? "rapide" : "complet",
          millis() - t0, WiFi.RSSI());
      return true;
    }
    LOG("WiFi : echec %s", rapide ? "reconnexion rapide, essai complet" : "connexion");
    WiFi.disconnect();
    wifiCanal = 0;                               // le point d'accès a peut-être changé de canal
    if (!rapide) break;
  }
  return false;
}

static bool envoyer(const char *payload) {
  if (!connecterWifi()) return false;
  WiFiClient tcp;
  PubSubClient mqtt(tcp);
  mqtt.setServer(MQTT_HOST, MQTT_PORT);
  mqtt.setSocketTimeout(TIMEOUT_MQTT_MS / 1000);
  String clientId = String(BOX_ID) + "-" + String((uint32_t)ESP.getEfuseMac(), HEX);
  bool ok = (strlen(MQTT_USER) > 0) ? mqtt.connect(clientId.c_str(), MQTT_USER, MQTT_PASSWORD)
                                    : mqtt.connect(clientId.c_str());
  if (ok) {
    String topic = String("bal/") + BOX_ID + "/event";
    ok = mqtt.publish(topic.c_str(), payload);   // QoS 0 : pas d'attente d'accusé
    mqtt.loop();
    delay(30);                                   // laisse la pile TCP vider son tampon
    mqtt.disconnect();
  }
  LOG("MQTT %s : %s", ok ? "publie" : "ECHEC", payload);
  WiFi.disconnect(true);
  WiFi.mode(WIFI_OFF);
  return ok;
}

#elif defined(TRANSPORT_ESPNOW)
static volatile bool envoiTermine = false;
static volatile bool envoiReussi = false;

static void surEnvoi(const uint8_t *mac, esp_now_send_status_t statut) {
  envoiReussi = (statut == ESP_NOW_SEND_SUCCESS);  // accusé MAC de la passerelle, pas du serveur
  envoiTermine = true;
}

static bool envoyer(const char *payload) {
  static const uint8_t macPasserelle[6] = GATEWAY_MAC;
  uint32_t t0 = millis();
  WiFi.mode(WIFI_STA);
  esp_wifi_set_promiscuous(true);
  esp_wifi_set_channel(GATEWAY_CHANNEL, WIFI_SECOND_CHAN_NONE);  // même canal que la passerelle
  esp_wifi_set_promiscuous(false);
  if (esp_now_init() != ESP_OK) { LOG("ESP-NOW : init impossible"); return false; }
  esp_now_register_send_cb(surEnvoi);
  esp_now_peer_info_t pair = {};
  memcpy(pair.peer_addr, macPasserelle, 6);
  pair.channel = GATEWAY_CHANNEL;
  pair.encrypt = false;
  esp_now_add_peer(&pair);

  size_t len = strlen(payload);
  if (len > ESP_NOW_MAX_DATA_LEN) len = ESP_NOW_MAX_DATA_LEN;
  bool ok = false;
  for (int essai = 0; essai < 3 && !ok; essai++) {
    envoiTermine = false;
    esp_now_send(macPasserelle, (const uint8_t *)payload, len);
    uint32_t t1 = millis();
    while (!envoiTermine && millis() - t1 < 100) delay(1);
    ok = envoiTermine && envoiReussi;
  }
  LOG("ESP-NOW %s en %lu ms : %s", ok ? "envoye" : "ECHEC", millis() - t0, payload);
  esp_now_deinit();
  WiFi.mode(WIFI_OFF);
  return ok;
}
#endif

static bool envoyerEvenement(const char *evenement, float poids) {
  char payload[200];
  snprintf(payload, sizeof(payload),
           "{\"id\":\"%s\",\"event\":\"%s\",\"plis\":%u,\"poids_g\":%.1f,\"pleine\":%s,"
           "\"bat_mv\":%u,\"boot\":%u,\"eveil_ms\":%lu}",
           BOX_ID, evenement, nbPlis, poids, poids >= SEUIL_PLEINE_G ? "true" : "false",
           lireBatterieMv(), bootCount, millis());
  return envoyer(payload);
}

// =====================================================================
//  Fonctions F1 / F2
// =====================================================================
static void premierDemarrage() {
  // Démarrage après mise sous tension ou reset : la boîte doit être VIDE.
  LOG("premier demarrage : tare de la balance (boite vide)");
  long brut;
  if (lireBrut(brut)) tareBrute = brut;
  dernierPoids = 0;
  nbPlis = 0;
  voletBloque = (digitalRead(PIN_ILS_VOLET) == HIGH);
  boutonBloque = porteBloquee = false;
  colisDejaSignale = false;
  envoyerEvenement("demarrage", 0);
}

// Compare le poids actuel au dernier poids validé et notifie si besoin.
static void analyserPoids(bool ouverturePorte) {
  float poids;
  if (!peser(poids)) return;
  float delta = poids - dernierPoids;
  if (delta >= SEUIL_PLI_G && !ouverturePorte) {
    nbPlis++;
    dernierPoids = poids;
    envoyerEvenement("courrier", poids);
  } else if (delta <= -SEUIL_RELEVE_G) {
    nbPlis = 0;
    dernierPoids = poids;
    envoyerEvenement("releve", poids);
  } else {
    // Vibration, rebond du volet, pli trop léger : aucune radio allumée.
    LOG("variation %.1f g sous le seuil : pas d'envoi", delta);
  }
}

static void traiterVolet() {
  if (voletBloque) {
    // Réveil sur la FERMETURE d'un volet resté ouvert.
    LOG("volet enfin referme");
    voletBloque = false;
  } else {
    LOG("ouverture du volet");
    if (!attendreRelachement(PIN_ILS_VOLET, TIMEOUT_FERMETURE_MS)) {
      // Volet coincé ouvert : EXT0 réveille sur niveau, il faut le réarmer sur la fermeture
      // sinon l'ESP32 se réveille en boucle.
      LOG("volet reste ouvert : reveil rearme sur la fermeture");
      voletBloque = true;
    }
    delay(ATTENTE_VOLET_MS);                     // le pli finit de tomber
  }
  analyserPoids(false);
}

#if USE_ILS_PORTE
static void traiterPorte() {
  LOG("ouverture de la porte de retrait");
  if (!attendreRelachement(PIN_ILS_PORTE, TIMEOUT_FERMETURE_MS)) porteBloquee = true;
  delay(ATTENTE_VOLET_MS);
  analyserPoids(true);
}
#endif

static void traiterColis() {
  time_t maintenant = time(nullptr);
  bool rebond = colisDejaSignale && (maintenant - dernierAppuiColis) < ANTI_REBOND_COLIS_S;
  pinMode(PIN_LED, OUTPUT);
  if (rebond) {
    LOG("appui colis ignore (deja signale il y a %ld s)", (long)(maintenant - dernierAppuiColis));
    for (int i = 0; i < 2; i++) {                // 2 clignotements courts : "déjà pris en compte"
      digitalWrite(PIN_LED, HIGH); delay(120);
      digitalWrite(PIN_LED, LOW);  delay(120);
    }
  } else {
    LOG("bouton colis : envoi au serveur");
    uint32_t t0 = millis();
    digitalWrite(PIN_LED, HIGH);                 // retour immédiat pour le livreur
    float poids = dernierPoids;
    envoyerEvenement("colis", poids);
    while (millis() - t0 < LED_MS) delay(10);
    digitalWrite(PIN_LED, LOW);
    colisDejaSignale = true;
    dernierAppuiColis = maintenant;
  }
  if (!attendreRelachement(PIN_BOUTON_COLIS, 5000)) {
    LOG("bouton maintenu : retire des sources de reveil");
    boutonBloque = true;
  }
}

// =====================================================================
//  Mise en sommeil
// =====================================================================
static void configurerBroche(gpio_num_t pin) {
  rtc_gpio_pullup_dis(pin);                      // pull-down EXTERNE 1 MOhm, pas de pull interne
  rtc_gpio_pulldown_dis(pin);
}

static void dormir() {
  // Un blocage n'est levé que si la broche est revenue au repos.
  if (boutonBloque && digitalRead(PIN_BOUTON_COLIS) == LOW) boutonBloque = false;
#if USE_ILS_PORTE
  if (porteBloquee && digitalRead(PIN_ILS_PORTE) == LOW) porteBloquee = false;
#endif

  configurerBroche(PIN_ILS_VOLET);
  esp_sleep_enable_ext0_wakeup(PIN_ILS_VOLET, voletBloque ? 0 : 1);

  uint64_t masque = 0;
  if (!boutonBloque) { masque |= 1ULL << PIN_BOUTON_COLIS; configurerBroche(PIN_BOUTON_COLIS); }
#if USE_ILS_PORTE
  if (!porteBloquee) { masque |= 1ULL << PIN_ILS_PORTE; configurerBroche(PIN_ILS_PORTE); }
#endif
  if (masque) esp_sleep_enable_ext1_wakeup(masque, ESP_EXT1_WAKEUP_ANY_HIGH);

  LOG("deep sleep apres %lu ms d'eveil (plis=%u, poids=%.1f g)", millis(), nbPlis, dernierPoids);
#if DEBUG_SERIAL
  Serial.flush();
#endif
  esp_deep_sleep_start();                        // aucun réveil par timer
}

// =====================================================================
//  Calibration (env "calibration") : obtenir HX_CALIBRATION
// =====================================================================
#ifdef CALIBRATION_MODE
static float facteur = HX_CALIBRATION;
static long tareCal = 0;

void setup() {
  Serial.begin(115200);
  delay(500);
  Serial.println(SERIAL_PREFIX "CALIBRATION - laisser la balance vide");
  hxAlimenter(true);
  delay(500);
  balance.wait_ready_timeout(2000);
  tareCal = balance.read_average(20);
  Serial.printf(SERIAL_PREFIX "tare brute = %ld\n", tareCal);
  Serial.println(SERIAL_PREFIX "Poser une masse connue, taper sa masse en g puis Entree");
}

void loop() {
  if (Serial.available()) {
    float masse = Serial.parseFloat();
    if (masse > 0) {
      long brut = balance.read_average(20);
      facteur = (brut - tareCal) / masse;
      Serial.printf(SERIAL_PREFIX "HX_CALIBRATION = %.2f  (a copier dans config.h)\n", facteur);
    }
    while (Serial.available()) Serial.read();
  }
  long brut = balance.read_average(5);
  Serial.printf(SERIAL_PREFIX "brut %ld  ->  %.1f g\n", brut, (brut - tareCal) / facteur);
  delay(500);
}

#else
// =====================================================================
//  Programme principal : tout se passe dans setup(), puis deep sleep
// =====================================================================
void setup() {
  setCpuFrequencyMhz(80);                        // suffisant ici, et moins gourmand que 240 MHz
#if DEBUG_SERIAL
  Serial.begin(115200);
#endif
  bootCount++;
  // Les broches de réveil sont encore en mode RTC après le deep sleep : on les rend au GPIO normal.
  rtc_gpio_deinit(PIN_ILS_VOLET);
  rtc_gpio_deinit(PIN_BOUTON_COLIS);
  pinMode(PIN_ILS_VOLET, INPUT);
  pinMode(PIN_BOUTON_COLIS, INPUT);
#if USE_ILS_PORTE
  rtc_gpio_deinit(PIN_ILS_PORTE);
  pinMode(PIN_ILS_PORTE, INPUT);
#endif
#if HX_POWER_MODE == HX_POWER_MOSFET
  hxAlimenter(false);
#endif

  esp_sleep_wakeup_cause_t cause = esp_sleep_get_wakeup_cause();
  switch (cause) {
    case ESP_SLEEP_WAKEUP_EXT0:
      traiterVolet();
      break;
    case ESP_SLEEP_WAKEUP_EXT1: {
      uint64_t statut = esp_sleep_get_ext1_wakeup_status();
      if (statut & (1ULL << PIN_BOUTON_COLIS)) traiterColis();
#if USE_ILS_PORTE
      if (statut & (1ULL << PIN_ILS_PORTE)) traiterPorte();
#endif
      break;
    }
    default:                                     // mise sous tension, reset EN, flash...
      premierDemarrage();
      break;
  }
  dormir();
}

void loop() {}                                   // jamais atteint
#endif
