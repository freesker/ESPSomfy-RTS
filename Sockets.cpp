#include <Arduino.h>
#include <ArduinoJson.h>
#include <WebSocketsServer.h>
#include <esp_task_wdt.h>
#include "Log.h"
#include "Sockets.h"
#include "ConfigSettings.h"
#include "Somfy.h"
#include "Network.h"
#include "GitOTA.h"
#include "Web.h"

extern ConfigSettings settings;
extern Web webServer;
extern Network net;
extern SomfyShadeController somfy;
extern SocketEmitter sockEmit;
extern GitUpdater git;


WebSocketsServer sockServer = WebSocketsServer(8080);

#define MAX_SOCK_RESPONSE 2048
static char g_response[MAX_SOCK_RESPONSE];

bool room_t::isJoined(uint8_t num) {
  for(uint8_t i = 0; i < sizeof(this->clients); i++) { 
    if(this->clients[i] == num) return true; 
  } 
  return false; 
}
bool room_t::join(uint8_t num) {
  if(this->isJoined(num)) return true; 
  for(uint8_t i = 0; i < sizeof(this->clients); i++) { 
    if(this->clients[i] == 255) { 
      this->clients[i] = num; 
      return true; 
    } 
  }
  return false;  
}
bool room_t::leave(uint8_t num) { 
  if(!this->isJoined(num)) return false; 
  for(uint8_t i = 0; i < sizeof(this->clients); i++) { 
    if(this->clients[i] == num) this->clients[i] = 255; 
  } 
  return true;
}
void room_t::clear() {
  memset(this->clients, 255, sizeof(this->clients));
}
uint8_t room_t::activeClients() {
  uint8_t n = 0;
  for(uint8_t i = 0; i < sizeof(this->clients); i++) {
    if(this->clients[i] != 255) n++;
  }
  return n;
}
/*********************************************************************
 * ClientSocketEvent class members
 ********************************************************************/
/*
void ClientSocketEvent::prepareMessage(const char *evt, const char *payload) {
  if(strlen(payload) + 5 >= sizeof(this->msg)) LOG_DF("Socket buffer overflow %d > 2048\n", strlen(payload) + 5 + strlen(evt));
    snprintf(this->msg, sizeof(this->msg), "42[%s,%s]", evt, payload);
}
void ClientSocketEvent::prepareMessage(const char *evt, JsonDocument &doc) {
  memset(this->msg, 0x00, sizeof(this->msg));
  snprintf(this->msg, sizeof(this->msg), "42[%s,", evt);
  serializeJson(doc, &this->msg[strlen(this->msg)], sizeof(this->msg) - strlen(this->msg) - 2);
  strcat(this->msg, "]");
}
*/

/*********************************************************************
 * SocketEmitter class members
 ********************************************************************/
