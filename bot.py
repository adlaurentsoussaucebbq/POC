"""
Boîte aux lettres connectée - serveur de notification (bot Telegram)
Binôme 14 - ALLOUCHE & RANDRIANARISOA - IoTConso PoC

Rôle : s'abonne aux événements MQTT de la boîte (bal/+/event), tient l'état
(plis en attente, poids, batterie) et porte l'arbre de décision du colis.
L'ESP32 n'attend jamais de réponse : toute décision qui prend du temps est ici.

Lancement :  python bot.py      (configuration dans le fichier .env, voir .env.example)
"""
import asyncio
import json
import logging
import os
import time
import uuid
from datetime import datetime
from pathlib import Path

import paho.mqtt.client as mqtt
from telegram import InlineKeyboardButton, InlineKeyboardMarkup, Update
from telegram.ext import Application, CallbackQueryHandler, CommandHandler, ContextTypes

ICI = Path(__file__).resolve().parent


def charger_env(chemin: Path) -> None:
    """Lit un fichier KEY=VALUE simple (sans dépendance externe)."""
    if not chemin.exists():
        return
    for ligne in chemin.read_text(encoding="utf-8").splitlines():
        ligne = ligne.strip()
        if ligne and not ligne.startswith("#") and "=" in ligne:
            cle, valeur = ligne.split("=", 1)
            os.environ.setdefault(cle.strip(), valeur.strip().strip('"'))


charger_env(ICI / ".env")

TOKEN = os.environ.get("TELEGRAM_TOKEN", "")
DEST_CHAT_ID = int(os.environ.get("DEST_CHAT_ID", "0") or 0)       # le destinataire
VOISIN_CHAT_ID = int(os.environ.get("VOISIN_CHAT_ID", "0") or 0)   # le voisin volontaire
MQTT_HOST = os.environ.get("MQTT_HOST", "localhost")
MQTT_PORT = int(os.environ.get("MQTT_PORT", "1883"))
MQTT_USER = os.environ.get("MQTT_USER", "")
MQTT_PASSWORD = os.environ.get("MQTT_PASSWORD", "")
DELAI_DESTINATAIRE_S = int(os.environ.get("DELAI_DESTINATAIRE_S", "120"))
DELAI_VOISIN_S = int(os.environ.get("DELAI_VOISIN_S", "180"))
ANTI_REBOND_COLIS_S = int(os.environ.get("ANTI_REBOND_COLIS_S", "180"))
SEUIL_BATTERIE_MV = int(os.environ.get("SEUIL_BATTERIE_MV", "3450"))
FICHIER_ETAT = Path(os.environ.get("FICHIER_ETAT", str(ICI / "etat.json")))

logging.basicConfig(format="%(asctime)s %(levelname)s %(message)s", level=logging.INFO)
log = logging.getLogger("bal")

# ---------------------------------------------------------------------------
#  État persistant (survit à un redémarrage du serveur)
# ---------------------------------------------------------------------------
ETAT_DEFAUT = {"plis": 0, "poids_g": 0.0, "pleine": False, "bat_mv": None,
               "derniere_maj": None, "dernier_colis": 0.0, "alerte_batterie": False,
               "historique": []}


def lire_etat() -> dict:
    if FICHIER_ETAT.exists():
        try:
            return {**ETAT_DEFAUT, **json.loads(FICHIER_ETAT.read_text(encoding="utf-8"))}
        except json.JSONDecodeError:
            log.warning("etat.json illisible, repart de zéro")
    return dict(ETAT_DEFAUT)


def ecrire_etat(etat: dict) -> None:
    etat["historique"] = etat["historique"][-200:]       # garde les 200 derniers événements
    FICHIER_ETAT.write_text(json.dumps(etat, indent=2, ensure_ascii=False), encoding="utf-8")


# ---------------------------------------------------------------------------
#  Envoi Telegram et minuteries (isolés pour pouvoir les tester)
# ---------------------------------------------------------------------------
async def envoyer(app: Application, chat_id: int, texte: str, boutons=None, silencieux=False):
    if not chat_id:
        log.warning("chat_id non configuré, message non envoyé : %s", texte)
        return
    clavier = InlineKeyboardMarkup([[InlineKeyboardButton(t, callback_data=d) for t, d in boutons]]) \
        if boutons else None
    await app.bot.send_message(chat_id, texte, reply_markup=clavier, disable_notification=silencieux)


def planifier(app: Application, delai_s: int, callback, data, nom: str):
    app.job_queue.run_once(callback, when=delai_s, data=data, name=nom)


def annuler(app: Application, nom: str):
    for job in app.job_queue.get_jobs_by_name(nom):
        job.schedule_removal()


def heure() -> str:
    return datetime.now().strftime("%H:%M")


