// Configuration matérielle et seuils de la boîte aux lettres.
// Chaque broche doit être justifiée dans le rapport, avec sa source (datasheet / TRM / schéma).
#pragma once
#include <Arduino.h>

#define SERIAL_PREFIX "[Binome 14 - ALLOUCHE & RANDRIANARISOA] "
#define DEBUG_SERIAL 1          // mettre à 0 pour les mesures de consommation finales
#define BOX_ID "bal01"          // identifiant de la boîte, utilisé dans le topic MQTT

// ---------- Broches ----------
// Réveil EXT0 : doit être une broche RTC (GPIO 0,2,4,12-15,25-27,32-39).
// ILS entre 3V3 et la broche, pull-down EXTERNE 1 MOhm vers GND.
// ILS OUVERT quand le volet est fermé => aucun courant au repos.
#define PIN_ILS_VOLET     GPIO_NUM_33

// Réveil EXT1 (ANY_HIGH) : broches RTC aussi.
// Bouton entre 3V3 et la broche, pull-down EXTERNE 1 MOhm vers GND.
#define PIN_BOUTON_COLIS  GPIO_NUM_32

// Optionnel : ILS sur la porte de retrait (même câblage), pour remettre
// le compteur à zéro dès que le courrier est relevé. 0 pour désactiver.
#define USE_ILS_PORTE     0
#define PIN_ILS_PORTE     GPIO_NUM_27

// HX711 : broches numériques simples, hors strapping (0, 2, 5, 12, 15).
#define PIN_HX_DOUT       19
#define PIN_HX_SCK        18

// Alimentation du HX711 + cellule :
//  HX_POWER_MOSFET   : P-MOSFET côté haut, grille sur PIN_HX_POWER,
//                      pull-up 100 kOhm grille->source pour qu'il reste bloqué en deep sleep.
//  HX_POWER_PD       : pas de MOSFET, mode power-down interne du HX711 (SCK maintenu haut
//                      pendant le deep sleep grâce au "GPIO hold").
// Comparer les deux au shunt de 100 Ohm : c'est une bonne mesure pour le rapport.
#define HX_POWER_MOSFET   1
#define HX_POWER_PD       2
#define HX_POWER_MODE     HX_POWER_MOSFET
#define PIN_HX_POWER      23     // LOW = HX711 alimenté (P-MOSFET)

// LED de confirmation pour le livreur (résistance 220-330 Ohm en série)
#define PIN_LED           26

// Mesure de la batterie : pont 1 MOhm / 1 MOhm + condensateur 100 nF sur ADC1
// (ADC2 est inutilisable quand le WiFi tourne). 0 pour désactiver.
#define USE_BATTERY_ADC   1
#define PIN_BATTERY       35
#define BATTERY_DIVIDER   2.0f

// ---------- Pesée ----------
// Facteur obtenu avec l'environnement "calibration" (unités brutes par gramme).
#define HX_CALIBRATION    420.0f
#define HX_SAMPLES        10      // moyenne de N lectures
#define HX_SETTLE_MS      100     // délai après mise sous tension du HX711
#define SEUIL_PLI_G       4.0f    // hausse minimale pour compter un pli (~5 g visés)
#define SEUIL_RELEVE_G    4.0f    // baisse minimale pour considérer la boîte vidée
#define SEUIL_PLEINE_G    300.0f  // au-delà : notification "boîte bien remplie"

// ---------- Temporisations ----------
#define ATTENTE_VOLET_MS      800    // laisser le pli tomber et le volet se stabiliser
#define TIMEOUT_FERMETURE_MS  10000  // volet resté ouvert au-delà : on réarme sur la fermeture
#define LED_MS                400
#define ANTI_REBOND_COLIS_S   180    // appuis répétés ignorés pendant 3 min
#define TIMEOUT_WIFI_MS       6000
#define TIMEOUT_MQTT_MS       3000
