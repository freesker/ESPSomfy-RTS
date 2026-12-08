#ifndef GITOTA_H
#define GITOTA_H
#include <Arduino.h>
#include <ArduinoJson.h>
#include <time.h>
#include "ConfigSettings.h"
#include "WResp.h"

#define GIT_MAX_RELEASES 5
#define GIT_STATUS_READY 0
#define GIT_STATUS_CHECK 1
#define GIT_AWAITING_UPDATE 2
#define GIT_UPDATING 3
#define GIT_UPDATE_COMPLETE 4
#define GIT_UPDATE_CANCELLING 5
#define GIT_UPDATE_CANCELLED 6
#define GIT_AWAITING_RECOVERY 7 // /recoverFilesystem accepté, exécuté par loop()

class GitRelease {
  public:
    uint64_t id = 0;
    bool draft = false;
    bool preRelease = false;
    bool main = false;
    bool hasFS = false;
    char hwVersions[128] = "";
    char fwDigest[65] = ""; // SHA-256 publié par GitHub pour le firmware de cette puce
    char fsDigest[65] = ""; // SHA-256 publié pour l'image LittleFS
    time_t releaseDate;
    char name[32] = "";   
    appver_t version;
    void setAssetProperty(const char *key, const char *val);
    void toJSON(JsonResponse &json);
};
class GitRepo {
  public:
    int16_t getReleases(uint8_t num = GIT_MAX_RELEASES);
    GitRelease releases[GIT_MAX_RELEASES + 1];
    void toJSON(JsonResponse &json);
};
class GitUpdater {
  public:
    bool lockFS = false;
    bool canCancel = true;
    uint8_t status = 0;
    uint32_t lastCheck = 0;
    bool updateAvailable = false;
    bool inetAvailable = false;
    appver_t latest;
    char targetFwDigest[65] = "";
    char targetFsDigest[65] = "";
    char expectedDigest[65] = "";
    static const char *firmwareFileName();
    bool findReleaseDigests(const char *name, char *fwDigest, char *fsDigest);
    bool cancelled = false;
    int16_t error = 0;
    char targetRelease[32];
    char currentFile[64] = "";
    char baseUrl[128] = "";
    int partition = 0;
    void checkForUpdate();
    bool beginUpdate(const char *release);
    int16_t downloadFile();
    void setFirmwareFile();
    void setCurrentRelease(GitRepo &repo);
    void loop();
    void toJSON(JsonResponse &json);
    bool recoverFilesystem();
    int checkInternet();
    void emitUpdateCheck(uint8_t num=255);
    void emitDownloadProgress(size_t total, size_t loaded, const char *evt = "updateProgress");
    void emitDownloadProgress(uint8_t num, size_t total, size_t loaded, const char *evt = "updateProgress");    
};
// Démontage et remontage de LittleFS autour de l'écriture de son image (OTA GitHub ou upload web).
void unmountForFilesystemUpdate();
void remountAfterFilesystemUpdate();
#endif
