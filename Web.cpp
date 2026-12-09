#include <WiFi.h>
#include <WebServer.h>
#include <LittleFS.h>
#include <Update.h>
#include <esp_task_wdt.h>
#include "Log.h"
#include "mbedtls/md.h"
#include "ConfigSettings.h"
#include "ConfigFile.h"
#include "Utils.h"
#include "SSDP.h"
#include "Somfy.h"
#include "WResp.h"
#include "Web.h"
#include "MQTT.h"
#include "GitOTA.h"
#include "Network.h"

extern ConfigSettings settings;
extern SSDPClass SSDP;
extern rebootDelay_t rebootDelay;
extern SomfyShadeController somfy;
extern Web webServer;
extern MQTTClass mqtt;
extern GitUpdater git;
extern Network net;

//#define WEB_MAX_RESPONSE 34768
#define WEB_MAX_RESPONSE 4096
static char g_content[WEB_MAX_RESPONSE];


// General responses
static const char _response_404[] = "404: Service Not Found";


// Encodings
static const char _encoding_text[] = "text/plain";
static const char _encoding_html[] = "text/html";
static const char _encoding_json[] = "application/json";

WebServer apiServer(8081);
WebServer server(80);
void Web::startup() {
  LOG_DLN("Launching web server...");
}
void Web::loop() {
  // Chaque serveur peut attendre jusqu'à HTTP_MAX_POST_WAIT (5 s) un client lent : sans remise à zéro
  // entre les deux, leurs attentes cumulées dépassaient le watchdog de 7 s.
  server.handleClient();
  esp_task_wdt_reset();
  apiServer.handleClient();
  yield();
}
void Web::sendCacheHeaders(uint32_t seconds) {
  char buff[64];
  snprintf(buff, sizeof(buff), "public, max-age=%lu, immutable", (unsigned long)seconds);
  server.sendHeader(F("Cache-Control"), buff);
}
// Ressources statiques : version compressée (.gz, produite par la CI) servie quand elle existe
// (WebServer ajoute Content-Encoding: gzip d'après l'extension), ETag dérivé de la version du
// firmware pour répondre 304 aux navigateurs qui ont déjà le fichier.
void Web::handleStaticFile(WebServer &server, const char *filename, const char *encoding, uint32_t cacheSeconds) {
  char etag[24];
  snprintf(etag, sizeof(etag), "\"%s\"", FW_VERSION);
  if(server.hasHeader("If-None-Match") && server.header("If-None-Match").equals(etag)) {
    server.send(304, encoding, "");
    return;
  }
  server.sendHeader(F("ETag"), etag);
  if(cacheSeconds > 0) this->sendCacheHeaders(cacheSeconds);
  else server.sendHeader(F("Cache-Control"), F("no-cache"));
  String gz = String(filename) + ".gz";
  if(LittleFS.exists(gz)) this->handleStreamFile(server, gz.c_str(), encoding);
  else this->handleStreamFile(server, filename, encoding);
}
void Web::end() {
  //server.end();
}
// Réponse d'erreur JSON uniforme : {"status":"ERROR","desc":"..."} avec un vrai code HTTP.
static void sendError(WebServer &server, int code, const char *desc) {
  snprintf(g_content, sizeof(g_content), "{\"status\":\"ERROR\",\"desc\":\"%s\"}", desc);
  server.send(code, _encoding_json, g_content);
}
// Argument entier de la requête, ou bad s'il n'est pas un nombre compris entre lo et hi : un atoi rangé
// directement dans un uint8_t repliait 257 sur 1 et agissait sur un autre volet.
static int argInt(WebServer &server, const char *name, int lo, int hi, int bad) {
  String s = server.arg(name);
  char *end;
  long v = strtol(s.c_str(), &end, 10);
  return (end == s.c_str() || v < lo || v > hi) ? bad : (int)v;
}
void Web::handleDeserializationError(WebServer &server, DeserializationError &err) {
    switch (err.code()) {
    case DeserializationError::NoMemory:
      sendError(server, 500, "Out of memory parsing JSON");
      break;
    case DeserializationError::InvalidInput:
    default:
      sendError(server, 400, "Invalid JSON payload");
      break;
    }
}
#define LOGIN_MAX_FAILURES 5
#define STATIC_CACHE_SECONDS 604800UL // 7 jours : les URL des ressources portent la version (?v=), l'ETag couvre le reste.
#define LOGIN_LOCK_MS 60000UL
#define LOGIN_SLOTS 4
struct login_attempts_t {
  uint32_t ip;
  uint8_t failures;
  uint32_t lastFailure;
};
static login_attempts_t loginAttempts[LOGIN_SLOTS];
static bool constantTimeEquals(const char *a, const char *b) {
  size_t la = strlen(a), lb = strlen(b);
  uint8_t diff = (uint8_t)(la != lb);
  for(size_t i = 0; i < la && i < lb; i++) diff |= (uint8_t)(a[i] ^ b[i]);
  return diff == 0;
}
// Une requête émise par un navigateur porte un en-tête Origin : il doit désigner l'hôte de
// l'appareil, sinon il s'agit d'une page tierce qui tente de piloter le boîtier (CSRF).
bool Web::isOriginAllowed(WebServer &server) {
  if(!server.hasHeader("Origin")) return true;
  String origin = server.header("Origin");
  int ndx = origin.indexOf("://");
  if(ndx < 0) return false;
  origin = origin.substring(ndx + 3);
  String host = server.hostHeader();
  return origin.length() > 0 && origin.equalsIgnoreCase(host);
}
// Vérifie un jeton d'API pour l'adresse du client (utilisé par HTTP et par le WebSocket).
bool Web::isTokenValid(IPAddress ip, const char *token, bool cfg) {
  if(settings.Security.type == security_types::None) return true;
  if(!cfg && (settings.Security.permissions & static_cast<uint8_t>(security_permissions::ConfigOnly)) == static_cast<uint8_t>(security_permissions::ConfigOnly)) return true;
  if(!token || strlen(token) == 0) return false;
  char expected[65];
  memset(expected, 0x00, sizeof(expected));
  this->createAPIToken(ip, expected);
  return constantTimeEquals(expected, token);
}
bool Web::hasValidToken(WebServer &server, bool cfg) {
  if(!this->isOriginAllowed(server)) return false;
  return this->isTokenValid(server.client().remoteIP(), server.hasHeader("apikey") ? server.header("apikey").c_str() : "", cfg);
}
bool Web::isAuthenticated(WebServer &server, bool cfg) {
  if(this->hasValidToken(server, cfg)) return true;
  sendError(server, 401, "Unauthorized");
  return false;
}
bool Web::createAPIPinToken(const IPAddress ipAddress, const char *pin, char *token) {
  return this->createAPIToken((String(pin) + ":" + ipAddress.toString()).c_str(), token);
}
bool Web::createAPIPasswordToken(const IPAddress ipAddress, const char *username, const char *password, char *token) {
  return this->createAPIToken((String(username) + ":" + String(password) + ":" + ipAddress.toString()).c_str(), token);
}
bool Web::createAPIToken(const char *payload, char *token) {
    byte hmacResult[32];
    const mbedtls_md_info_t *info = mbedtls_md_info_from_type(MBEDTLS_MD_SHA256);
    token[0] = '\0';
    const char *key = strlen(settings.Security.secret) > 0 ? settings.Security.secret : settings.serverId;
    if(mbedtls_md_hmac(info, (const unsigned char *)key, strlen(key), (const unsigned char *)payload, strlen(payload), hmacResult) != 0) return false;
    for(size_t i = 0; i < sizeof(hmacResult); i++) snprintf(&token[i * 2], 3, "%02x", hmacResult[i]);
    return true;
}
bool Web::createAPIToken(const IPAddress ipAddress, char *token) {
    String payload;
    if(settings.Security.type == security_types::Password) createAPIPasswordToken(ipAddress, settings.Security.username, settings.Security.password, token);
    else if(settings.Security.type == security_types::PinEntry) createAPIPinToken(ipAddress, settings.Security.pin, token);
    else createAPIToken(ipAddress.toString().c_str(), token);
    return true;
}
// Intégrité des fichiers flashés par l'interface : le client envoie le SHA-256 du fichier dans le
// champ "sha256" du formulaire (avant le fichier) et l'image n'est activée que s'il correspond.
void Web::beginUploadDigest() {
  mbedtls_sha256_init(&this->uploadDigest);
  mbedtls_sha256_starts_ret(&this->uploadDigest, 0);
}
void Web::updateUploadDigest(const uint8_t *buf, size_t len) { mbedtls_sha256_update_ret(&this->uploadDigest, buf, len); }
bool Web::verifyUploadDigest(WebServer &server) {
  uint8_t digest[32];
  char hex[65];
  mbedtls_sha256_finish_ret(&this->uploadDigest, digest);
  mbedtls_sha256_free(&this->uploadDigest);
  for(size_t i = 0; i < sizeof(digest); i++) snprintf(&hex[i * 2], 3, "%02x", digest[i]);
  if(!server.hasArg("sha256")) {
    LOG_ELN("No sha256 supplied with upload, skipping integrity check");
    return true;
  }
  String expected = server.arg("sha256");
  expected.toLowerCase();
  if(expected.compareTo(hex) == 0) return true;
  LOG_EF("Upload integrity check failed: expected %s got %s\n", expected.c_str(), hex);
  return false;
}
// Une seule opération de flashage à la fois : refuse si une mise à jour (OTA GitHub ou upload) est en cours.
bool Web::beginFlashUpload(WebServer &server, int partition) {
  this->uploadSuccess = false;
  this->uploadRejected = false;
  this->uploadAuthorized = this->hasValidToken(server, true);
  if(!this->uploadAuthorized) return false;
  if(Update.isRunning() || git.status == GIT_UPDATING || git.status == GIT_AWAITING_UPDATE) {
    this->uploadRejected = true;
    this->uploadAuthorized = false;
    return false;
  }
  if(!Update.begin(UPDATE_SIZE_UNKNOWN, partition)) {
    Update.printError(Serial);
    this->uploadAuthorized = false;
    return false;
  }
  if(partition == U_SPIFFS) {
    // Comme pour l'OTA GitHub : pas d'accès au système de fichiers par une instance montée dont les
    // caches ne reflètent plus la partition en cours d'écrasement.
    git.lockFS = true;
    unmountForFilesystemUpdate();
  }
  somfy.transceiver.end(); // Shut down the radio so we do not get any interrupts during this process.
  mqtt.end();
  this->beginUploadDigest();
  return true;
}
// Échec ou abandon d'un flashage : seul le succès redémarre l'appareil, la radio et MQTT arrêtés par
// beginFlashUpload repartent donc ici. Les morceaux suivants de l'upload sont ignorés.
void Web::abortFlashUpload() {
  Update.abort();
  this->uploadAuthorized = false;
  if(somfy.transceiver.config.radioInit) somfy.transceiver.enableReceive();
  mqtt.begin();
}
// Fin de l'écriture de l'image LittleFS, réussie ou non : le système de fichiers est remonté (reformaté
// s'il est illisible) avant de régénérer shades.cfg depuis l'état en mémoire.
void Web::endFilesystemUpload() {
  if(git.lockFS) {
    remountAfterFilesystemUpdate();
    git.lockFS = false;
  }
  somfy.commit();
}
// Résultat du téléversement qui vient de se terminer, lu une seule fois par le gestionnaire final :
// les indicateurs sont partagés par toutes les routes d'upload et un succès périmé ne doit pas valoir
// pour une requête suivante sans fichier (réponse 200 et redémarrage sans rien avoir flashé).
static bool takeUploadResult(bool *rejected = nullptr) {
  bool ok = webServer.uploadSuccess;
  if(rejected) *rejected = webServer.uploadRejected;
  webServer.uploadSuccess = webServer.uploadRejected = webServer.uploadAuthorized = false;
  return ok;
}
// Ajoute un morceau téléversé à /shades.tmp. Une écriture incomplète (système de fichiers plein)
// abandonne le transfert : le fichier tronqué est supprimé et les morceaux suivants ignorés.
static void appendShadesTmp(HTTPUpload &upload) {
  File fup = LittleFS.open("/shades.tmp", "a");
  size_t written = fup ? fup.write(upload.buf, upload.currentSize) : 0;
  fup.close();
  if(written != upload.currentSize) {
    LOG_ELN("Error writing /shades.tmp");
    LittleFS.remove("/shades.tmp");
    webServer.uploadAuthorized = false;
  }
}
void Web::handleLogin(WebServer &server) {
    StaticJsonDocument<256> doc;
    JsonObject obj = doc.to<JsonObject>();
    char token[65];
    memset(&token, 0x00, sizeof(token));
    this->createAPIToken(server.client().remoteIP(), token);
    obj["type"] = static_cast<uint8_t>(settings.Security.type);
    if(settings.Security.type == security_types::None) {
      obj["apiKey"] = token;
      obj["msg"] = "Success";
      obj["success"] = true;
      serializeJson(doc, g_content);
      server.send(200, _encoding_json, g_content);
      return;
    }
    // Limitation des tentatives par adresse : après LOGIN_MAX_FAILURES échecs, /login est verrouillé
    // LOGIN_LOCK_MS pour cette adresse seulement, un tiers ne peut donc plus bloquer tout le monde.
    // Une entrée est libérée LOGIN_LOCK_MS après son dernier échec ; si toutes sont occupées, la
    // tentative est refusée plutôt que d'effacer le compteur d'une autre adresse.
    uint32_t ip = (uint32_t)server.client().remoteIP();
    login_attempts_t *la = nullptr;
    for(uint8_t i = 0; i < LOGIN_SLOTS; i++) {
      login_attempts_t *a = &loginAttempts[i];
      if(a->failures && elapsed(a->lastFailure, LOGIN_LOCK_MS)) a->failures = 0;
      if(a->failures == 0) { if(!la) la = a; }
      else if(a->ip == ip) { la = a; break; }
    }
    if(!la || la->failures >= LOGIN_MAX_FAILURES) {
      obj["success"] = false;
      obj["msg"] = "Too many failed attempts, try again later";
      serializeJson(doc, g_content);
      server.send(429, _encoding_json, g_content);
      return;
    }
    la->ip = ip;
    char username[33] = "";
    char password[33] = "";
    char pin[33] = ""; // plus grand que le PIN : une saisie trop longue est refusée, pas tronquée
    memset(username, 0x00, sizeof(username));
    memset(password, 0x00, sizeof(password));
    memset(pin, 0x00, sizeof(pin));
    if(server.hasArg("plain")) {
      DynamicJsonDocument docin(512);
      DeserializationError err = deserializeJson(docin, server.arg("plain"));
      if (err) {
        this->handleDeserializationError(server, err);
        return;
      }
      else {
          JsonObject objin = docin.as<JsonObject>();
          // « | "" » : une valeur absente ou qui n'est pas une chaîne (nombre, booléen, objet) donne "",
          // jamais un pointeur nul passé à strlcpy.
          strlcpy(username, objin["username"] | "", sizeof(username));
          strlcpy(password, objin["password"] | "", sizeof(password));
          strlcpy(pin, objin["pin"] | "", sizeof(pin));
      }
    }
    else {
      if(server.hasArg("username")) strlcpy(username, server.arg("username").c_str(), sizeof(username));
      if(server.hasArg("password")) strlcpy(password, server.arg("password").c_str(), sizeof(password));
      if(server.hasArg("pin")) strlcpy(pin, server.arg("pin").c_str(), sizeof(pin));
    }
    // At this point we should have all the data we need to login.
    if(settings.Security.type == security_types::PinEntry) {
      if(strlen(pin) == 0 || !constantTimeEquals(pin, settings.Security.pin)) {
        obj["success"] = false;
        obj["msg"] = "Invalid Pin Entry";
      }
      else {
        obj["success"] = true;
        obj["msg"] = "Login successful";
        obj["apiKey"] = token;
      }
    }
    else if(settings.Security.type == security_types::Password) {
      if(strlen(username) == 0 || strlen(password) == 0 || !constantTimeEquals(username, settings.Security.username) || !constantTimeEquals(password, settings.Security.password)) {
        obj["success"] = false;
        obj["msg"] = "Invalid username or password";
      }
      else {
        obj["success"] = true;
        obj["msg"] = "Login successful";
        obj["apiKey"] = token;
      }
    }
    if(obj["success"].as<bool>()) la->failures = 0;
    else {
      la->failures++;
      la->lastFailure = millis();
    }
    serializeJson(doc, g_content);
    server.send(200, _encoding_json, g_content);
    return;
}
void Web::handleStreamFile(WebServer &server, const char *filename, const char *encoding) {
  if(git.lockFS) {
    sendError(server, 409, "Filesystem update in progress");
    return;
  }
  esp_task_wdt_reset();
  // Load the index html page from the data directory.
  LOG_D("Loading file ");
  LOG_DLN(filename);
  File file = LittleFS.open(filename, "r");
  if (!file) {
    LOG_E("Error opening");
    LOG_ELN(filename);
    server.send(500, _encoding_text, "Error opening file");
    return;
  }
  esp_task_wdt_delete(NULL);
  server.streamFile(file, encoding);
  file.close();
  esp_task_wdt_add(NULL);
  esp_task_wdt_reset();
}
void Web::handleController(WebServer &server) {
  if(!this->isAuthenticated(server, false)) return;
  HTTPMethod method = server.method();
  settings.printAvailHeap();
  if (method == HTTP_POST || method == HTTP_GET) {
    JsonResponse resp;
    resp.beginResponse(&server, g_content, sizeof(g_content));
    resp.beginObject();
    resp.addElem("maxRooms", (uint8_t)SOMFY_MAX_ROOMS);
    resp.addElem("maxShades", (uint8_t)SOMFY_MAX_SHADES);
    resp.addElem("maxGroups", (uint8_t)SOMFY_MAX_GROUPS);
    resp.addElem("maxGroupedShades", (uint8_t)SOMFY_MAX_GROUPED_SHADES);
    resp.addElem("maxLinkedRemotes", (uint8_t)SOMFY_MAX_LINKED_REMOTES);
    resp.addElem("startingAddress", (uint32_t)somfy.startingAddress);
    resp.beginObject("transceiver");
    somfy.transceiver.toJSON(resp);
    resp.endObject();
    resp.beginObject("version");
    git.toJSON(resp);
    resp.endObject();
    // Route appelée sans clé par l'intégration Home Assistant (port 8081) : on garde volets, groupes et
    // pièces, mais un client non authentifié ne reçoit pas les codes tournants.
    SomfyRemote::hideRollingCodes = !this->hasValidToken(server, false);
    resp.beginArray("rooms");
    somfy.toJSONRooms(resp);
    resp.endArray();
    resp.beginArray("shades");
    somfy.toJSONShades(resp);
    resp.endArray();
    resp.beginArray("groups");
    somfy.toJSONGroups(resp);
    resp.endArray();
    resp.beginArray("repeaters");
    somfy.toJSONRepeaters(resp);
    resp.endArray();
    resp.endObject();
    resp.endResponse();
  }
  else server.send(404, _encoding_text, _response_404);
}
void Web::handleLoginContext(WebServer &server) {
    JsonResponse resp;
    resp.beginResponse(&server, g_content, sizeof(g_content));
    resp.beginObject();
    resp.addElem("type", static_cast<uint8_t>(settings.Security.type));
    resp.addElem("permissions", settings.Security.permissions);
    resp.addElem("serverId", settings.serverId);
    resp.addElem("version", settings.fwVersion.name);
    resp.addElem("model", "ESPSomfyRTS");
    resp.addElem("hostname", settings.hostname);
    resp.endObject();
    resp.endResponse();
}
void Web::handleGetRepeaters(WebServer &server) {
  if(!this->isAuthenticated(server, false)) return;
    HTTPMethod method = server.method();
    if (method == HTTP_POST || method == HTTP_GET) {
      JsonResponse resp;
      resp.beginResponse(&server, g_content, sizeof(g_content));
      resp.beginArray();
      somfy.toJSONRepeaters(resp);
      resp.endArray();
      resp.endResponse();
    }
    else server.send(404, _encoding_text, _response_404);
}
void Web::handleGetRooms(WebServer &server) {
  if(!this->isAuthenticated(server, false)) return;
    HTTPMethod method = server.method();
    if (method == HTTP_POST || method == HTTP_GET) {
      JsonResponse resp;
      resp.beginResponse(&server, g_content, sizeof(g_content));
      resp.beginArray();
      somfy.toJSONRooms(resp);
      resp.endArray();
      resp.endResponse();
    }
    else server.send(404, _encoding_text, _response_404);
}
void Web::handleGetShades(WebServer &server) {
  if(!this->isAuthenticated(server, false)) return;
    HTTPMethod method = server.method();
    if (method == HTTP_POST || method == HTTP_GET) {
      JsonResponse resp;
      resp.beginResponse(&server, g_content, sizeof(g_content));
      resp.beginArray();
      somfy.toJSONShades(resp);
      resp.endArray();
      resp.endResponse();
    }
    else server.send(404, _encoding_text, _response_404);
}
void Web::handleGetGroups(WebServer &server) {
  if(!this->isAuthenticated(server, false)) return;
    HTTPMethod method = server.method();
    if (method == HTTP_POST || method == HTTP_GET) {
      JsonResponse resp;
      resp.beginResponse(&server, g_content, sizeof(g_content));
      resp.beginArray();
      somfy.toJSONGroups(resp);
      resp.endArray();
      resp.endResponse();
    }
    else server.send(404, _encoding_text, _response_404);
}
void Web::handleShadeCommand(WebServer& server) {
  if(!this->isAuthenticated(server, false)) return;
  HTTPMethod method = server.method();
  uint8_t shadeId = 255;
  int target = -1;
  uint8_t stepSize = 0;
  int8_t repeat = -1;
  somfy_commands command = somfy_commands::My;
  if (method == HTTP_GET || method == HTTP_PUT || method == HTTP_POST) {
    if (server.hasArg("shadeId")) {
      shadeId = argInt(server, "shadeId", 0, 255, 255);
      if (server.hasArg("command")) command = translateSomfyCommand(server.arg("command"));
      else if (server.hasArg("target")) target = argInt(server, "target", 0, 100, 101);
      if (server.hasArg("repeat")) repeat = argInt(server, "repeat", 0, 127, -1);
      if(server.hasArg("stepSize")) stepSize = argInt(server, "stepSize", 0, 255, 0);
    }
    else if (server.hasArg("plain")) {
      LOG_DLN("Sending Shade Command");
      DynamicJsonDocument doc(512);
      DeserializationError err = deserializeJson(doc, server.arg("plain"));
      if (err) {
        this->handleDeserializationError(server, err);
        return;
      }
      else {
        JsonObject obj = doc.as<JsonObject>();
        if (obj.containsKey("shadeId")) shadeId = obj["shadeId"];
        else { sendError(server, 400, "No shade id was supplied."); return; }
        if (obj.containsKey("command")) {
            String scmd = obj["command"];
            command = translateSomfyCommand(scmd);
        }
        else if (obj.containsKey("target")) {
            target = obj["target"].as<int>();
        }
        if (obj.containsKey("repeat")) repeat = obj["repeat"].as<uint8_t>();
        if(obj.containsKey("stepSize")) stepSize = obj["stepSize"].as<uint8_t>();
      }
    }
    else { sendError(server, 400, "No shade object supplied."); return; }
    if(target > 100) { sendError(server, 400, "target must be between 0 and 100"); return; }
    SomfyShade* shade = somfy.getShadeById(shadeId);
    if (shade) {
      LOG_D("Received:");
      LOG_DLN(server.arg("plain"));
      // Send the command to the shade.
      if (target >= 0 && target <= 100)
          shade->moveToTarget(shade->transformPosition(target));
      else
          shade->sendCommand(command, repeat > 0 ? repeat : shade->repeats, stepSize);
      JsonResponse resp;
      resp.beginResponse(&server, g_content, sizeof(g_content));
      resp.beginObject();
      shade->toJSONRef(resp);
      resp.endObject();
      resp.endResponse();
    }
    else {
        sendError(server, 404, "Shade with the specified id not found.");
    }
  }
  else
    sendError(server, 405, "Invalid Http method");
}
void Web::handleRepeatCommand(WebServer& server) {
  if(!this->isAuthenticated(server, false)) return;
  HTTPMethod method = server.method();
  uint8_t shadeId = 255;
  uint8_t groupId = 255;
  uint8_t stepSize = 0;
  int8_t repeat = -1;
  somfy_commands command = somfy_commands::My;
  if (method == HTTP_GET || method == HTTP_PUT || method == HTTP_POST) {
    if(server.hasArg("shadeId")) shadeId = argInt(server, "shadeId", 0, 255, 255);
    else if(server.hasArg("groupId")) groupId = argInt(server, "groupId", 0, 255, 255);
    if(server.hasArg("command")) command = translateSomfyCommand(server.arg("command"));
    if(server.hasArg("repeat")) repeat = argInt(server, "repeat", 0, 127, -1);
    if(server.hasArg("stepSize")) stepSize = argInt(server, "stepSize", 0, 255, 0);
    if(shadeId == 255 && groupId == 255 && server.hasArg("plain")) {
      DynamicJsonDocument doc(512);
      DeserializationError err = deserializeJson(doc, server.arg("plain"));
      if (err) {
        this->handleDeserializationError(server, err);
        return;
      }
      else {
        JsonObject obj = doc.as<JsonObject>();
        if (obj.containsKey("shadeId")) shadeId = obj["shadeId"];
        if(obj.containsKey("groupId")) groupId = obj["groupId"];
        if(obj.containsKey("stepSize")) stepSize = obj["stepSize"];
        if (obj.containsKey("command")) {
            String scmd = obj["command"];
            command = translateSomfyCommand(scmd);
        }
        if (obj.containsKey("repeat")) repeat = obj["repeat"].as<uint8_t>();
      }
    }
    //DynamicJsonDocument sdoc(512);
    //JsonObject sobj = sdoc.to<JsonObject>();
    if(shadeId != 255) {
      SomfyShade *shade = somfy.getShadeById(shadeId);
      if(!shade) {
        sendError(server, 500, "Shade reference could not be found.");
        return;        
      }
      if(shade->shadeType == shade_types::garage1 && command == somfy_commands::Prog) command = somfy_commands::Toggle;
      if(!shade->isLastCommand(command)) {
        // We are going to send this as a new command.
        shade->sendCommand(command, repeat >= 0 ? repeat : shade->repeats, stepSize);
      }
      else {
        shade->repeatFrame(repeat >= 0 ? repeat : shade->repeats);
      }
      JsonResponse resp;
      resp.beginResponse(&server, g_content, sizeof(g_content));
      resp.beginArray();
      shade->toJSONRef(resp);
      resp.endArray();
      resp.endResponse();
    }
    else if(groupId != 255) {
      SomfyGroup * group = somfy.getGroupById(groupId);
      if(!group) {
        sendError(server, 500, "Group reference could not be found.");
        return;        
      }
      if(!group->isLastCommand(command)) {
        // We are going to send this as a new command.
        group->sendCommand(command, repeat >= 0 ? repeat : group->repeats, stepSize);
      }
      else
        group->repeatFrame(repeat >= 0 ? repeat : group->repeats);
      JsonResponse resp;
      resp.beginResponse(&server, g_content, sizeof(g_content));
      resp.beginObject();
      group->toJSONRef(resp);
      resp.endObject();
      resp.endResponse();
        
      //group->toJSON(sobj);
      //serializeJson(sdoc, g_content);
      //server.send(200, _encoding_json, g_content);
    }
    else sendError(server, 400, "No shade or group id was supplied.");
  }
  else {
    sendError(server, 405, "Invalid Http method");
  }
}
void Web::handleGroupCommand(WebServer &server) {
  if(!this->isAuthenticated(server, false)) return;
  HTTPMethod method = server.method();
  uint8_t groupId = 255;
  uint8_t stepSize = 0;
  int8_t repeat = -1;
  somfy_commands command = somfy_commands::My;
  if (method == HTTP_GET || method == HTTP_PUT || method == HTTP_POST) {
    if (server.hasArg("groupId")) {
      groupId = argInt(server, "groupId", 0, 255, 255);
      if (server.hasArg("command")) command = translateSomfyCommand(server.arg("command"));
      if(server.hasArg("repeat")) repeat = argInt(server, "repeat", 0, 127, -1);
      if(server.hasArg("stepSize")) stepSize = argInt(server, "stepSize", 0, 255, 0);
    }
    else if (server.hasArg("plain")) {
      LOG_DLN("Sending Group Command");
      DynamicJsonDocument doc(256);
      DeserializationError err = deserializeJson(doc, server.arg("plain"));
      if (err) {
        this->handleDeserializationError(server, err);
        return;
      }
      else {
        JsonObject obj = doc.as<JsonObject>();
        if (obj.containsKey("groupId")) groupId = obj["groupId"];
        else {
          sendError(server, 400, "No group id was supplied.");
          return;
        }
        if (obj.containsKey("command")) {
          String scmd = obj["command"];
          command = translateSomfyCommand(scmd);
        }
        if(obj.containsKey("repeat")) repeat = obj["repeat"].as<uint8_t>();
        if(obj.containsKey("stepSize")) stepSize = obj["stepSize"].as<uint8_t>();
      }
    }
    else { sendError(server, 400, "No group object supplied."); return; }
    SomfyGroup * group = somfy.getGroupById(groupId);
    if (group) {
      LOG_D("Received:");
      LOG_DLN(server.arg("plain"));
      // Send the command to the group.
      group->sendCommand(command, repeat >= 0 ? repeat : group->repeats, stepSize);
      JsonResponse resp;
      resp.beginResponse(&server, g_content, sizeof(g_content));
      resp.beginObject();
      group->toJSONRef(resp);
      resp.endObject();
      resp.endResponse();
    }
    else {
      sendError(server, 404, "Group with the specified id not found.");
    }
  }
  else
    sendError(server, 405, "Invalid Http method");
}
void Web::handleTiltCommand(WebServer &server) {
  if(!this->isAuthenticated(server, false)) return;
  HTTPMethod method = server.method();
  uint8_t shadeId = 255;
  int target = -1;
  somfy_commands command = somfy_commands::My;
  if (method == HTTP_GET || method == HTTP_PUT || method == HTTP_POST) {
    if (server.hasArg("shadeId")) {
      shadeId = argInt(server, "shadeId", 0, 255, 255);
      if (server.hasArg("command")) command = translateSomfyCommand(server.arg("command"));
      else if(server.hasArg("target")) target = argInt(server, "target", 0, 100, 101);
    }
    else if (server.hasArg("plain")) {
      LOG_DLN("Sending Shade Tilt Command");
      DynamicJsonDocument doc(256);
      DeserializationError err = deserializeJson(doc, server.arg("plain"));
      if (err) {
        this->handleDeserializationError(server, err);
        return;
      }
      else {
        JsonObject obj = doc.as<JsonObject>();
        if (obj.containsKey("shadeId")) shadeId = obj["shadeId"];
        else { sendError(server, 400, "No shade id was supplied."); return; }
        if (obj.containsKey("command")) {
          String scmd = obj["command"];
          command = translateSomfyCommand(scmd);
        }
        else if(obj.containsKey("target")) {
          target = obj["target"].as<int>();
        }
      }
    }
    else { sendError(server, 400, "No shade object supplied."); return; }
    if(target > 100) { sendError(server, 400, "target must be between 0 and 100"); return; }
    SomfyShade* shade = somfy.getShadeById(shadeId);
    if (shade) {
      LOG_D("Received:");
      LOG_DLN(server.arg("plain"));
      // Send the command to the shade.
      if(target <= 100)
        shade->moveToTiltTarget(shade->transformPosition(target));
      else
        shade->sendTiltCommand(command);
      JsonResponse resp;
      resp.beginResponse(&server, g_content, sizeof(g_content));
      resp.beginObject();
      shade->toJSONRef(resp);
      resp.endObject();
      resp.endResponse();
    }
    else {
      sendError(server, 404, "Shade with the specified id not found.");
    }  
  }
  else
    sendError(server, 405, "Invalid Http method");
}
void Web::handleRoom(WebServer &server) {
  if(!this->isAuthenticated(server, server.method() != HTTP_GET)) return;
  HTTPMethod method = server.method();
  if (method == HTTP_GET) {
    if (server.hasArg("roomId")) {
      int roomId = argInt(server, "roomId", 0, 255, 255);
      SomfyRoom* room = somfy.getRoomById(roomId);
      if (room) {
        JsonResponse resp;
        resp.beginResponse(&server, g_content, sizeof(g_content));
        resp.beginObject();
        room->toJSON(resp);
        resp.endObject();
        resp.endResponse();
      }
      else sendError(server, 404, "Room Id not found.");
    }
    else {
      sendError(server, 400, "You must supply a valid room id.");
    }
  }
  else if (method == HTTP_PUT || method == HTTP_POST) {
    // We are updating an existing room.
    if (server.hasArg("plain")) {
      LOG_DLN("Updating a room");
      DynamicJsonDocument doc(512);
      DeserializationError err = deserializeJson(doc, server.arg("plain"));
      if (err) {
        this->handleDeserializationError(server, err);
        return;
      }
      else {
        JsonObject obj = doc.as<JsonObject>();
        if (obj.containsKey("roomId")) {
          SomfyRoom* room = somfy.getRoomById(obj["roomId"]);
          if (room) {
            uint8_t err = room->fromJSON(obj);
            if(err == 0) {
              room->save();
              JsonResponse resp;
              resp.beginResponse(&server, g_content, sizeof(g_content));
              resp.beginObject();
              room->toJSON(resp);
              resp.endObject();
              resp.endResponse();
            }
            else {
              snprintf(g_content, sizeof(g_content), "{\"status\":\"DATA\",\"desc\":\"Data Error.\", \"code\":%d}", err);
              server.send(500, _encoding_json, g_content);
            }
          }
          else sendError(server, 404, "Room Id not found.");
        }
        else sendError(server, 400, "No room id was supplied.");
      }
    }
    else sendError(server, 400, "No room object supplied.");
  }
  else
    sendError(server, 405, "Invalid Http method");
}
void Web::handleShade(WebServer &server) {
  if(!this->isAuthenticated(server, server.method() != HTTP_GET)) return;
  HTTPMethod method = server.method();
  if (method == HTTP_GET) {
    if (server.hasArg("shadeId")) {
      int shadeId = argInt(server, "shadeId", 0, 255, 255);
      SomfyShade* shade = somfy.getShadeById(shadeId);
      if (shade) {
        JsonResponse resp;
        resp.beginResponse(&server, g_content, sizeof(g_content));
        resp.beginObject();
        shade->toJSON(resp);
        resp.endObject();
        resp.endResponse();
      }
      else sendError(server, 404, "Shade Id not found.");
    }
    else {
      sendError(server, 400, "You must supply a valid shade id.");
    }
  }
  else if (method == HTTP_PUT || method == HTTP_POST) {
    // We are updating an existing shade.
    if (server.hasArg("plain")) {
      LOG_DLN("Updating a shade");
      DynamicJsonDocument doc(512);
      DeserializationError err = deserializeJson(doc, server.arg("plain"));
      if (err) {
        this->handleDeserializationError(server, err);
        return;
      }
      else {
        JsonObject obj = doc.as<JsonObject>();
        if (obj.containsKey("shadeId")) {
          SomfyShade* shade = somfy.getShadeById(obj["shadeId"]);
          if (shade) {
            int8_t err = shade->fromJSON(obj);
            if(err == 0) {
              shade->save();
              JsonResponse resp;
              resp.beginResponse(&server, g_content, sizeof(g_content));
              resp.beginObject();
              shade->toJSON(resp);
              resp.endObject();
              resp.endResponse();
            }
            else {
              snprintf(g_content, sizeof(g_content), "{\"status\":\"DATA\",\"desc\":\"Data Error.\", \"code\":%d}", err);
              server.send(500, _encoding_json, g_content);
            }
          }
          else sendError(server, 404, "Shade Id not found.");
        }
        else { sendError(server, 400, "No shade id was supplied."); return; }
      }
    }
    else { sendError(server, 400, "No shade object supplied."); return; }
  }
  else
    sendError(server, 405, "Invalid Http method");
}
void Web::handleGroup(WebServer &server) {
  if(!this->isAuthenticated(server, server.method() != HTTP_GET)) return;
  HTTPMethod method = server.method();
  if (method == HTTP_GET) {
    if (server.hasArg("groupId")) {
      int groupId = argInt(server, "groupId", 0, 255, 255);
      SomfyGroup* group = somfy.getGroupById(groupId);
      if (group) {
        JsonResponse resp;
        resp.beginResponse(&server, g_content, sizeof(g_content));
        resp.beginObject();
        group->toJSON(resp);
        resp.endObject();
        resp.endResponse();
      }
      else sendError(server, 404, "Group Id not found.");
    }
    else {
      sendError(server, 400, "You must supply a valid shade id.");
    }
  }
  else if (method == HTTP_PUT || method == HTTP_POST) {
    // We are updating an existing group.
    if (server.hasArg("plain")) {
      LOG_DLN("Updating a group");
      DynamicJsonDocument doc(512);
      DeserializationError err = deserializeJson(doc, server.arg("plain"));
      if (err) {
        this->handleDeserializationError(server, err);
        return;
      }
      else {
        JsonObject obj = doc.as<JsonObject>();
        if (obj.containsKey("groupId")) {
          SomfyGroup* group = somfy.getGroupById(obj["groupId"]);
          if (group) {
            if(!group->fromJSON(obj)) { sendError(server, 400, "Invalid group data."); return; }
            group->save();
            JsonResponse resp;
            resp.beginResponse(&server, g_content, sizeof(g_content));
            resp.beginObject();
            group->toJSON(resp);
            resp.endObject();
            resp.endResponse();
          }
          else sendError(server, 404, "Group Id not found.");
        }
        else sendError(server, 400, "No group id was supplied.");
      }
    }
    else { sendError(server, 400, "No group object supplied."); return; }
  }
  else
    sendError(server, 405, "Invalid Http method");
}
void Web::handleDiscovery(WebServer &server) {
  HTTPMethod method = server.method();
  if (method == HTTP_POST || method == HTTP_GET) {
    LOG_DLN("Discovery Requested");
    char connType[10] = "Unknown";
    if(net.connType == conn_types_t::ethernet) strcpy(connType, "Ethernet");
    else if(net.connType == conn_types_t::wifi) strcpy(connType, "Wifi");

    JsonResponse resp;
    resp.beginResponse(&server, g_content, sizeof(g_content));
    resp.beginObject();
    resp.addElem("serverId", settings.serverId);
    resp.addElem("version", settings.fwVersion.name);
    resp.addElem("latest", git.latest.name);
    resp.addElem("model", "ESPSomfyRTS");
    resp.addElem("hostname", settings.hostname);
    resp.addElem("authType", static_cast<uint8_t>(settings.Security.type));
    resp.addElem("permissions", settings.Security.permissions);
    resp.addElem("chipModel", settings.chipModel);
    resp.addElem("connType", connType);
    resp.addElem("checkForUpdate", settings.checkForUpdate);
    resp.beginObject("memory");
    resp.addElem("max", ESP.getMaxAllocHeap());
    resp.addElem("free", ESP.getFreeHeap());
    resp.addElem("min", ESP.getMinFreeHeap());
    resp.addElem("total", ESP.getHeapSize());
    resp.endObject();
    // Route appelée sans clé par l'intégration Home Assistant (port 8081) : on garde volets, groupes et
    // pièces, mais un client non authentifié ne reçoit pas les codes tournants.
    SomfyRemote::hideRollingCodes = !this->hasValidToken(server, false);
    resp.beginArray("rooms");
    somfy.toJSONRooms(resp);
    resp.endArray();
    resp.beginArray("shades");
    somfy.toJSONShades(resp);
    resp.endArray();
    resp.beginArray("groups");
    somfy.toJSONGroups(resp);
    resp.endArray();
    resp.endObject();
    resp.endResponse();
    SomfyRemote::hideRollingCodes = false;
    net.needsBroadcast = true;
  }
  else
    server.send(500, _encoding_text, "Invalid http method");
}
void Web::handleBackup(WebServer &server, bool attach) {
  if(!this->isAuthenticated(server, true)) return;
  if(server.hasArg("attach")) attach = toBoolean(server.arg("attach").c_str(), attach);
  if(attach) {
    char filename[120];
    Timestamp ts;
    char * iso = ts.getISOTime();
    // Replace the invalid characters as quickly as we can.
    for(uint8_t i = 0; i < strlen(iso); i++) {
      switch(iso[i]) {
        case '.':
          // Just trim off the ms.
          iso[i] = '\0';
          break;
        case ':':
          iso[i] = '_';
          break;
      }
    }
    snprintf(filename, sizeof(filename), "attachment; filename=\"ESPSomfyRTS %s.backup\"", iso);
    LOG_DLN(filename);
    server.sendHeader(F("Content-Disposition"), filename);
    server.sendHeader(F("Access-Control-Expose-Headers"), F("Content-Disposition"));
  }
  LOG_DLN("Saving current shade information");
  // Sans écriture réussie, controller.backup serait une version antérieure : ne pas la servir.
  File file;
  if(somfy.writeBackup()) file = LittleFS.open("/controller.backup", "r");
  if (!file) {
    LOG_ELN("Error opening shades.cfg");
    server.send(500, _encoding_text, "shades.cfg");
    return;
  }
  server.streamFile(file, _encoding_text);
  file.close();
}
void Web::handleSetPositions(WebServer &server) {
  if(!this->isAuthenticated(server, false)) return;
  uint8_t shadeId = (server.hasArg("shadeId")) ? argInt(server, "shadeId", 0, 255, 255) : 255;
  int pos = (server.hasArg("position")) ? argInt(server, "position", 0, 100, 101) : -1;
  int tiltPos = (server.hasArg("tiltPosition")) ? argInt(server, "tiltPosition", 0, 100, 101) : -1;
  if(server.hasArg("plain")) {
    DynamicJsonDocument doc(512);
    DeserializationError err = deserializeJson(doc, server.arg("plain"));
    if (err) {
      this->handleDeserializationError(server, err);
      return;
    }
    else {
      JsonObject obj = doc.as<JsonObject>();
      if(obj.containsKey("shadeId")) shadeId = obj["shadeId"];
      if(obj.containsKey("position")) pos = obj["position"];
      if(obj.containsKey("tiltPosition")) tiltPos = obj["tiltPosition"];
    }
  }
  if(pos > 100 || tiltPos > 100) {
    sendError(server, 400, "position and tiltPosition must be between 0 and 100");
    return;
  }
  if(shadeId != 255) {
    SomfyShade *shade = somfy.getShadeById(shadeId);
    if(shade) {
      // Positions dans le repère affiché (inversé pour un volet flipPosition), comme les autres routes.
      if(pos >= 0) shade->target = shade->currentPos = shade->transformPosition(pos);
      if(tiltPos >= 0 && shade->tiltType != tilt_types::none) shade->tiltTarget = shade->currentTiltPos = shade->transformPosition(tiltPos);
      shade->emitState();
      JsonResponse resp;
      resp.beginResponse(&server, g_content, sizeof(g_content));
      resp.beginObject();
      shade->toJSON(resp);
      resp.endObject();
      resp.endResponse();
    }
    else
      sendError(server, 400, "An invalid shadeId was provided");
  }
  else {
    sendError(server, 400, "shadeId was not provided");
  }
}
void Web::handleSetSensor(WebServer &server) {
  if(!this->isAuthenticated(server, false)) return;
  uint8_t shadeId = (server.hasArg("shadeId")) ? argInt(server, "shadeId", 0, 255, 255) : 255;
  uint8_t groupId = (server.hasArg("groupId")) ? argInt(server, "groupId", 0, 255, 255) : 255;
  int8_t sunny = (server.hasArg("sunny")) ? toBoolean(server.arg("sunny").c_str(), false) ? 1 : 0 : -1;
  int8_t windy = (server.hasArg("windy")) ? atoi(server.arg("windy").c_str()) : -1;
  int8_t repeat = (server.hasArg("repeat")) ? argInt(server, "repeat", 0, 127, -1) : -1;
  if(server.hasArg("plain")) {
    DynamicJsonDocument doc(512);
    DeserializationError err = deserializeJson(doc, server.arg("plain"));
    if (err) {
      this->handleDeserializationError(server, err);
      return;
    }
    else {
      JsonObject obj = doc.as<JsonObject>();
      if(obj.containsKey("shadeId")) shadeId = obj["shadeId"].as<uint8_t>();
      if(obj.containsKey("groupId")) groupId = obj["groupId"].as<uint8_t>();
      if(obj.containsKey("sunny")) {
        if(obj["sunny"].is<bool>())
          sunny = obj["sunny"].as<bool>() ? 1 : 0;
        else
          sunny = obj["sunny"].as<int8_t>();
      }
      if(obj.containsKey("windy")) {
        if(obj["windy"].is<bool>())
          windy = obj["windy"].as<bool>() ? 1 : 0;
        else
          windy = obj["windy"].as<int8_t>();
      }
      if(obj.containsKey("repeat")) repeat = obj["repeat"].as<uint8_t>();
    }
  }
  if(shadeId != 255) {
    SomfyShade *shade = somfy.getShadeById(shadeId);
    if(shade) {
      shade->sendSensorCommand(windy, sunny, repeat >= 0 ? (uint8_t)repeat : shade->repeats);
      shade->emitState();
      JsonResponse resp;
      resp.beginResponse(&server, g_content, sizeof(g_content));
      resp.beginObject();
      shade->toJSON(resp);
      resp.endObject();
      resp.endResponse();
    }
    else
      sendError(server, 400, "An invalid shadeId was provided");
      
  }
  else if(groupId != 255) {
    SomfyGroup *group = somfy.getGroupById(groupId);
    if(group) {
      group->sendSensorCommand(windy, sunny, repeat >= 0 ? (uint8_t)repeat : group->repeats);
      group->emitState();
      JsonResponse resp;
      resp.beginResponse(&server, g_content, sizeof(g_content));
      resp.beginObject();
      group->toJSON(resp);
      resp.endObject();
      resp.endResponse();
    }
    else
      sendError(server, 400, "An invalid groupId was provided");
  }
  else {
    sendError(server, 400, "shadeId was not provided");
  }
}
void Web::handleDownloadFirmware(WebServer &server) {
  if(!this->isAuthenticated(server, true)) return;
  if(git.status != GIT_STATUS_READY) {
    sendError(server, 409, "An update is already in progress");
    return;
  }
  if(!server.hasArg("ver")) {
    sendError(server, 400, "Release version not supplied.");
    return;
  }
  GitRepo *repo = new GitRepo();
  if(!repo) {
    sendError(server, 500, "Out of memory");
    return;
  }
  int16_t err = repo->getReleases();
  if(err != 0) {
    delete repo;
    snprintf(g_content, sizeof(g_content), "{\"status\":\"ERROR\",\"desc\":\"Error communicating with Github\",\"error\":%d}", err);
    server.send(502, _encoding_json, g_content);
    return;
  }
  GitRelease *rel = nullptr;
  String verArg = server.arg("ver"); // arg() renvoie une copie : elle doit vivre tant que ver est lu.
  const char *ver = verArg.c_str();
  if(strcmp(ver, "latest") == 0) rel = &repo->releases[0];
  else if(strcmp(ver, "main") == 0) rel = &repo->releases[GIT_MAX_RELEASES];
  else {
    for(uint8_t i = 0; i < GIT_MAX_RELEASES; i++) {
      if(repo->releases[i].id == 0) continue;
      // L'interface envoie le tag (version.name) ; le titre reste accepté pour les clients existants.
      if(strcmp(repo->releases[i].version.name, ver) == 0 || strcmp(repo->releases[i].name, ver) == 0) rel = &repo->releases[i];
    }
  }
  if(!rel || rel->id == 0) {
    delete repo;
    sendError(server, 404, "Release not found in repo.");
    return;
  }
  // Le firmware n'est flashé que si l'image du système de fichiers est publiée avec lui.
  if(!rel->main && !rel->hasFS) {
    delete repo;
    sendError(server, 409, "Release has no filesystem image.");
    return;
  }
  JsonResponse resp;
  resp.beginResponse(&server, g_content, sizeof(g_content));
  resp.beginObject();
  rel->toJSON(resp);
  resp.endObject();
  resp.endResponse();
  // L'URL de téléchargement GitHub (/releases/download/<tag>/) attend le tag, pas le titre de la release.
  strlcpy(git.targetRelease, rel->main ? rel->name : rel->version.name, sizeof(git.targetRelease));
  strlcpy(git.targetFwDigest, rel->fwDigest, sizeof(git.targetFwDigest));
  strlcpy(git.targetFsDigest, rel->fsDigest, sizeof(git.targetFsDigest));
  git.status = GIT_AWAITING_UPDATE;
  delete repo;
}
void Web::handleNotFound(WebServer &server) {
    HTTPMethod method = server.method();
    LOG_DF("Request %s 404-%d ", server.uri().c_str(), method);
    switch (method) {
    case HTTP_POST:
      LOG_D("POST ");
      break;
    case HTTP_GET:
      LOG_D("GET ");
      break;
    case HTTP_PUT:
      LOG_D("PUT ");
      break;
    case HTTP_OPTIONS:
      LOG_DLN("OPTIONS ");
      server.send(200, "OK");
      return;
    default:
      LOG_D("[");
      LOG_D(method);
      LOG_D("]");
      break;

    }
    snprintf(g_content, sizeof(g_content), "404 Service Not Found: %s", server.uri().c_str());
    server.send(404, _encoding_text, g_content);
}
void Web::handleReboot(WebServer &server) {
  if(!this->isAuthenticated(server, true)) return;
  HTTPMethod method = server.method();
  if (method == HTTP_POST || method == HTTP_PUT) {
    LOG_ILN("Rebooting ESP...");
    rebootDelay.reboot = true;
    rebootDelay.rebootTime = millis() + 500;
    server.send(200, "application/json", "{\"status\":\"OK\",\"desc\":\"Successfully started reboot\"}");
  }
  else {
    sendError(server, 405, "Invalid Http method");
  }
}
void Web::begin() {
  LOG_DLN("Creating Web MicroServices...");
  // Pas de CORS : l'interface est servie par l'appareil lui-même et l'en-tête Origin des
  // requêtes de navigateur doit correspondre à l'hôte contacté (protection CSRF).
  const char *keys[3] = {"apikey", "Origin", "If-None-Match"};
  server.collectHeaders(keys, 3);
  // API Server Handlers
  apiServer.collectHeaders(keys, 3);
  apiServer.on("/discovery", []() { webServer.handleDiscovery(apiServer); });
  apiServer.on("/rooms", []() {webServer.handleGetRooms(apiServer); });
  apiServer.on("/shades", []() { webServer.handleGetShades(apiServer); });
  apiServer.on("/groups", []() { webServer.handleGetGroups(apiServer); });
  apiServer.on("/login", []() { webServer.handleLogin(apiServer); });
  apiServer.onNotFound([]() { webServer.handleNotFound(apiServer); });
  apiServer.on("/controller", []() { webServer.handleController(apiServer); });
  apiServer.on("/shadeCommand", []() { webServer.handleShadeCommand(apiServer); });
  apiServer.on("/groupCommand", []() { webServer.handleGroupCommand(apiServer); });
  apiServer.on("/tiltCommand", []() { webServer.handleTiltCommand(apiServer); });
  apiServer.on("/repeatCommand", []() { webServer.handleRepeatCommand(apiServer); });
  apiServer.on("/room", HTTP_GET, [] () { webServer.handleRoom(apiServer); });
  apiServer.on("/shade", HTTP_GET, [] () { webServer.handleShade(apiServer); });
  apiServer.on("/group", HTTP_GET, [] () { webServer.handleGroup(apiServer); });
  apiServer.on("/setPositions", []() { webServer.handleSetPositions(apiServer); });
  apiServer.on("/setSensor", []() { webServer.handleSetSensor(apiServer); });
  apiServer.on("/downloadFirmware", []() { webServer.handleDownloadFirmware(apiServer); });
  apiServer.on("/backup", []() { webServer.handleBackup(apiServer); });
  apiServer.on("/reboot", []() { webServer.handleReboot(apiServer); });
  
  // Web Interface
  server.on("/tiltCommand", []() { webServer.handleTiltCommand(server); });
  server.on("/repeatCommand", []() { webServer.handleRepeatCommand(server); });
  server.on("/shadeCommand", []() { webServer.handleShadeCommand(server); });
  server.on("/groupCommand", []() { webServer.handleGroupCommand(server); });
  server.on("/setPositions", []() { webServer.handleSetPositions(server); });
  server.on("/setSensor", []() { webServer.handleSetSensor(server); });
  server.on("/upnp.xml", []() { SSDP.schema(server.client()); });
  server.on("/", []() { webServer.handleStaticFile(server, "/index.html", _encoding_html, 0); });
  server.on("/login", []() { webServer.handleLogin(server); });
  server.on("/loginContext", []() { webServer.handleLoginContext(server); });
  server.on("/getReleases", []() {
    if(!webServer.isAuthenticated(server, true)) return;
    // Pendant un téléchargement, webServer.loop() est rappelé depuis GitOTA : une seconde session TLS
    // et 8 Ko de JSON s'ajouteraient à ceux de la mise à jour en cours.
    if(git.status != GIT_STATUS_READY) {
      sendError(server, 409, "An update is already in progress");
      return;
    }
    GitRepo *repo = new GitRepo();
    if(!repo) {
      sendError(server, 500, "Out of memory");
      return;
    }
    int16_t err = repo->getReleases();
    if(err != 0) {
      delete repo;
      snprintf(g_content, sizeof(g_content), "{\"status\":\"ERROR\",\"desc\":\"Error communicating with Github\",\"error\":%d}", err);
      server.send(502, _encoding_json, g_content);
      return;
    }
    git.setCurrentRelease(*repo);
    JsonResponse resp;
    resp.beginResponse(&server, g_content, sizeof(g_content));
    resp.beginObject();
    repo->toJSON(resp);
    resp.endObject();
    resp.endResponse();
    delete repo;
  });
  server.on("/downloadFirmware", []() { webServer.handleDownloadFirmware(server); });
  server.on("/cancelFirmware", []() {
    if(!webServer.isAuthenticated(server, true)) return;
    // If we are currently downloading the filesystem we cannot cancel.
    if(!git.lockFS) {
      // Hors mise à jour en attente ou en cours, il n'y a rien à annuler : l'état reste inchangé.
      const bool active = git.status == GIT_AWAITING_UPDATE || git.status == GIT_UPDATING;
      if(active) git.status = GIT_UPDATE_CANCELLING;
      // Récupération acceptée mais pas encore commencée : rien à interrompre, l'updater revient au repos.
      else if(git.status == GIT_AWAITING_RECOVERY) git.status = GIT_STATUS_READY;
      JsonResponse resp;
      resp.beginResponse(&server, g_content, sizeof(g_content));
      resp.beginObject();
      git.toJSON(resp);
      resp.endObject();
      resp.endResponse();
      if(active) git.cancelled = true;
    }
    else {
      sendError(server, 409, "Cannot cancel during filesystem update.");
    }
  });
  server.on("/backup", []() { webServer.handleBackup(server, true); });
  server.on("/restore", HTTP_POST, []() {
    bool uploaded = takeUploadResult();
    if(!webServer.isAuthenticated(server, true)) return;
    server.sendHeader("Connection", "close");
    if(!uploaded) {
      LittleFS.remove("/shades.tmp");
      sendError(server, 400, "No backup file was uploaded");
      return;
    }
    restore_options_t opts;
    if(server.hasArg("data")) {
      StaticJsonDocument<256> doc;
      DeserializationError err = deserializeJson(doc, server.arg("data"));
      if (err) {
        LittleFS.remove("/shades.tmp");
        webServer.handleDeserializationError(server, err);
        return;
      }
      JsonObject obj = doc.as<JsonObject>();
      opts.fromJSON(obj);
    }
    else {
      LOG_ELN("No restore options sent.  Using defaults...");
      opts.shades = true;
    }
    // La restauration s'exécute avant la réponse : le client sait si elle a réussi et le fichier
    // temporaire ne reste jamais sur le système de fichiers.
    bool restored = ShadeConfigFile::restore(&somfy, "/shades.tmp", opts);
    LittleFS.remove("/shades.tmp");
    if(!restored) {
      sendError(server, 400, "The backup file is invalid or does not match this device");
      return;
    }
    server.send(200, _encoding_json, F("{\"status\":\"Success\",\"desc\":\"Restoring Shade settings\"}"));
    LOG_ILN("Rebooting ESP for restored settings...");
    rebootDelay.reboot = true;
    rebootDelay.rebootTime = millis() + 1000;
    }, []() {
      esp_task_wdt_reset();
      HTTPUpload& upload = server.upload();
      if(upload.status != UPLOAD_FILE_START && !webServer.uploadAuthorized) return;
      if (upload.status == UPLOAD_FILE_START) {
        webServer.uploadAuthorized = webServer.hasValidToken(server, true);
        if(!webServer.uploadAuthorized) return;
        webServer.uploadSuccess = false;
        LOG_IF("Restore: %s\n", upload.filename.c_str());
        // Begin by opening a new temporary file.
        File fup = LittleFS.open("/shades.tmp", "w");
        fup.close();
      }
      else if (upload.status == UPLOAD_FILE_WRITE) appendShadesTmp(upload);
      else if (upload.status == UPLOAD_FILE_END) {
        webServer.uploadSuccess = true;
      }
      else if (upload.status == UPLOAD_FILE_ABORTED) LittleFS.remove("/shades.tmp"); // le gestionnaire final ne sera pas appelé

    });
  server.on("/index.js", []() { webServer.handleStaticFile(server, "/index.js", "text/javascript", STATIC_CACHE_SECONDS); });
  server.on("/main.css", []() { webServer.handleStaticFile(server, "/main.css", "text/css", STATIC_CACHE_SECONDS); });
  server.on("/widgets.css", []() { webServer.handleStaticFile(server, "/widgets.css", "text/css", STATIC_CACHE_SECONDS); });
  server.on("/icons.css", []() { webServer.handleStaticFile(server, "/icons.css", "text/css", STATIC_CACHE_SECONDS); });
  server.on("/favicon.png", []() { webServer.handleStaticFile(server, "/favicon.png", "image/png", STATIC_CACHE_SECONDS); });
  server.on("/icon.png", []() { webServer.handleStaticFile(server, "/icon.png", "image/png", STATIC_CACHE_SECONDS); });
  server.on("/icon.svg", []() { webServer.handleStaticFile(server, "/icon.svg", "image/svg+xml", STATIC_CACHE_SECONDS); });
  server.on("/apple-icon.png", []() { webServer.handleStaticFile(server, "/apple-icon.png", "image/png", STATIC_CACHE_SECONDS); });
  server.onNotFound([]() { webServer.handleNotFound(server); });
  server.on("/controller", []() { webServer.handleController(server); });
  server.on("/rooms", []() { webServer.handleGetRooms(server); });
  server.on("/shades", []() { webServer.handleGetShades(server); });
  server.on("/groups", []() { webServer.handleGetGroups(server); });
  server.on("/room", []() { webServer.handleRoom(server); });
  server.on("/shade", []() { webServer.handleShade(server); });
  server.on("/group", []() { webServer.handleGroup(server); });
  server.on("/getNextRoom", []() {
    if(!webServer.isAuthenticated(server, true)) return;
    JsonResponse resp;
    resp.beginResponse(&server, g_content, sizeof(g_content));
    resp.beginObject();
    resp.addElem("roomId", somfy.getNextRoomId());
    resp.endObject();
    resp.endResponse();
  });
  server.on("/getNextShade", []() {
    if(!webServer.isAuthenticated(server, true)) return;
    uint8_t shadeId = somfy.getNextShadeId();
    JsonResponse resp;
    resp.beginResponse(&server, g_content, sizeof(g_content));
    resp.beginObject();
    resp.addElem("shadeId", shadeId);
    resp.addElem("remoteAddress", (uint32_t)somfy.getNextRemoteAddress(shadeId));
    resp.addElem("bitLength", somfy.transceiver.config.type);
    resp.addElem("stepSize", (uint8_t)100);
    resp.addElem("proto", static_cast<uint8_t>(somfy.transceiver.config.proto));
    resp.endObject();
    resp.endResponse();
    });
  server.on("/getNextGroup", []() {
    if(!webServer.isAuthenticated(server, true)) return;
    uint8_t groupId = somfy.getNextGroupId();
    JsonResponse resp;
    resp.beginResponse(&server, g_content, sizeof(g_content));
    resp.beginObject();
    resp.addElem("groupId", groupId);
    resp.addElem("remoteAddress", (uint32_t)somfy.getNextRemoteAddress(groupId));
    resp.addElem("bitLength", somfy.transceiver.config.type);
    resp.addElem("proto", static_cast<uint8_t>(somfy.transceiver.config.proto));
    resp.endObject();
    resp.endResponse();
    });
  server.on("/addRoom", []() {
    if(!webServer.isAuthenticated(server, true)) return;
    HTTPMethod method = server.method();
    SomfyRoom * room = nullptr;
    if (method == HTTP_POST || method == HTTP_PUT) {
      LOG_DLN("Adding a room");
      DynamicJsonDocument doc(512);
      DeserializationError err = deserializeJson(doc, server.arg("plain"));
      if (err) {
        webServer.handleDeserializationError(server, err);
        return;
      }
      else {
        JsonObject obj = doc.as<JsonObject>();
        LOG_DLN("Counting rooms");
        if (somfy.roomCount() > SOMFY_MAX_ROOMS) {
          sendError(server, 500, "Maximum number of rooms exceeded.");
          return;
        }
        else {
          LOG_DLN("Adding room");
          room = somfy.addRoom(obj);
          if (!room) {
            sendError(server, 500, "Error adding room.");
            return;
          }
        }
      }
    }
    if (room) {
      JsonResponse resp;
      resp.beginResponse(&server, g_content, sizeof(g_content));
      resp.beginObject();
      room->toJSON(resp);
      resp.endObject();
      resp.endResponse();
    }
    else {
      sendError(server, 500, "Error saving Somfy Room.");
    }
    });
  server.on("/addShade", []() {
    if(!webServer.isAuthenticated(server, true)) return;
    HTTPMethod method = server.method();
    SomfyShade* shade = nullptr;
    if (method == HTTP_POST || method == HTTP_PUT) {
      LOG_DLN("Adding a shade");
      DynamicJsonDocument doc(1024);
      DeserializationError err = deserializeJson(doc, server.arg("plain"));
      if (err) {
        webServer.handleDeserializationError(server, err);
        return;
      }
      else {
        JsonObject obj = doc.as<JsonObject>();
        LOG_DLN("Counting shades");
        if (somfy.shadeCount() > SOMFY_MAX_SHADES) {
          sendError(server, 500, "Maximum number of shades exceeded.");
          return;
        }
        else {
          LOG_DLN("Adding shade");
          int8_t code = 0;
          shade = somfy.addShade(obj, &code);
          if (!shade) {
            if(code != 0) {
              // Même réponse que /saveShade, pour que l'interface affiche le motif du refus.
              snprintf(g_content, sizeof(g_content), "{\"status\":\"DATA\",\"desc\":\"Data Error.\", \"code\":%d}", code);
              server.send(500, _encoding_json, g_content);
            }
            else sendError(server, 500, "Error adding shade.");
            return;
          }
        }
      }
    }
    if (shade) {
      //LOG_DLN("Serializing shade");
      JsonResponse resp;
      resp.beginResponse(&server, g_content, sizeof(g_content));
      resp.beginObject();
      shade->toJSON(resp);
      resp.endObject();
      resp.endResponse();
    }
    else {
      sendError(server, 500, "Error saving Somfy Shade.");
    }
    });
  server.on("/addGroup", []() {
    if(!webServer.isAuthenticated(server, true)) return;
    HTTPMethod method = server.method();
    SomfyGroup * group = nullptr;
    if (method == HTTP_POST || method == HTTP_PUT) {
      LOG_DLN("Adding a group");
      DynamicJsonDocument doc(512);
      DeserializationError err = deserializeJson(doc, server.arg("plain"));
      if (err) {
        webServer.handleDeserializationError(server, err);
        return;
      }
      else {
        JsonObject obj = doc.as<JsonObject>();
        LOG_DLN("Counting shades");
        if (somfy.groupCount() > SOMFY_MAX_GROUPS) {
          sendError(server, 500, "Maximum number of groups exceeded.");
          return;
        }
        else {
          LOG_DLN("Adding group");
          group = somfy.addGroup(obj);
          if (!group) {
            sendError(server, 500, "Error adding group.");
            return;
          }
        }
      }
    }
    if (group) {
      JsonResponse resp;
      resp.beginResponse(&server, g_content, sizeof(g_content));
      resp.beginObject();
      group->toJSON(resp);
      resp.endObject();
      resp.endResponse();
    }
    else {
      sendError(server, 500, "Error saving Somfy Group.");
    }
    });
  server.on("/groupOptions", []() {
    if(!webServer.isAuthenticated(server, false)) return;
    HTTPMethod method = server.method();
    if (method == HTTP_GET || method == HTTP_POST) {
      if (server.hasArg("groupId")) {
        int groupId = argInt(server, "groupId", 0, 255, 255);
        SomfyGroup* group = somfy.getGroupById(groupId);
        if (group) {
          JsonResponse resp;
          resp.beginResponse(&server, g_content, sizeof(g_content));
          resp.beginObject();
          group->toJSON(resp);
          resp.beginArray("availShades");
          for(uint8_t i = 0; i < SOMFY_MAX_SHADES; i++) {
            SomfyShade *shade = &somfy.shades[i];
            if(shade->getShadeId() != 255) {
              bool isLinked = false;
              for(uint8_t j = 0; j < SOMFY_MAX_GROUPED_SHADES; j++) {
                if(group->linkedShades[j] == shade->getShadeId()) {
                  isLinked = true;
                  break;
                }
              }
              if(!isLinked) {
                resp.beginObject();
                shade->toJSONRef(resp);
                resp.endObject();
              }
            }
          }
          resp.endArray();
          resp.endObject();
          resp.endResponse();
        }
        else sendError(server, 404, "Group Id not found.");
      }
      else {
        sendError(server, 400, "You must supply a valid group id.");
      }
    }
    else sendError(server, 405, "Invalid Http method");
    
    });
  server.on("/saveRoom", []() {
    if(!webServer.isAuthenticated(server, true)) return;
    HTTPMethod method = server.method();
    if (method == HTTP_PUT || method == HTTP_POST) {
      // We are updating an existing room.
      if (server.hasArg("plain")) {
        LOG_DLN("Updating a room");
        DynamicJsonDocument doc(512);
        DeserializationError err = deserializeJson(doc, server.arg("plain"));
        if (err) {
          webServer.handleDeserializationError(server, err);
          return;
        }
        else {
          JsonObject obj = doc.as<JsonObject>();
          if (obj.containsKey("roomId")) {
            SomfyRoom* room = somfy.getRoomById(obj["roomId"]);
            if (room) {
              room->fromJSON(obj);
              room->save();
              JsonResponse resp;
              resp.beginResponse(&server, g_content, sizeof(g_content));
              resp.beginObject();
              room->toJSON(resp);
              resp.endObject();
              resp.endResponse();
            }
            else sendError(server, 404, "Room Id not found.");
          }
          else sendError(server, 400, "No room id was supplied.");
        }
      }
      else sendError(server, 400, "No room object supplied.");
    }
    else sendError(server, 405, "Invalid Http method");
  });

  server.on("/saveShade", []() {

    if(!webServer.isAuthenticated(server, true)) return;
    HTTPMethod method = server.method();
    if (method == HTTP_PUT || method == HTTP_POST) {
      // We are updating an existing shade.
      if (server.hasArg("plain")) {
        LOG_DLN("Updating a shade");
        DynamicJsonDocument doc(1024);
        DeserializationError err = deserializeJson(doc, server.arg("plain"));
        if (err) {
          webServer.handleDeserializationError(server, err);
          return;
        }
        else {
          JsonObject obj = doc.as<JsonObject>();
          if (obj.containsKey("shadeId")) {
            SomfyShade* shade = somfy.getShadeById(obj["shadeId"]);
            if (shade) {
              int8_t err = shade->fromJSON(obj);
              if(err == 0) {
                shade->save();
                JsonResponse resp;
                resp.beginResponse(&server, g_content, sizeof(g_content));
                resp.beginObject();
                shade->toJSON(resp);
                resp.endObject();
                resp.endResponse();
              }
              else {
                snprintf(g_content, sizeof(g_content), "{\"status\":\"DATA\",\"desc\":\"Data Error.\", \"code\":%d}", err);
                server.send(500, _encoding_json, g_content);
              }
            }
            else sendError(server, 404, "Shade Id not found.");
          }
          else { sendError(server, 400, "No shade id was supplied."); return; }
        }
      }
      else { sendError(server, 400, "No shade object supplied."); return; }
    }
    else sendError(server, 405, "Invalid Http method");
  });
  server.on("/saveGroup", []() {
    if(!webServer.isAuthenticated(server, true)) return;
    HTTPMethod method = server.method();
    if (method == HTTP_PUT || method == HTTP_POST) {
      // We are updating an existing shade.
      if (server.hasArg("plain")) {
        LOG_DLN("Updating a group");
        DynamicJsonDocument doc(512);
        DeserializationError err = deserializeJson(doc, server.arg("plain"));
        if (err) {
          webServer.handleDeserializationError(server, err);
          return;
        }
        else {
          JsonObject obj = doc.as<JsonObject>();
          if (obj.containsKey("groupId")) {
            SomfyGroup* group = somfy.getGroupById(obj["groupId"]);
            if (group) {
              if(!group->fromJSON(obj)) { sendError(server, 400, "Invalid group data."); return; }
              group->save();
              JsonResponse resp;
              resp.beginResponse(&server, g_content, sizeof(g_content));
              resp.beginObject();
              group->toJSON(resp);
              resp.endObject();
              resp.endResponse();
            }
            else sendError(server, 404, "Group Id not found.");
          }
          else sendError(server, 400, "No group id was supplied.");
        }
      }
      else { sendError(server, 400, "No group object supplied."); return; }
    }
    else sendError(server, 405, "Invalid Http method");
    });
  server.on("/setMyPosition", []() {
    if(!webServer.isAuthenticated(server, true)) return;
    HTTPMethod method = server.method();
    uint8_t shadeId = 255;
    int8_t pos = -1;
    int8_t tilt = -1;
    if (method == HTTP_GET || method == HTTP_PUT || method == HTTP_POST) {
      if (server.hasArg("shadeId")) {
        shadeId = argInt(server, "shadeId", 0, 255, 255);
        if(server.hasArg("pos")) pos = argInt(server, "pos", 0, 100, -1);
        if(server.hasArg("tilt")) tilt = argInt(server, "tilt", 0, 100, -1);
      }
      else if (server.hasArg("plain")) {
        DynamicJsonDocument doc(256);
        DeserializationError err = deserializeJson(doc, server.arg("plain"));
        if (err) {
          webServer.handleDeserializationError(server, err);
          return;
        }
        else {
          JsonObject obj = doc.as<JsonObject>();
          if (obj.containsKey("shadeId")) shadeId = obj["shadeId"];
          else { sendError(server, 400, "No shade id was supplied."); return; }
          if(obj.containsKey("pos")) pos = obj["pos"].as<int8_t>();
          if(obj.containsKey("tilt")) tilt = obj["tilt"].as<int8_t>();
        }
      }
      else { sendError(server, 400, "No shade object supplied."); return; }
      SomfyShade* shade = somfy.getShadeById(shadeId);
      if (shade) {
        // Send the command to the shade.
        // Sans tilt fourni : celui de la position My (sinon le tilt courant), dans le repère affiché
        // comme les paramètres. La position de levage My était utilisée par erreur.
        if(tilt < 0) tilt = shade->transformPosition(shade->myTiltPos >= 0 ? shade->myTiltPos : shade->currentTiltPos);
        if(shade->tiltType == tilt_types::none) tilt = -1;
        if(pos >= 0 && pos <= 100)
          shade->setMyPosition(shade->transformPosition(pos), shade->transformPosition(tilt));
          JsonResponse resp;
          resp.beginResponse(&server, g_content, sizeof(g_content));
          resp.beginObject();
          shade->toJSONRef(resp);
          resp.endObject();
          resp.endResponse();
      }
      else {
        sendError(server, 404, "Shade with the specified id not found.");
      }
    }
    else 
      sendError(server, 405, "Invalid Http method");
    });
  server.on("/setRollingCode", []() {
    if(!webServer.isAuthenticated(server, true)) return;
    HTTPMethod method = server.method();
    if (method == HTTP_PUT || method == HTTP_POST) {
      uint8_t shadeId = 255;
      uint16_t rollingCode = 0;
      if (server.hasArg("plain")) {
        // Its coming in the body.
        StaticJsonDocument<256> doc;
        DeserializationError err = deserializeJson(doc, server.arg("plain"));
        if (err) {
          webServer.handleDeserializationError(server, err);
          return;
        }
        else {
          JsonObject obj = doc.as<JsonObject>();
          if (obj.containsKey("shadeId")) shadeId = obj["shadeId"];
          if(obj.containsKey("rollingCode")) rollingCode = obj["rollingCode"];
        }
      }
      else if (server.hasArg("shadeId")) {
        shadeId = argInt(server, "shadeId", 0, 255, 255);
        int rc = argInt(server, "rollingCode", 0, 0xFFFF, -1);
        if(rc < 0) { sendError(server, 400, "rollingCode must be between 0 and 65535"); return; }
        rollingCode = rc;
      }
      SomfyShade* shade = nullptr;
      if (shadeId != 255) shade = somfy.getShadeById(shadeId);
      if (!shade) {
        sendError(server, 404, "Shade not found to set rolling code");
      }
      else {
        shade->setRollingCode(rollingCode);
        JsonResponse resp;
        resp.beginResponse(&server, g_content, sizeof(g_content));
        resp.beginObject();
        shade->toJSON(resp);
        resp.endObject();
        resp.endResponse();
      }
    }
    else sendError(server, 405, "Invalid Http method");
  });
  server.on("/setPaired", []() {
    if(!webServer.isAuthenticated(server, true)) return;
    uint8_t shadeId = 255;
    bool paired = false;
    if(server.hasArg("plain")) {
      DynamicJsonDocument doc(512);
      DeserializationError err = deserializeJson(doc, server.arg("plain"));
      if(err) {
          webServer.handleDeserializationError(server, err);
          return;
      }
      else {
        JsonObject obj = doc.as<JsonObject>();
        if (obj.containsKey("shadeId")) shadeId = obj["shadeId"];
        if(obj.containsKey("paired")) paired = obj["paired"];
      }
    }
    else if (server.hasArg("shadeId"))
      shadeId = argInt(server, "shadeId", 0, 255, 255);
    if(server.hasArg("paired"))
      paired = toBoolean(server.arg("paired").c_str(), false);
    SomfyShade* shade = nullptr;
    if (shadeId != 255) shade = somfy.getShadeById(shadeId);
    if (!shade) {
      sendError(server, 404, "Shade not found to pair");
    }
    else {
      shade->paired = paired;
      shade->save();
      JsonResponse resp;
      resp.beginResponse(&server, g_content, sizeof(g_content));
      resp.beginObject();
      shade->toJSON(resp);
      resp.endObject();
      resp.endResponse();
    }
  });
  server.on("/unpairShade", []() {
    if(!webServer.isAuthenticated(server, true)) return;
    HTTPMethod method = server.method();
    if (method == HTTP_PUT || method == HTTP_POST) {
      uint8_t shadeId = 255;
      if (server.hasArg("plain")) {
        // Its coming in the body.
        DynamicJsonDocument doc(512);
        DeserializationError err = deserializeJson(doc, server.arg("plain"));
        if (err) {
          webServer.handleDeserializationError(server, err);
          return;
        }
        else {
          JsonObject obj = doc.as<JsonObject>();
          if (obj.containsKey("shadeId")) shadeId = obj["shadeId"];
        }
      }
      else if (server.hasArg("shadeId"))
        shadeId = argInt(server, "shadeId", 0, 255, 255);
      SomfyShade* shade = nullptr;
      if (shadeId != 255) shade = somfy.getShadeById(shadeId);
      if (!shade) {
        sendError(server, 404, "Shade not found to unpair");
      }
      else {
        if(shade->bitLength == 56)
          shade->sendCommand(somfy_commands::Prog, 7);
        else
          shade->sendCommand(somfy_commands::Prog, 1);
        shade->paired = false;
        shade->save();
        JsonResponse resp;
        resp.beginResponse(&server, g_content, sizeof(g_content));
        resp.beginObject();
        shade->toJSON(resp);
        resp.endObject();
        resp.endResponse();
      }
    }
    else sendError(server, 405, "Invalid Http method");
    });
  server.on("/linkRepeater", []() {
    if(!webServer.isAuthenticated(server, true)) return;
    HTTPMethod method = server.method();
    if (method == HTTP_PUT || method == HTTP_POST) {
      // We are adding a linked repeater.
      uint32_t address = 0;
      if (server.hasArg("plain")) {
        LOG_DLN("Linking a repeater");
        DynamicJsonDocument doc(512);
        DeserializationError err = deserializeJson(doc, server.arg("plain"));
        if (err) {
          webServer.handleDeserializationError(server, err);
          return;
        }
        else {
          JsonObject obj = doc.as<JsonObject>();
          if (obj.containsKey("address")) address = obj["address"];
          else if(obj.containsKey("remoteAddress")) address = obj["remoteAddress"];
        }
      }
      else if(server.hasArg("address"))
        address = atoi(server.arg("address").c_str());
      if(address == 0)
          sendError(server, 400, "No repeater address was supplied.");
      else {
        somfy.linkRepeater(address);
        JsonResponse resp;
        resp.beginResponse(&server, g_content, sizeof(g_content));
        resp.beginArray();
        somfy.toJSONRepeaters(resp);
        resp.endArray();
        resp.endResponse();
      }
    }
    else sendError(server, 405, "Invalid Http method");
  });
  server.on("/unlinkRepeater", []() {
    if(!webServer.isAuthenticated(server, true)) return;
    HTTPMethod method = server.method();
    if (method == HTTP_PUT || method == HTTP_POST) {
      // We are adding a linked repeater.
      uint32_t address = 0;
      if (server.hasArg("plain")) {
        LOG_DLN("Unlinking a repeater");
        DynamicJsonDocument doc(512);
        DeserializationError err = deserializeJson(doc, server.arg("plain"));
        if (err) {
          webServer.handleDeserializationError(server, err);
          return;
        }
        else {
          JsonObject obj = doc.as<JsonObject>();
          if (obj.containsKey("address")) address = obj["address"];
          else if(obj.containsKey("remoteAddress")) address = obj["remoteAddress"];
        }
      }
      else if(server.hasArg("address"))
        address = atoi(server.arg("address").c_str());
      if(address == 0)
          sendError(server, 400, "No repeater address was supplied.");
      else {
        somfy.unlinkRepeater(address);
        JsonResponse resp;
        resp.beginResponse(&server, g_content, sizeof(g_content));
        resp.beginArray();
        somfy.toJSONRepeaters(resp);
        resp.endArray();
        resp.endResponse();
      }
    }
    else sendError(server, 405, "Invalid Http method");
  });
  
  server.on("/unlinkRemote", []() {
  
    if(!webServer.isAuthenticated(server, true)) return;
    HTTPMethod method = server.method();
    if (method == HTTP_PUT || method == HTTP_POST) {
      // We are updating an existing shade by adding a linked remote.
      if (server.hasArg("plain")) {
        DynamicJsonDocument doc(512);
        DeserializationError err = deserializeJson(doc, server.arg("plain"));
        if (err) {
          webServer.handleDeserializationError(server, err);
          return;
        }
        else {
          JsonObject obj = doc.as<JsonObject>();
          if (obj.containsKey("shadeId")) {
            SomfyShade* shade = somfy.getShadeById(obj["shadeId"]);
            if (shade) {
              if (obj.containsKey("remoteAddress")) {
                shade->unlinkRemote(obj["remoteAddress"]);
              }
              else {
                sendError(server, 400, "Remote address not provided.");
                return;
              }
              JsonResponse resp;
              resp.beginResponse(&server, g_content, sizeof(g_content));
              resp.beginObject();
              shade->toJSON(resp);
              resp.endObject();
              resp.endResponse();
            }
            else sendError(server, 404, "Shade Id not found.");
          }
          else { sendError(server, 400, "No shade id was supplied."); return; }
        }
      }
      else sendError(server, 400, "No remote object supplied.");
    }
    else sendError(server, 405, "Invalid Http method");
    });
  server.on("/linkRemote", []() {
    if(!webServer.isAuthenticated(server, true)) return;
    HTTPMethod method = server.method();
    if (method == HTTP_PUT || method == HTTP_POST) {
      // We are updating an existing shade by adding a linked remote.
      if (server.hasArg("plain")) {
        LOG_DLN("Linking a remote");
        DynamicJsonDocument doc(512);
        DeserializationError err = deserializeJson(doc, server.arg("plain"));
        if (err) {
          webServer.handleDeserializationError(server, err);
          return;
        }
        else {
          JsonObject obj = doc.as<JsonObject>();
          if (obj.containsKey("shadeId")) {
            SomfyShade* shade = somfy.getShadeById(obj["shadeId"]);
            if (shade) {
              if (obj.containsKey("remoteAddress")) {
                if (obj.containsKey("rollingCode")) shade->linkRemote(obj["remoteAddress"], obj["rollingCode"]);
                else shade->linkRemote(obj["remoteAddress"]);
              }
              else {
                sendError(server, 400, "Remote address not provided.");
                return;
              }
              JsonResponse resp;
              resp.beginResponse(&server, g_content, sizeof(g_content));
              resp.beginObject();
              shade->toJSON(resp);
              resp.endObject();
              resp.endResponse();
            }
            else sendError(server, 404, "Shade Id not found.");
          }
          else { sendError(server, 400, "No shade id was supplied."); return; }
        }
      }
      else sendError(server, 400, "No remote object supplied.");
    }
    else sendError(server, 405, "Invalid Http method");
    });
  server.on("/linkToGroup", []() {
    if(!webServer.isAuthenticated(server, true)) return;
    HTTPMethod method = server.method();
    if (method == HTTP_PUT || method == HTTP_POST) {
      if (server.hasArg("plain")) {
        LOG_DLN("Linking a shade to a group");
        DynamicJsonDocument doc(512);
        DeserializationError err = deserializeJson(doc, server.arg("plain"));
        if (err) {
          webServer.handleDeserializationError(server, err);
          return;
        }
        else {
          JsonObject obj = doc.as<JsonObject>();
          uint8_t shadeId = obj.containsKey("shadeId") ? obj["shadeId"] : 0;
          uint8_t groupId = obj.containsKey("groupId") ? obj["groupId"] : 0;
          if(groupId == 0) {
            sendError(server, 400, "Group id not provided.");
            return;
          }
          if(shadeId == 0) {
            sendError(server, 400, "Shade id not provided.");
            return;
          }
          SomfyGroup * group = somfy.getGroupById(groupId);
          if(!group) {
            sendError(server, 404, "Group id not found.");
            return;
          }
          SomfyShade * shade = somfy.getShadeById(shadeId);
          if(!shade) {
            sendError(server, 404, "Shade id not found.");
            return;
          }
          group->linkShade(shadeId);
          JsonResponse resp;
          resp.beginResponse(&server, g_content, sizeof(g_content));
          resp.beginObject();
          group->toJSON(resp);
          resp.endObject();
          resp.endResponse();
        }
      }
      else sendError(server, 400, "No linking object supplied.");
    }
    else sendError(server, 405, "Invalid Http method");
  });
  server.on("/unlinkFromGroup", []() {
    if(!webServer.isAuthenticated(server, true)) return;
    HTTPMethod method = server.method();
    if (method == HTTP_PUT || method == HTTP_POST) {
      if (server.hasArg("plain")) {
        LOG_DLN("Unlinking a shade from a group");
        DynamicJsonDocument doc(512);
        DeserializationError err = deserializeJson(doc, server.arg("plain"));
        if (err) {
          switch (err.code()) {
          case DeserializationError::InvalidInput:
            sendError(server, 400, "Invalid JSON payload");
            break;
          case DeserializationError::NoMemory:
            sendError(server, 500, "Out of memory parsing JSON");
            break;
          default:
            sendError(server, 500, "General JSON Deserialization failed");
            break;
          }
        }
        else {
          JsonObject obj = doc.as<JsonObject>();
          uint8_t shadeId = obj.containsKey("shadeId") ? obj["shadeId"] : 0;
          uint8_t groupId = obj.containsKey("groupId") ? obj["groupId"] : 0;
          if(groupId == 0) {
            sendError(server, 400, "Group id not provided.");
            return;
          }
          if(shadeId == 0) {
            sendError(server, 400, "Shade id not provided.");
            return;
          }
          SomfyGroup * group = somfy.getGroupById(groupId);
          if(!group) {
            sendError(server, 404, "Group id not found.");
            return;
          }
          SomfyShade * shade = somfy.getShadeById(shadeId);
          if(!shade) {
            sendError(server, 404, "Shade id not found.");
            return;
          }
          group->unlinkShade(shadeId);
          JsonResponse resp;
          resp.beginResponse(&server, g_content, sizeof(g_content));
          resp.beginObject();
          group->toJSON(resp);
          resp.endObject();
          resp.endResponse();
        }
      }
      else sendError(server, 400, "No unlinking object supplied.");
    }
    else sendError(server, 405, "Invalid Http method");
  });
  server.on("/deleteRoom", []() {
    if(!webServer.isAuthenticated(server, true)) return;
    HTTPMethod method = server.method();
    uint8_t roomId = 0;
    if (method == HTTP_GET || method == HTTP_PUT || method == HTTP_POST) {
      if (server.hasArg("roomId")) {
        roomId = argInt(server, "roomId", 0, 255, 255);
      }
      else if (server.hasArg("plain")) {
        LOG_DLN("Deleting a Room");
        DynamicJsonDocument doc(256);
        DeserializationError err = deserializeJson(doc, server.arg("plain"));
        if (err) {
          webServer.handleDeserializationError(server, err);
          return;
        }
        else {
          JsonObject obj = doc.as<JsonObject>();
          if (obj.containsKey("roomId")) roomId = obj["roomId"];
          else { sendError(server, 400, "No room id was supplied."); return; }
        }
      }
      else { sendError(server, 400, "No room object supplied."); return; }
    }
    SomfyRoom* room = somfy.getRoomById(roomId);
    if (!room) sendError(server, 404, "Room with the specified id not found.");
    else {
      somfy.deleteRoom(roomId);
      server.send(200, _encoding_json, F("{\"status\":\"SUCCESS\",\"desc\":\"Room deleted.\"}"));
    }
    });
  server.on("/deleteShade", []() {
    if(!webServer.isAuthenticated(server, true)) return;
    HTTPMethod method = server.method();
    uint8_t shadeId = 255;
    if (method == HTTP_GET || method == HTTP_PUT || method == HTTP_POST) {
      if (server.hasArg("shadeId")) {
        shadeId = argInt(server, "shadeId", 0, 255, 255);
      }
      else if (server.hasArg("plain")) {
        LOG_DLN("Deleting a shade");
        DynamicJsonDocument doc(256);
        DeserializationError err = deserializeJson(doc, server.arg("plain"));
        if (err) {
          webServer.handleDeserializationError(server, err);
          return;
        }
        else {
          JsonObject obj = doc.as<JsonObject>();
          if (obj.containsKey("shadeId")) shadeId = obj["shadeId"];
          else { sendError(server, 400, "No shade id was supplied."); return; }
        }
      }
      else { sendError(server, 400, "No shade object supplied."); return; }
    }
    SomfyShade* shade = somfy.getShadeById(shadeId);
    if (!shade) sendError(server, 404, "Shade with the specified id not found.");
    else if(shade->isInGroup()) {
      sendError(server, 400, "This shade is a member of a group and cannot be deleted.");
    }
    else {
      somfy.deleteShade(shadeId);
      server.send(200, _encoding_json, F("{\"status\":\"SUCCESS\",\"desc\":\"Shade deleted.\"}"));
    }
    });
  server.on("/deleteGroup", []() {
    if(!webServer.isAuthenticated(server, true)) return;
    HTTPMethod method = server.method();
    uint8_t groupId = 255;
    if (method == HTTP_GET || method == HTTP_PUT || method == HTTP_POST) {
      if (server.hasArg("groupId")) {
        groupId = argInt(server, "groupId", 0, 255, 255);
      }
      else if (server.hasArg("plain")) {
        LOG_DLN("Deleting a group");
        DynamicJsonDocument doc(256);
        DeserializationError err = deserializeJson(doc, server.arg("plain"));
        if (err) {
          webServer.handleDeserializationError(server, err);
          return;
        }
        else {
          JsonObject obj = doc.as<JsonObject>();
          if (obj.containsKey("groupId")) groupId = obj["groupId"];
          else { sendError(server, 400, "No group id was supplied."); return; }
        }
      }
      else { sendError(server, 400, "No group object supplied."); return; }
    }
    SomfyGroup * group = somfy.getGroupById(groupId);
    if (!group) sendError(server, 404, "Group with the specified id not found.");
    else {
      somfy.deleteGroup(groupId);
      server.send(200, _encoding_json, F("{\"status\":\"SUCCESS\",\"desc\":\"Group deleted.\"}"));
    }
    });
  server.on("/updateFirmware", HTTP_POST, []() {
    bool rejected;
    bool uploaded = takeUploadResult(&rejected);
    if(!webServer.isAuthenticated(server, true)) return;
    if(rejected) {
      sendError(server, 409, "An update is already in progress");
      return;
    }
    if(Update.hasError() || !uploaded) {
      sendError(server, 500, "Error updating firmware");
      return;
    }
    server.send(200, _encoding_json, F("{\"status\":\"SUCCESS\",\"desc\":\"Successfully updated firmware\"}"));
    rebootDelay.reboot = true;
    rebootDelay.rebootTime = millis() + 500;
    }, []() {
      HTTPUpload& upload = server.upload();
      if(upload.status != UPLOAD_FILE_START && !webServer.uploadAuthorized) return;
      if (upload.status == UPLOAD_FILE_START) {
        LOG_IF("Update: %s - %d\n", upload.filename.c_str(), upload.totalSize);
        webServer.beginFlashUpload(server, U_FLASH);
      }
      else if(upload.status == UPLOAD_FILE_ABORTED) {
        LOG_EF("Upload of %s aborted\n", upload.filename.c_str());
        webServer.abortFlashUpload();
      }
      else if (upload.status == UPLOAD_FILE_WRITE) {
        /* flashing firmware to ESP*/
        if (Update.write(upload.buf, upload.currentSize) != upload.currentSize) {
          Update.printError(Serial);
          LOG_EF("Upload of %s aborted invalid size %d\n", upload.filename.c_str(), upload.currentSize);
          webServer.abortFlashUpload();
        }
        else webServer.updateUploadDigest(upload.buf, upload.currentSize);
      }
      else if (upload.status == UPLOAD_FILE_END) {
        if(!webServer.verifyUploadDigest(server)) webServer.abortFlashUpload();
        else if (Update.end(true)) { //true to set the size to the current progress
          LOG_IF("Update Success: %u\nRebooting...\n", upload.totalSize);
          webServer.uploadSuccess = true;
        }
        else {
          Update.printError(Serial);
          webServer.abortFlashUpload();
        }
      }
      esp_task_wdt_reset();
    });
  server.on("/updateShadeConfig", HTTP_POST, []() {
    bool uploaded = takeUploadResult();
    if(!webServer.isAuthenticated(server, true)) return;
    server.sendHeader("Connection", "close");
    LittleFS.remove("/shades.tmp");
    if(git.lockFS) {
      sendError(server, 409, "Filesystem update in progress");
      return;
    }
    if(!uploaded) {
      sendError(server, 400, "Invalid shade configuration file");
      return;
    }
    server.send(200, _encoding_json, F("{\"status\":\"SUCCESS\",\"desc\":\"Shade configuration loaded\"}"));
    }, []() {
      HTTPUpload& upload = server.upload();
      if(upload.status != UPLOAD_FILE_START && !webServer.uploadAuthorized) return;
      if (upload.status == UPLOAD_FILE_START) {
        webServer.uploadSuccess = false;
        webServer.uploadAuthorized = webServer.hasValidToken(server, true) && !git.lockFS;
        if(!webServer.uploadAuthorized) return;
        LOG_IF("Update: shades.cfg\n");
        File fup = LittleFS.open("/shades.tmp", "w");
        fup.close();
      }
      else if (upload.status == UPLOAD_FILE_WRITE) appendShadesTmp(upload);
      else if (upload.status == UPLOAD_FILE_ABORTED) LittleFS.remove("/shades.tmp"); // le gestionnaire final ne sera pas appelé
      else if (upload.status == UPLOAD_FILE_END) {
        // Le fichier n'est chargé que s'il est valide, puis persisté pour que shades.cfg reflète l'état en mémoire.
        if(somfy.loadShadesFile("/shades.tmp")) {
          somfy.commit();
          webServer.uploadSuccess = true;
        }
      }
    });
  server.on("/updateApplication", HTTP_POST, []() {
    bool rejected;
    bool uploaded = takeUploadResult(&rejected);
    if(!webServer.isAuthenticated(server, true)) return;
    server.sendHeader("Connection", "close");
    if(rejected) {
      sendError(server, 409, "An update is already in progress");
      return;
    }
    if(Update.hasError() || !uploaded) {
      sendError(server, 500, "Error updating application");
      return;
    }
    server.send(200, _encoding_json, F("{\"status\":\"SUCCESS\",\"desc\":\"Successfully updated application\"}"));
    rebootDelay.reboot = true;
    rebootDelay.rebootTime = millis() + 500;
    }, []() {
      HTTPUpload& upload = server.upload();
      if(upload.status != UPLOAD_FILE_START && !webServer.uploadAuthorized) return;
      if (upload.status == UPLOAD_FILE_START) {
        LOG_IF("Update: %s %d\n", upload.filename.c_str(), upload.totalSize);
        webServer.beginFlashUpload(server, U_SPIFFS);
      }
      else if(upload.status == UPLOAD_FILE_ABORTED) {
        LOG_EF("Upload of %s aborted\n", upload.filename.c_str());
        webServer.abortFlashUpload();
        webServer.endFilesystemUpload();
      }
      else if (upload.status == UPLOAD_FILE_WRITE) {
        /* flashing littlefs to ESP*/
        if (Update.write(upload.buf, upload.currentSize) != upload.currentSize) {
          Update.printError(Serial);
          LOG_EF("Upload of %s aborted invalid size %d\n", upload.filename.c_str(), upload.currentSize);
          webServer.abortFlashUpload();
          webServer.endFilesystemUpload();
        }
        else webServer.updateUploadDigest(upload.buf, upload.currentSize);
      }
      else if (upload.status == UPLOAD_FILE_END) {
        if(!webServer.verifyUploadDigest(server)) {
          webServer.abortFlashUpload();
          webServer.endFilesystemUpload();
        }
        else if (Update.end(true)) { //true to set the size to the current progress
          webServer.uploadSuccess = true;
          LOG_IF("Update Success: %u\nRebooting...\n", upload.totalSize);
          webServer.endFilesystemUpload();
        }
        else {
          Update.printError(Serial);
          webServer.abortFlashUpload();
          webServer.endFilesystemUpload();
        }
      }
      esp_task_wdt_reset();
    });
  server.on("/scanaps", []() {
    if(!webServer.isAuthenticated(server, true)) return;
    esp_task_wdt_reset();
    
    esp_task_wdt_delete(NULL);
    if(net.softAPOpened) WiFi.disconnect(false);
    int n = WiFi.scanNetworks(false, true);
    esp_task_wdt_add(NULL);
    
    LOG_D("Scanned ");
    LOG_D(n);
    LOG_DLN(" networks");
    // Ok we need to chunk this response as well.
    JsonResponse resp;
    resp.beginResponse(&server, g_content, sizeof(g_content));
    resp.beginObject();
    resp.beginObject("connected");
    resp.addElem("name", settings.WIFI.ssid);
    resp.addElem("passphrase", strlen(settings.WIFI.passphrase) > 0 ? SECRET_MASK : ""); // Masquée comme ailleurs.
    resp.addElem("strength", (int32_t)WiFi.RSSI());
    resp.addElem("channel", (int32_t)WiFi.channel());
    resp.endObject();
    resp.beginArray("accessPoints");
    for(int i = 0; i < n; ++i) {
      if(WiFi.SSID(i).length() == 0 || WiFi.RSSI(i) < -95) continue; // Ignore hidden and weak networks that we cannot connect to anyway.
      resp.beginObject();
      resp.addElem("name", WiFi.SSID(i).c_str());
      resp.addElem("channel", (int32_t)WiFi.channel(i));
      resp.addElem("strength", (int32_t)WiFi.RSSI(i));
      resp.addElem("macAddress", WiFi.BSSIDstr(i).c_str());
      resp.endObject();
    }
    resp.endArray();
    resp.endObject();
    resp.endResponse();
    });
  server.on("/reboot", []() { webServer.handleReboot(server);});
  server.on("/saveSecurity", []() {
    if(!webServer.isAuthenticated(server, true)) return;
    DynamicJsonDocument doc(512);
    DeserializationError err = deserializeJson(doc, server.arg("plain"));
    if (err) {
      webServer.handleDeserializationError(server, err);
      return;
    }
    else {
      JsonObject obj = doc.as<JsonObject>();
      HTTPMethod method = server.method();
      if (method == HTTP_POST || method == HTTP_PUT) {
        // Réglages appliqués sur une copie : un type sans identifiant valide verrouillerait l'appareil.
        SecuritySettings sec = settings.Security;
        if(!sec.fromJSON(obj)) {
          sendError(server, 400, "Invalid security settings");
          return;
        }
        settings.Security = sec;
        settings.Security.save();
        char token[65];
        webServer.createAPIToken(server.client().remoteIP(), token);
        DynamicJsonDocument sdoc(1024);
        JsonObject sobj = sdoc.to<JsonObject>();
        settings.Security.toJSON(sobj);
        sobj["apiKey"] = token;
        serializeJson(sdoc, g_content);
        server.send(200, _encoding_json, g_content);
      }
      else {
        sendError(server, 405, "Invalid Http method");
      }
    }
    });
  server.on("/getSecurity", []() {
    if(!webServer.isAuthenticated(server, true)) return;
    DynamicJsonDocument doc(512);
    JsonObject obj = doc.to<JsonObject>();
    settings.Security.toJSON(obj);
    serializeJson(doc, g_content);
    server.send(200, _encoding_json, g_content);
    });
  server.on("/saveRadio", []() {
    if(!webServer.isAuthenticated(server, true)) return;
    DynamicJsonDocument doc(512);
    DeserializationError err = deserializeJson(doc, server.arg("plain"));
    if (err) {
      webServer.handleDeserializationError(server, err);
      return;
    }
    else {
      JsonObject obj = doc.as<JsonObject>();
      HTTPMethod method = server.method();
      if (method == HTTP_POST || method == HTTP_PUT) {
        const char *conflict = somfy.radioPinConflict(obj);
        if(conflict) {
          snprintf(g_content, sizeof(g_content), "{\"status\":\"ERROR\",\"desc\":\"%s\"}", conflict);
          server.send(400, _encoding_json, g_content);
          return;
        }
        transceiver_config_t before = somfy.transceiver.config;
        somfy.transceiver.fromJSON(obj);
        somfy.transceiver.save();
        // SPI.begin est sans effet une fois le bus initialisé : un changement de broches SPI n'est
        // pris en compte qu'après redémarrage.
        if(before.SCKPin != somfy.transceiver.config.SCKPin || before.MOSIPin != somfy.transceiver.config.MOSIPin ||
           before.MISOPin != somfy.transceiver.config.MISOPin || before.CSNPin != somfy.transceiver.config.CSNPin) {
          LOG_ILN("Rebooting ESP for new SPI pin settings...");
          rebootDelay.reboot = true;
          rebootDelay.rebootTime = millis() + 1000;
        }
        JsonResponse resp;
        resp.beginResponse(&server, g_content, sizeof(g_content));
        resp.beginObject();
        somfy.transceiver.toJSON(resp);
        resp.endObject();
        resp.endResponse();
      }
      else {
        sendError(server, 405, "Invalid Http method");
      }
    }
    });
  server.on("/getRadio", []() {
    if(!webServer.isAuthenticated(server, false)) return;
    JsonResponse resp;
    resp.beginResponse(&server, g_content, sizeof(g_content));
    resp.beginObject();
    somfy.transceiver.toJSON(resp);
    resp.endObject();
    resp.endResponse();
    });
  server.on("/sendRemoteCommand", []() {
    if(!webServer.isAuthenticated(server, true)) return;
    HTTPMethod method = server.method();
    if (method == HTTP_GET || method == HTTP_PUT || method == HTTP_POST) {
      somfy_frame_t frame;
      uint8_t repeats = 0;
      // Sans commande, frame.cmd (non initialisé) aurait émis un octet de pile quelconque : refusé plus bas.
      String scmd;
      if (server.hasArg("address")) {
        frame.remoteAddress = atoi(server.arg("address").c_str());
        if (server.hasArg("encKey")) frame.encKey = atoi(server.arg("encKey").c_str());
        scmd = server.arg("command");
        if (server.hasArg("rcode")) frame.rollingCode = atoi(server.arg("rcode").c_str());
        if (server.hasArg("repeats")) repeats = atoi(server.arg("repeats").c_str());
      }
      else if (server.hasArg("plain")) {
        StaticJsonDocument<256> doc;
        DeserializationError err = deserializeJson(doc, server.arg("plain"));
        if (err) {
          webServer.handleDeserializationError(server, err);
          return;
        }
        else {
          JsonObject obj = doc.as<JsonObject>();
          if (obj.containsKey("address")) frame.remoteAddress = obj["address"];
          if (obj.containsKey("command")) scmd = obj["command"].as<String>();
          if (obj.containsKey("repeats")) repeats = obj["repeats"];
          if (obj.containsKey("rcode")) frame.rollingCode = obj["rcode"];
          if (obj.containsKey("encKey")) frame.encKey = obj["encKey"];
        }
      }
      if (frame.remoteAddress > 0 && frame.rollingCode > 0 && scmd.length() > 0) {
        frame.cmd = translateSomfyCommand(scmd);
        somfy.sendFrame(frame, repeats);
        server.send(200, _encoding_json, F("{\"status\":\"SUCCESS\",\"desc\":\"Command Sent\"}"));
      }
      else
        sendError(server, 400, "No address, rolling code or command provided");
    }
    else sendError(server, 405, "Invalid Http method");
    });
  server.on("/setgeneral", []() {
    if(!webServer.isAuthenticated(server, true)) return;
    DynamicJsonDocument doc(512);
    
    LOG_D("Plain: ");
    LOG_D(server.method());
    LOG_DLN(server.arg("plain"));
    DeserializationError err = deserializeJson(doc, server.arg("plain"));
    if (err) {
      webServer.handleDeserializationError(server, err);
      return;
    }
    else {
      JsonObject obj = doc.as<JsonObject>();
      HTTPMethod method = server.method();
      if (method == HTTP_POST || method == HTTP_PUT) {
        // Parse out all the inputs.
        if (obj.containsKey("hostname") || obj.containsKey("ssdpBroadcast") || obj.containsKey("checkForUpdate")) {
          bool checkForUpdate = settings.checkForUpdate;
          if(!settings.fromJSON(obj)) {
            sendError(server, 400, "Invalid host name");
            return;
          }
          settings.save();
          if(settings.checkForUpdate != checkForUpdate) git.emitUpdateCheck();
          if(obj.containsKey("hostname")) net.updateHostname();
        }
        if (obj.containsKey("ntpServer") || obj.containsKey("posixZone")) {
          settings.NTP.fromJSON(obj);
          settings.NTP.save();
        }
        server.send(200, "application/json", "{\"status\":\"OK\",\"desc\":\"Successfully set General Settings\"}");
      }
      else {
        sendError(server, 405, "Invalid Http method");
      }
    }
    });
  server.on("/setNetwork", []() {
    if(!webServer.isAuthenticated(server, true)) return;
    DynamicJsonDocument doc(1024);
    DeserializationError err = deserializeJson(doc, server.arg("plain"));
    if (err) {
      webServer.handleDeserializationError(server, err);
      return;
    }
    else {
      JsonObject obj = doc.as<JsonObject>();
      HTTPMethod method = server.method();
      if (method == HTTP_POST || method == HTTP_PUT) {
        // Parse out all the inputs.
        bool reboot = false;
        if(obj.containsKey("connType") && obj["connType"].as<uint8_t>() != static_cast<uint8_t>(settings.connType)) {
          settings.connType = static_cast<conn_types_t>(obj["connType"].as<uint8_t>());
          settings.save();
          reboot = true;
        }
        if(obj.containsKey("wifi")) {
          JsonObject objWifi = obj["wifi"];
          if(settings.connType == conn_types_t::wifi) {
            if(objWifi.containsKey("ssid") && objWifi["ssid"].as<String>().compareTo(settings.WIFI.ssid) != 0) {
              if(WiFi.softAPgetStationNum() == 0) reboot = true;
            }
            if(objWifi.containsKey("passphrase") && objWifi["passphrase"].as<String>().compareTo(SECRET_MASK) != 0 && objWifi["passphrase"].as<String>().compareTo(settings.WIFI.passphrase) != 0) {
              if(WiFi.softAPgetStationNum() == 0) reboot = true;
            }
          }
          settings.WIFI.fromJSON(objWifi);
          settings.WIFI.save();
        }
        if(obj.containsKey("ethernet"))
        {
          JsonObject objEth = obj["ethernet"];
          // This is an ethernet connection so if anything changes we need to reboot.
          if(settings.connType == conn_types_t::ethernet || settings.connType == conn_types_t::ethernetpref)
            reboot = true;
          settings.Ethernet.fromJSON(objEth);
          settings.Ethernet.save();
        }
        if (reboot) {
          LOG_ILN("Rebooting ESP for new Network settings...");
          rebootDelay.reboot = true;
          rebootDelay.rebootTime = millis() + 1000;
        }
        server.send(200, "application/json", "{\"status\":\"OK\",\"desc\":\"Successfully set Network Settings\"}");
      }
      else {
        sendError(server, 405, "Invalid Http method");
      }
    }
  });
  server.on("/setIP", []() {
    if(!webServer.isAuthenticated(server, true)) return;
    LOG_DLN("Setting IP...");
    DynamicJsonDocument doc(1024);
    DeserializationError err = deserializeJson(doc, server.arg("plain"));
    if (err) {
      webServer.handleDeserializationError(server, err);
      return;
    }
    else {
      JsonObject obj = doc.as<JsonObject>();
      HTTPMethod method = server.method();
      if (method == HTTP_POST || method == HTTP_PUT) {
        settings.IP.fromJSON(obj);
        settings.IP.save();
        server.send(200, "application/json", "{\"status\":\"OK\",\"desc\":\"Successfully set Network Settings\"}");
      }
      else {
        sendError(server, 405, "Invalid Http method");
      }
    }
  });
  server.on("/connectwifi", []() {
    if(!webServer.isAuthenticated(server, true)) return;
    LOG_DLN("Settings WIFI connection...");
    DynamicJsonDocument doc(512);
    DeserializationError err = deserializeJson(doc, server.arg("plain"));
    if (err) {
      webServer.handleDeserializationError(server, err);
      return;
    }
    else {
      JsonObject obj = doc.as<JsonObject>();
      HTTPMethod method = server.method();
      //LOG_D(F("HTTP Method: "));
      //LOG_DLN(server.method());
      if (method == HTTP_POST || method == HTTP_PUT) {
        String ssid = "";
        String passphrase = "";
        if (obj.containsKey("ssid")) ssid = obj["ssid"].as<String>();
        if (obj.containsKey("passphrase")) passphrase = obj["passphrase"].as<String>();
        if (passphrase.compareTo(SECRET_MASK) == 0) passphrase = settings.WIFI.passphrase;
        bool reboot = false;
        if (ssid.compareTo(settings.WIFI.ssid) != 0) reboot = true;
        if (passphrase.compareTo(settings.WIFI.passphrase) != 0) reboot = true;
        if (!settings.WIFI.ssidExists(ssid.c_str()) && ssid.length() > 0) {
          server.send(400, _encoding_json, "{\"status\":\"ERROR\",\"desc\":\"WiFi Network Does not exist\"}");
        }
        else {
          SETCHARPROP(settings.WIFI.ssid, ssid.c_str(), sizeof(settings.WIFI.ssid));
          SETCHARPROP(settings.WIFI.passphrase, passphrase.c_str(), sizeof(settings.WIFI.passphrase));
          settings.WIFI.save();
          settings.WIFI.print();
          server.send(200, _encoding_json, "{\"status\":\"OK\",\"desc\":\"Successfully set server connection\"}");
          if (reboot) {
            LOG_ILN("Rebooting ESP for new WiFi settings...");
            rebootDelay.reboot = true;
            rebootDelay.rebootTime = millis() + 1000;
          }
        }
      }
      else {
        sendError(server, 405, "Invalid Http method");
      }
    }
    });
  server.on("/modulesettings", []() {
    if(!webServer.isAuthenticated(server, false)) return;
    JsonResponse resp;
    resp.beginResponse(&server, g_content, sizeof(g_content));
    resp.beginObject();
    resp.addElem("fwVersion", settings.fwVersion.name);
    settings.toJSON(resp);
    settings.NTP.toJSON(resp);
    resp.endObject();
    resp.endResponse();
    /*
    DynamicJsonDocument doc(512);
    JsonObject obj = doc.to<JsonObject>();
    doc["fwVersion"] = settings.fwVersion.name;
    settings.toJSON(obj);
    //settings.Ethernet.toJSON(obj);
    //settings.WIFI.toJSON(obj);
    settings.NTP.toJSON(obj);
    serializeJson(doc, g_content);
    server.send(200, _encoding_json, g_content);
    */
    });
  server.on("/networksettings", []() {
    if(!webServer.isAuthenticated(server, false)) return;
    JsonResponse resp;
    resp.beginResponse(&server, g_content, sizeof(g_content));
    resp.beginObject();
    settings.toJSON(resp);
    resp.addElem("fwVersion", settings.fwVersion.name);
    resp.beginObject("ethernet");
    settings.Ethernet.toJSON(resp);
    resp.endObject();
    resp.beginObject("wifi");
    settings.WIFI.toJSON(resp, webServer.hasValidToken(server, true));
    resp.endObject();
    resp.beginObject("ip");
    settings.IP.toJSON(resp);
    resp.endObject();
    resp.endObject();
    resp.endResponse();
    
    /*
    DynamicJsonDocument doc(2048);
    JsonObject obj = doc.to<JsonObject>();
    doc["fwVersion"] = settings.fwVersion.name;
    settings.toJSON(obj);
    JsonObject eth = obj.createNestedObject("ethernet");
    settings.Ethernet.toJSON(eth);
    JsonObject wifi = obj.createNestedObject("wifi");
    settings.WIFI.toJSON(wifi);
    JsonObject ip = obj.createNestedObject("ip");
    settings.IP.toJSON(ip);
    serializeJson(doc, g_content);
    server.send(200, _encoding_json, g_content);
    */
    });
  server.on("/connectmqtt", []() {
    if(!webServer.isAuthenticated(server, true)) return;
    DynamicJsonDocument doc(1024);
    DeserializationError err = deserializeJson(doc, server.arg("plain"));
    if (err) {
      webServer.handleDeserializationError(server, err);
      return;
    }
    else {
      JsonObject obj = doc.as<JsonObject>();
      HTTPMethod method = server.method();
      LOG_I("Saving MQTT ");
      LOG_I(F("HTTP Method: "));
      LOG_ILN(server.method());
      if (method == HTTP_POST || method == HTTP_PUT) {
        mqtt.reset();
        settings.MQTT.fromJSON(obj);
        settings.MQTT.save();
        JsonResponse resp;
        resp.beginResponse(&server, g_content, sizeof(g_content));
        resp.beginObject();
        settings.MQTT.toJSON(resp);
        resp.endObject();
        resp.endResponse();
        /*
        DynamicJsonDocument sdoc(1024);
        JsonObject sobj = sdoc.to<JsonObject>();
        settings.MQTT.toJSON(sobj);
        serializeJson(sdoc, g_content);
        server.send(200, _encoding_json, g_content);
        */
      }
      else {
        sendError(server, 405, "Invalid Http method");
      }
    }
    });
  server.on("/mqttsettings", []() {
    if(!webServer.isAuthenticated(server, false)) return;
    JsonResponse resp;
    resp.beginResponse(&server, g_content, sizeof(g_content));
    resp.beginObject();
    settings.MQTT.toJSON(resp);
    resp.endObject();
    resp.endResponse();
    
    /*
    DynamicJsonDocument doc(1024);
    JsonObject obj = doc.to<JsonObject>();
    settings.MQTT.toJSON(obj);
    serializeJson(doc, g_content);
    server.send(200, _encoding_json, g_content);
    */
    });
  server.on("/roomSortOrder", []() {
    if(!webServer.isAuthenticated(server, true)) return;
    DynamicJsonDocument doc(512);
    LOG_D("Plain: ");
    LOG_D(server.method());
    LOG_DLN(server.arg("plain"));
    DeserializationError err = deserializeJson(doc, server.arg("plain"));
    if (err) {
      webServer.handleDeserializationError(server, err);
      return;
    }
    else {
      JsonArray arr = doc.as<JsonArray>();
      HTTPMethod method = server.method();
      if (method == HTTP_POST || method == HTTP_PUT) {
        // Parse out all the inputs.
        uint8_t order = 0;
        for(JsonVariant v : arr) {
          uint8_t roomId = v.as<uint8_t>();
          if (roomId != 0) {
            SomfyRoom *room = somfy.getRoomById(roomId);
            if(room) room->sortOrder = order++;
          }
        }
        somfy.isDirty = true;
        server.send(200, "application/json", "{\"status\":\"OK\",\"desc\":\"Successfully set room order\"}");
      }
      else {
        sendError(server, 405, "Invalid Http method");
      }
    }
  });
  server.on("/shadeSortOrder", []() {
    if(!webServer.isAuthenticated(server, true)) return;
    DynamicJsonDocument doc(512);
    LOG_D("Plain: ");
    LOG_D(server.method());
    LOG_DLN(server.arg("plain"));
    DeserializationError err = deserializeJson(doc, server.arg("plain"));
    if (err) {
      webServer.handleDeserializationError(server, err);
      return;
    }
    else {
      JsonArray arr = doc.as<JsonArray>();
      HTTPMethod method = server.method();
      if (method == HTTP_POST || method == HTTP_PUT) {
        // Parse out all the inputs.
        uint8_t order = 0;
        for(JsonVariant v : arr) {
          uint8_t shadeId = v.as<uint8_t>();
          if (shadeId != 255) {
            SomfyShade *shade = somfy.getShadeById(shadeId);
            if(shade) shade->sortOrder = order++;
          }
        }
        somfy.isDirty = true;
        server.send(200, "application/json", "{\"status\":\"OK\",\"desc\":\"Successfully set shade order\"}");
      }
      else {
        sendError(server, 405, "Invalid Http method");
      }
    }
  });
  server.on("/groupSortOrder", []() {
    if(!webServer.isAuthenticated(server, true)) return;
    DynamicJsonDocument doc(512);
    LOG_D("Plain: ");
    LOG_D(server.method());
    LOG_DLN(server.arg("plain"));
    DeserializationError err = deserializeJson(doc, server.arg("plain"));
    if (err) {
      webServer.handleDeserializationError(server, err);
      return;
    }
    else {
      JsonArray arr = doc.as<JsonArray>();
      HTTPMethod method = server.method();
      if (method == HTTP_POST || method == HTTP_PUT) {
        // Parse out all the inputs.
        uint8_t order = 0;
        for(JsonVariant v : arr) {
          uint8_t groupId = v.as<uint8_t>();
          if (groupId != 255) {
            SomfyGroup *group = somfy.getGroupById(groupId);
            if(group) group->sortOrder = order++;
          }
        }
        somfy.isDirty = true;
        server.send(200, "application/json", "{\"status\":\"OK\",\"desc\":\"Successfully set group order\"}");
      }
      else {
        sendError(server, 405, "Invalid Http method");
      }
    }
  });  
  server.on("/beginFrequencyScan", []() {
    if(!webServer.isAuthenticated(server, true)) return;
    somfy.transceiver.beginFrequencyScan();
    JsonResponse resp;
    resp.beginResponse(&server, g_content, sizeof(g_content));
    resp.beginObject();
    somfy.transceiver.toJSON(resp);
    resp.endObject();
    resp.endResponse();
    /*
    DynamicJsonDocument doc(1024);
    JsonObject obj = doc.to<JsonObject>();
    somfy.transceiver.toJSON(obj);
    serializeJson(doc, g_content);
    server.send(200, _encoding_json, g_content);
    */
  });
  server.on("/endFrequencyScan", []() {
    if(!webServer.isAuthenticated(server, true)) return;
    somfy.transceiver.endFrequencyScan();
    JsonResponse resp;
    resp.beginResponse(&server, g_content, sizeof(g_content));
    resp.beginObject();
    somfy.transceiver.toJSON(resp);
    resp.endObject();
    resp.endResponse();
    /*
    DynamicJsonDocument doc(1024);
    JsonObject obj = doc.to<JsonObject>();
    somfy.transceiver.toJSON(obj);
    serializeJson(doc, g_content);
    server.send(200, _encoding_json, g_content);
    */
  });
  server.on("/recoverFilesystem", []() {
    if(!webServer.isAuthenticated(server, true)) return;
    if(git.status == GIT_UPDATING || git.status == GIT_AWAITING_RECOVERY)
      server.send(200, "application/json", "{\"status\":\"OK\",\"desc\":\"Filesystem is updating.  Please wait!!!\"}");
    // GitUpdater::loop() ne tourne qu'avec une connexion établie et le point d'accès de secours fermé.
    else if(git.status != GIT_STATUS_READY || !net.connected() || net.softAPOpened)
      server.send(200, "application/json", "{\"status\":\"ERROR\",\"desc\":\"Cannot recover file system at this time.\"}");
    else {
      // Le téléchargement (plusieurs dizaines de secondes) se fait dans GitUpdater::loop(), comme une mise
      // à jour : exécuté ici, il rappelait handleClient() pendant le traitement de cette même requête.
      git.status = GIT_AWAITING_RECOVERY;
      server.send(200, "application/json", "{\"status\":\"OK\",\"desc\":\"Recovering filesystem from github please wait!!!\"}");
    }
  });
  server.begin();
  apiServer.begin();
}