# ---------------------------------------------------------------------------
#  Traitement des événements de la boîte
# ---------------------------------------------------------------------------
async def traiter_evenement(app: Application, msg: dict) -> None:
    etat = lire_etat()
    evt = msg.get("event")
    etat["derniere_maj"] = time.time()
    if msg.get("bat_mv"):
        etat["bat_mv"] = msg["bat_mv"]
    etat["historique"].append({"t": time.time(), **msg})
    log.info("événement %s : %s", evt, msg)

    if evt == "courrier":
        etat.update(plis=msg.get("plis", etat["plis"] + 1), poids_g=msg.get("poids_g", 0.0),
                    pleine=bool(msg.get("pleine")))
        texte = f"📬 Nouveau courrier ({heure()}) : {etat['plis']} pli(s) en attente."
        if etat["pleine"]:
            texte += f"\n⚠️ La boîte est bien remplie ({etat['poids_g']:.0f} g)."
        await envoyer(app, DEST_CHAT_ID, texte)

    elif evt == "releve":
        etat.update(plis=0, poids_g=msg.get("poids_g", 0.0), pleine=False)
        await envoyer(app, DEST_CHAT_ID, f"✅ Courrier relevé à {heure()}.", silencieux=True)

    elif evt == "demarrage":
        etat.update(plis=0, poids_g=0.0, pleine=False)
        await envoyer(app, DEST_CHAT_ID, "🔌 Boîte (re)démarrée : balance tarée, compteur à zéro.",
                      silencieux=True)

    elif evt == "colis":
        maintenant = time.time()
        if maintenant - etat["dernier_colis"] < ANTI_REBOND_COLIS_S:
            log.info("appui colis ignoré côté serveur (anti-rebond)")
        else:
            etat["dernier_colis"] = maintenant
            await demarrer_colis(app)

    else:
        log.warning("événement inconnu : %s", msg)

    # Alerte batterie une seule fois, réarmée quand la tension remonte (recharge).
    if msg.get("bat_mv"):
        faible = msg["bat_mv"] < SEUIL_BATTERIE_MV
        if faible and not etat.get("alerte_batterie"):
            await envoyer(app, DEST_CHAT_ID, f"🔋 Batterie faible : {msg['bat_mv']} mV, pensez à recharger.",
                          silencieux=True)
        etat["alerte_batterie"] = faible
    ecrire_etat(etat)


# ---------------------------------------------------------------------------
#  Arbre de décision du colis
#     destinataire : "Je descends" -> fin
#                    "Je suis absent" ou pas de réponse -> voisin
#     voisin       : "Je m'en occupe" -> fin, destinataire prévenu
#                    "Indisponible" ou pas de réponse -> destinataire prévenu, livreur repart
# ---------------------------------------------------------------------------
async def demarrer_colis(app: Application) -> None:
    cid = uuid.uuid4().hex[:8]
    app.bot_data.setdefault("colis", {})[cid] = "destinataire"
    await envoyer(app, DEST_CHAT_ID,
                  f"📦 Un livreur attend en bas avec un colis trop gros ({heure()}).\nPouvez-vous descendre ?",
                  boutons=[("Je descends", f"c:{cid}:descends"), ("Je suis absent", f"c:{cid}:absent")])
    planifier(app, DELAI_DESTINATAIRE_S, delai_destinataire, cid, f"dest-{cid}")


async def prevenir_voisin(app: Application, cid: str, raison: str) -> None:
    app.bot_data["colis"][cid] = "voisin"
    await envoyer(app, DEST_CHAT_ID, f"{raison} J'ai prévenu votre voisin.")
    await envoyer(app, VOISIN_CHAT_ID,
                  "📦 Un livreur attend en bas avec un colis pour votre voisin du 1er, qui est absent.\n"
                  "Pouvez-vous le récupérer ?",
                  boutons=[("Je m'en occupe", f"v:{cid}:ok"), ("Indisponible", f"v:{cid}:non")])
    planifier(app, DELAI_VOISIN_S, delai_voisin, cid, f"voisin-{cid}")


async def personne_disponible(app: Application, cid: str, raison: str) -> None:
    app.bot_data["colis"][cid] = "termine"
    await envoyer(app, DEST_CHAT_ID, f"{raison} Personne n'a pu récupérer le colis : "
                                     "le livreur laissera sans doute un avis de passage.")


async def delai_destinataire(context: ContextTypes.DEFAULT_TYPE) -> None:
    cid = context.job.data
    if context.application.bot_data.get("colis", {}).get(cid) == "destinataire":
        await prevenir_voisin(context.application, cid, "⏱️ Pas de réponse.")


async def delai_voisin(context: ContextTypes.DEFAULT_TYPE) -> None:
    cid = context.job.data
    if context.application.bot_data.get("colis", {}).get(cid) == "voisin":
        await personne_disponible(context.application, cid, "⏱️ Le voisin n'a pas répondu.")