void SocketEmitter::startup() {
  
}
// Le handshake WebSocket n'est pas soumis à CORS : une page tierce ouverte sur le LAN pourrait
// écouter l'état complet de l'appareil. L'en-tête Origin, s'il est présent, doit désigner l'hôte
// contacté (les en-têtes arrivent un par un, Host précède Origin dans tous les navigateurs).
static String wsHostHeader;
static bool validateSocketHeader(String name, String value) {
  if(name.equalsIgnoreCase("Host")) {
    wsHostHeader = value;
    int colon = wsHostHeader.indexOf(':');
    if(colon >= 0) wsHostHeader = wsHostHeader.substring(0, colon);
    return true;
  }
  if(!name.equalsIgnoreCase("Origin")) return true;
  // Le Host retenu ne sert qu'au handshake en cours : il est consommé ici pour qu'un Origin reçu
  // avant le Host d'un handshake suivant ne soit pas comparé à une valeur périmée.
  String host = wsHostHeader;
  wsHostHeader = "";
  int ndx = value.indexOf("://");
  if(ndx < 0) return false;
  String origin = value.substring(ndx + 3);
  int end = origin.indexOf('/');
  if(end >= 0) origin = origin.substring(0, end);
  int colon = origin.indexOf(':');
  if(colon >= 0) origin = origin.substring(0, colon);
  if(origin.length() == 0) return false;
  if(host.length() > 0 && origin.equalsIgnoreCase(host)) return true;
  if(origin.equalsIgnoreCase(settings.hostname) || origin.equalsIgnoreCase(String(settings.hostname) + ".local")) return true;
  if(origin.equals(WiFi.localIP().toString()) || origin.equals(WiFi.softAPIP().toString()) || origin.equals(ETH.localIP().toString())) return true;
  LOG_EF("Socket rejected: origin %s does not match host %s\n", origin.c_str(), host.c_str());
  return false;
}
void SocketEmitter::begin() {
  sockServer.onValidateHttpHeader(validateSocketHeader, nullptr, 0);
  sockServer.begin();
  // Un client disparu sans fermer sa connexion (téléphone sorti du Wi-Fi) remplit le tampon d'émission
  // TCP, puis chaque écriture vers lui bloque loop() jusqu'à plusieurs secondes : il doit être détecté
  // et déconnecté vite (environ 20 s au lieu de 50 s avec un ping toutes les 20 s et 3 essais de 10 s).
  sockServer.enableHeartbeat(10000, 5000, 2);
  sockServer.onEvent(this->wsEvent);
  LOG_DLN("Socket Server Started...");
  //settings.printAvailHeap();
}
void SocketEmitter::loop() {
  this->initClients();
  sockServer.loop();  
}
JsonSockEvent *SocketEmitter::beginEmit(const char *evt) {
  this->json.beginEvent(&sockServer, evt, g_response, sizeof(g_response));
  return &this->json;
}
void SocketEmitter::endEmit(uint8_t num) { this->json.endEvent(num); sockServer.loop(); }
void SocketEmitter::endEmitRoom(uint8_t room) {
  if(room < SOCK_MAX_ROOMS) {
    room_t *r = &this->rooms[room];
    for(uint8_t i = 0; i < sizeof(r->clients); i++) {
      if(r->clients[i] != 255) this->json.endEvent(r->clients[i]);
    }
  }
}
uint8_t SocketEmitter::activeClients(uint8_t room) {
  if(room < SOCK_MAX_ROOMS) return this->rooms[room].activeClients();
  return 0;
}
void SocketEmitter::initClients() {
  for(uint8_t i = 0; i < sizeof(this->newClients); i++) {
    uint8_t num = this->newClients[i];
    if(num != 255) {
      if(sockServer.clientIsConnected(num)) {
        LOG_DF("Initializing Socket Client %u\n", num);
        esp_task_wdt_reset();
        settings.emitSockets(num);
        somfy.emitState(num);
        git.emitUpdateCheck(num);
        net.emitSockets(num);
        esp_task_wdt_reset();
      }
      this->newClients[i] = 255;
    }
  }
}
void SocketEmitter::delayInit(uint8_t num) {
  for(uint8_t i=0; i < sizeof(this->newClients); i++) {
    if(this->newClients[i] == num) break;
    else if(this->newClients[i] == 255) {
      this->newClients[i] = num;
      break;
    }
  }
}
void SocketEmitter::end() { 
  sockServer.close(); 
  for(uint8_t i = 0; i < SOCK_MAX_ROOMS; i++)
    this->rooms[i].clear();
}
void SocketEmitter::disconnect() { sockServer.disconnect(); }
void SocketEmitter::wsEvent(uint8_t num, WStype_t type, uint8_t *payload, size_t length) {
    switch(type) {
        case WStype_ERROR:
            if(length > 0)
              LOG_EF("Socket Error: %s\n", payload);
            else
              LOG_ELN("Socket Error: \n");
            break;
        case WStype_DISCONNECTED:
            if(length > 0)
              LOG_IF("Socket [%u] Disconnected!\n [%s]", num, payload);
            else
              LOG_IF("Socket [%u] Disconnected!\n", num);
            for(uint8_t i = 0; i < SOCK_MAX_ROOMS; i++) {
              sockEmit.rooms[i].leave(num);
            }
            break;
        case WStype_CONNECTED:
            {
                IPAddress ip = sockServer.remoteIP(num);
                LOG_IF("Socket [%u] Connected from %d.%d.%d.%d\n", num, ip[0], ip[1], ip[2], ip[3]);
                // Le jeton d'API est transmis dans l'URL du handshake (?apikey=...) : sans jeton valide
                // le client est déconnecté avant tout envoi d'état.
                char token[65] = "";
                const char *q = strstr((const char *)payload, "apikey=");
                if(q) {
                  q += 7;
                  size_t i = 0;
                  while(q[i] != '\0' && q[i] != '&' && i < sizeof(token) - 1) { token[i] = q[i]; i++; }
                  token[i] = '\0';
                }
                if(!webServer.isTokenValid(ip, token, false)) {
                  LOG_EF("Socket [%u] rejected: invalid API key\n", num);
                  sockServer.disconnect(num);
                  break;
                }
                // Send all the current shade settings to the client.
                sockServer.sendTXT(num, "Connected");
                //sockServer.loop();
                sockEmit.delayInit(num);
            }
            break;
        case WStype_TEXT:
            if(strncmp((char *)payload, "join:", 5) == 0) {
              // In this instance the client wants to join a room.  Let's do some
              // work to get the ordinal of the room that the client wants to join.
              uint8_t roomNum = atoi((char *)&payload[5]);
              LOG_DF("Client %u joining room %u\n", num, roomNum);
              if(roomNum < SOCK_MAX_ROOMS) sockEmit.rooms[roomNum].join(num);
            }
            else if(strncmp((char *)payload, "leave:", 6) == 0) {
              uint8_t roomNum = atoi((char *)&payload[6]);
              LOG_DF("Client %u leaving room %u\n", num, roomNum);
              if(roomNum < SOCK_MAX_ROOMS) sockEmit.rooms[roomNum].leave(num);
            }
            else {
              LOG_DF("Socket [%u] text: %s\n", num, payload);
            }
            // send message to client
            // webSocket.sendTXT(num, "message here");

            // send data to all connected clients
            // sockServer.broadcastTXT("message here");
            break;
        case WStype_BIN:
            LOG_DF("[%u] get binary length: %u\n", num, length);
            //hexdump(payload, length);

            // send message to client
            // sockServer.sendBIN(num, payload, length);
            break;
        case WStype_PONG:
            //LOG_DF("Pong from %u\n", num);
            break;
        case WStype_PING:
            //LOG_DF("Ping from %u\n", num);
            break;
        default:
            break;
    }  
}
