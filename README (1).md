# Boîte aux lettres connectée (PoC IoTConso, binôme 14)

Projet de Gabin Allouche et Evan Randrianarisoa.

```
esp32_boite/        objet principal sur batterie (F1 courrier, F2 colis), PlatformIO
esp32_passerelle/   passerelle ESP-NOW -> MQTT, seulement si le WiFi ne porte pas jusqu'au RDC
serveur/            broker Mosquitto + bot Telegram (notifications, /etat, arbre de décision colis)
```

## 1. Câblage de la boîte (NodeMCU ESP32)

| Élément | Broche ESP32 | Câblage | Pourquoi cette broche |
|---|---|---|---|
| ILS du volet | GPIO 33 | ILS entre 3V3 et GPIO 33, pull-down 1 MΩ vers GND | Broche RTC, obligatoire pour le réveil EXT0 |
| Bouton « colis » | GPIO 32 | Bouton entre 3V3 et GPIO 32, pull-down 1 MΩ vers GND | Broche RTC, obligatoire pour le réveil EXT1 |
| ILS porte (optionnel) | GPIO 27 | Comme le volet. Activer `USE_ILS_PORTE` | Broche RTC, ajoutée au masque EXT1 |
| HX711 DOUT | GPIO 19 | Sortie DT du module | GPIO simple, hors strapping |
| HX711 SCK | GPIO 18 | Entrée SCK du module | GPIO simple, hors strapping |
| Grille du P-MOSFET | GPIO 23 | Source au 3V3, drain vers VCC du HX711, **pull-up 100 kΩ grille-source** | La broche flotte en deep sleep : la pull-up garde le MOSFET bloqué |
| LED livreur | GPIO 26 | Avec une résistance de 220 à 330 Ω vers GND | Sortie simple, hors strapping |
| Batterie | GPIO 35 | Pont 1 MΩ / 1 MΩ + 100 nF, depuis le + de la 18650 | ADC1, car l'ADC2 ne marche pas quand le WiFi tourne |