async def sur_bouton(update: Update, context: ContextTypes.DEFAULT_TYPE) -> None:
    requete = update.callback_query
    await requete.answer()
    app = context.application
    try:
        qui, cid, choix = requete.data.split(":")
    except ValueError:
        return
    statut = app.bot_data.get("colis", {}).get(cid)
    chat = requete.message.chat_id

    if qui == "c" and chat == DEST_CHAT_ID and statut == "destinataire":
        annuler(app, f"dest-{cid}")
        if choix == "descends":
            app.bot_data["colis"][cid] = "termine"
            await requete.edit_message_text("📦 Colis : vous descendez le chercher. 👍")
        else:
            await requete.edit_message_text("📦 Colis : vous êtes absent.")
            await prevenir_voisin(app, cid, "D'accord.")

    elif qui == "v" and chat == VOISIN_CHAT_ID and statut == "voisin":
        annuler(app, f"voisin-{cid}")
        if choix == "ok":
            app.bot_data["colis"][cid] = "termine"
            await requete.edit_message_text("📦 Merci, vous récupérez le colis. 🙏")
            await envoyer(app, DEST_CHAT_ID, "🙌 Votre voisin récupère votre colis.")
        else:
            await requete.edit_message_text("📦 Pas de souci, merci quand même.")
            await personne_disponible(app, cid, "Le voisin est indisponible.")
    else:
        await requete.edit_message_text("Cette demande n'est plus d'actualité.")


# ---------------------------------------------------------------------------
#  Commandes : l'« appli » côté utilisateur
# ---------------------------------------------------------------------------
async def cmd_start(update: Update, context: ContextTypes.DEFAULT_TYPE) -> None:
    await update.message.reply_text(
        "Bot de la boîte aux lettres connectée.\n"
        f"Votre chat_id est {update.effective_chat.id} : mettez-le dans .env "
        "(DEST_CHAT_ID pour le destinataire, VOISIN_CHAT_ID pour le voisin).\n"
        "/etat pour savoir s'il y a du courrier.")


async def cmd_etat(update: Update, context: ContextTypes.DEFAULT_TYPE) -> None:
    etat = lire_etat()
    if etat["plis"]:
        texte = f"📬 {etat['plis']} pli(s) en attente ({etat['poids_g']:.0f} g)."
    else:
        texte = "📭 Pas de courrier : inutile de vous arrêter au rez-de-chaussée."
    if etat["derniere_maj"]:
        texte += f"\nDernier signal de la boîte : {datetime.fromtimestamp(etat['derniere_maj']):%d/%m %H:%M}."
    if etat["bat_mv"]:
        texte += f"\nBatterie : {etat['bat_mv']} mV."
    await update.message.reply_text(texte)


# ---------------------------------------------------------------------------
#  Pont MQTT (thread paho) -> boucle asyncio du bot
# ---------------------------------------------------------------------------
async def demarrer_mqtt(app: Application) -> None:
    boucle = asyncio.get_running_loop()
    client = mqtt.Client(mqtt.CallbackAPIVersion.VERSION2, client_id="bal-serveur")
    if MQTT_USER:
        client.username_pw_set(MQTT_USER, MQTT_PASSWORD)

    def sur_connexion(c, userdata, flags, reason_code, properties):
        log.info("MQTT connecté (%s)", reason_code)
        c.subscribe("bal/+/event")

    def sur_message(c, userdata, message):
        try:
            data = json.loads(message.payload.decode("utf-8"))
        except (UnicodeDecodeError, json.JSONDecodeError):
            log.warning("message MQTT non JSON ignoré : %r", message.payload)
            return
        asyncio.run_coroutine_threadsafe(traiter_evenement(app, data), boucle)

    client.on_connect = sur_connexion
    client.on_message = sur_message
    client.connect_async(MQTT_HOST, MQTT_PORT)     # se reconnecte tout seul si le broker tombe
    client.loop_start()
    app.bot_data["mqtt"] = client


async def arreter_mqtt(app: Application) -> None:
    client = app.bot_data.get("mqtt")
    if client:
        client.loop_stop()
        client.disconnect()


def main() -> None:
    if not TOKEN:
        raise SystemExit("TELEGRAM_TOKEN manquant : copiez .env.example en .env et remplissez-le.")
    app = (Application.builder().token(TOKEN)
           .post_init(demarrer_mqtt).post_shutdown(arreter_mqtt).build())
    app.add_handler(CommandHandler("start", cmd_start))
    app.add_handler(CommandHandler("etat", cmd_etat))
    app.add_handler(CallbackQueryHandler(sur_bouton))
    app.run_polling()


if __name__ == "__main__":
    main()
