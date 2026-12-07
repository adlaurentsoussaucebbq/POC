/*
 * Passerelle ESP-NOW -> MQTT
 * Binôme 14 - ALLOUCHE & RANDRIANARISOA - IoTConso PoC
 *
 * Alimentée sur secteur : elle reste connectée au WiFi en permanence, reçoit les
 * trames ESP-NOW de la boîte et les republie telles quelles sur le broker MQTT.
 *
 * IMPORTANT : ESP-NOW et la connexion WiFi partagent la même radio, donc le même canal.
 * La boîte émet sur GATEWAY_CHANNEL : fixez le canal de votre box/point d'accès
 * (pas de canal "auto"), et recopiez dans la boîte la MAC et le canal affichés ici.
 */
#include <Arduino.h>
#include <WiFi.h>
#include <esp_now.h>
#include <PubSubClient.h>
#include "secrets.h"

#define SERIAL_PREFIX "[Binome 14 - ALLOUCHE & RANDRIANARISOA] passerelle - "
#define TAILLE_FILE 8

// Petite file circulaire : le callback ESP-NOW tourne dans la tâche WiFi,
// on n'y fait donc aucun appel réseau, seulement une copie.
struct Trame { char data[ESP_NOW_MAX_DATA_LEN + 1]; };
static Trame fileTrames[TAILLE_FILE];
static volatile uint8_t ecriture = 0, lecture = 0;
static portMUX_TYPE verrou = portMUX_INITIALIZER_UNLOCKED;

WiFiClient tcp;
PubSubClient mqtt(tcp);

static void surReception(const uint8_t *mac, const uint8_t *data, int len) {
  if (len <= 0 || len > ESP_NOW_MAX_DATA_LEN) return;
  portENTER_CRITICAL(&verrou);
  uint8_t suivant = (ecriture + 1) % TAILLE_FILE;
  if (suivant != lecture) {                        // file pleine : trame perdue
    memcpy(fileTrames[ecriture].data, data, len);
    fileTrames[ecriture].data[len] = '\0';
    ecriture = suivant;
  }
  portEXIT_CRITICAL(&verrou);
}

static void connecterMqtt() {
  while (!mqtt.connected()) {
    String id = "passerelle-" + String((uint32_t)ESP.getEfuseMac(), HEX);
    bool ok = strlen(MQTT_USER) ? mqtt.connect(id.c_str(), MQTT_USER, MQTT_PASSWORD)
                                : mqtt.connect(id.c_str());
    Serial.printf(SERIAL_PREFIX "MQTT %s\n", ok ? "connecte" : "echec, nouvel essai dans 2 s");
    if (!ok) delay(2000);
  }
}

void setup() {
  Serial.begin(115200);
  WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  while (WiFi.status() != WL_CONNECTED) delay(200);
  WiFi.setSleep(false);                          // la radio doit écouter en continu
  Serial.printf(SERIAL_PREFIX "WiFi OK, IP %s\n", WiFi.localIP().toString().c_str());
  Serial.printf(SERIAL_PREFIX "A recopier dans secrets.h de la boite :\n");
  uint8_t mac[6];
  WiFi.macAddress(mac);
  Serial.printf(SERIAL_PREFIX "  #define GATEWAY_MAC { 0x%02X, 0x%02X, 0x%02X, 0x%02X, 0x%02X, 0x%02X }\n",
                mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
  Serial.printf(SERIAL_PREFIX "  #define GATEWAY_CHANNEL %d\n", WiFi.channel());

  if (esp_now_init() != ESP_OK) {
    Serial.println(SERIAL_PREFIX "ESP-NOW : init impossible, redemarrage");
    delay(1000);
    ESP.restart();
  }
  esp_now_register_recv_cb(surReception);

  mqtt.setServer(MQTT_HOST, MQTT_PORT);
  connecterMqtt();
}

void loop() {
  if (WiFi.status() != WL_CONNECTED) {
    Serial.println(SERIAL_PREFIX "WiFi perdu, reconnexion");
    WiFi.reconnect();
    delay(1000);
    return;
  }
  connecterMqtt();
  mqtt.loop();

  while (lecture != ecriture) {
    Trame t;
    portENTER_CRITICAL(&verrou);
    t = fileTrames[lecture];
    lecture = (lecture + 1) % TAILLE_FILE;
    portEXIT_CRITICAL(&verrou);
    String topic = String("bal/") + BOX_ID + "/event";
    bool ok = mqtt.publish(topic.c_str(), t.data);
    Serial.printf(SERIAL_PREFIX "ESP-NOW -> MQTT %s : %s\n", ok ? "OK" : "ECHEC", t.data);
  }
  delay(10);
}