Points importants :
- **L'ILS doit être ouvert quand le volet est fermé.** Sinon du courant traverse la pull-down en permanence. Prenez un ILS normalement fermé, ou placez l'aimant de façon à ce qu'il s'approche quand le volet s'ouvre.
- On utilise des pull-down **externes** de forte valeur (1 MΩ, soit environ 3 µA quand le contact est fermé) plutôt que les pull internes.
- Évitez les broches 0, 2, 5, 12 et 15 (strapping). Les GPIO 34 à 39 sont en entrée seulement.
- Dans le tableau de preuves, chaque ligne doit citer sa source : la datasheet de l'ESP32 (section RTC_GPIO), le TRM ou le schéma de la NodeMCU.
- **Alimentation :** 18650, puis LDO 3,3 V, puis broche 3V3 (pas VIN, pour ne pas passer par l'AMS1117 de la carte). Ajoutez un condensateur de 470 à 1000 µF près de l'ESP32 pour encaisser le pic WiFi, et vérifiez ce pic dans WaveForms.

## 2. Firmware de la boîte

1. Installez PlatformIO (comme en TP) et ouvrez le dossier `esp32_boite`.
2. Copiez `include/secrets.h.example` en `include/secrets.h`, puis remplissez le WiFi et l'IP du broker.
3. **Calibration de la balance :** lancez l'environnement `calibration`, ouvrez le moniteur série, laissez la balance vide, posez une masse connue et tapez sa valeur en grammes. Recopiez la valeur de `HX_CALIBRATION` dans `include/config.h`.
4. Téléversez l'environnement `boite_wifi`, ou `boite_espnow` si vous utilisez la passerelle.
5. **Démarrez la boîte vide** : chaque mise sous tension refait la tare.

Commandes :
```
pio run -e calibration -t upload -t monitor
pio run -e boite_wifi  -t upload -t monitor
```

Déroulement d'un réveil :
- **Volet (EXT0) :** l'ESP32 attend que le volet se referme, laisse le pli se poser, puis pèse avec le HX711 alimenté seulement pendant la mesure. Si le poids a augmenté de plus de 4 g, il ajoute un pli et allume le WiFi pour publier en MQTT. Sinon il se rendort sans allumer la radio. Une baisse de poids signifie « courrier relevé ».
- **Volet resté ouvert :** le réveil est réarmé sur la fermeture, sinon l'ESP32 se réveillerait en boucle.
- **Bouton colis (EXT1) :** la LED s'allume tout de suite et l'événement part au serveur. Un nouvel appui dans les 3 minutes fait seulement clignoter la LED deux fois.
- Les données à garder (tare, dernier poids, compteur, canal et BSSID du WiFi, heure du dernier appui) sont en `RTC_DATA_ATTR`.
- Il n'y a **aucun réveil par timer**.

Le message MQTT (topic `bal/bal01/event`) ressemble à ceci :
```json
{"id":"bal01","event":"courrier","plis":2,"poids_g":31.5,"pleine":false,"bat_mv":3980,"boot":17,"eveil_ms":1240}
```
`event` vaut `courrier`, `releve`, `colis` ou `demarrage`. `eveil_ms` donne la durée d'éveil au moment de l'envoi, ce qui sert pour le calcul d'autonomie.

Pour les mesures de consommation finales, passez `DEBUG_SERIAL` à 0 dans `config.h`.

## 3. Passerelle ESP-NOW (seulement si le RSSI au RDC est trop faible)

1. Fixez le canal WiFi de la box (pas de canal « auto »), car ESP-NOW doit émettre sur le même canal.
2. Ouvrez `esp32_passerelle`, créez `include/secrets.h` à partir de l'exemple, téléversez, puis ouvrez le moniteur série.
3. Recopiez les lignes `GATEWAY_MAC` et `GATEWAY_CHANNEL` affichées dans le `secrets.h` de la boîte, puis téléversez `boite_espnow`.

ESP-NOW évite l'association WiFi, le DHCP et le TCP. L'éveil est donc plus court. C'est une comparaison intéressante à mesurer pour le rapport.

## 4. Serveur : broker + bot Telegram

Sur un PC ou un Raspberry Pi du même réseau :

```bash
# Broker MQTT
sudo apt install mosquitto mosquitto-clients     # ou l'installeur Windows de mosquitto.org
mosquitto -c serveur/mosquitto.conf -v

# Bot
cd serveur
python3 -m venv .venv && source .venv/bin/activate
pip install -r requirements.txt
cp .env.example .env        # puis remplir
python bot.py
```

Configuration :
1. Sur Telegram, parlez à **@BotFather**, tapez `/newbot` et collez le jeton dans `TELEGRAM_TOKEN`.
2. Lancez le bot et envoyez `/start` depuis le compte du destinataire, puis depuis celui du voisin. Le bot répond avec le `chat_id` de chacun : reportez-les dans `.env` et relancez.

Ce que voit l'utilisateur :
- « 📬 Nouveau courrier : 2 pli(s) en attente », avec un avertissement si la boîte est bien remplie.
- `/etat` répond « 📭 Pas de courrier : inutile de vous arrêter au rez-de-chaussée », ou le nombre de plis.
- Une alerte quand la batterie devient faible.

Arbre de décision du colis (géré par le serveur, l'ESP32 n'attend rien) :
```
Bouton livreur
  -> destinataire : [Je descends] -> fin
                    [Je suis absent] ou pas de réponse en 2 min -> voisin
  -> voisin       : [Je m'en occupe] -> fin, destinataire prévenu
                    [Indisponible] ou pas de réponse en 3 min -> destinataire prévenu (avis de passage)
```
Les délais se règlent dans `.env`.

**Tester sans ESP32 :**
```bash
mosquitto_pub -t bal/bal01/event -m '{"id":"bal01","event":"courrier","plis":1,"poids_g":12,"pleine":false,"bat_mv":4000}'
mosquitto_pub -t bal/bal01/event -m '{"id":"bal01","event":"colis","plis":1,"poids_g":12,"pleine":false,"bat_mv":4000}'
```

## 5. Plan de mesures (Analog Discovery 2)

| Mesure | Shunt | Ce qu'on en tire |
|---|---|---|
| Courant en deep sleep | 100 Ω | Poste dominant de l'autonomie |
| Faux réveil (pesée sans radio) | 1 Ω | Coût d'une vibration ou d'un rebond du volet |
| Réveil courrier avec WiFi + MQTT | 1 Ω | Énergie par notification (pic et durée) |
| Le même réveil en ESP-NOW | 1 Ω | Comparaison WiFi / ESP-NOW |
| HX711 : MOSFET ou power-down | 100 Ω | Choix `HX_POWER_MODE` |

Le shunt de 100 Ω ne sert qu'en veille : prévoyez un cavalier pour le court-circuiter avant tout réveil.

Calcul d'autonomie :
`I_moy = I_veille + (n_réveils/jour × charge_par_réveil) / 86400`, puis `autonomie = capacité_18650 / I_moy`.
Pour tenir 6 mois avec environ 2500 mAh, il faut `I_moy` inférieur à environ 0,57 mA.
