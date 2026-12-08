// Tests hôte des primitives de ConfigFile (format texte à champs de largeur fixe de shades.cfg et des
// sauvegardes). Le code testé est extrait de ConfigFile.h / ConfigFile.cpp par run.sh.
#include <Arduino.h>
#include <LittleFS.h>
#include <cmath>
#include <string>
#include "Log.h"
#include "Utils.h"
#include "configfile_decl.inc"

HostFS LittleFS;
struct { char serverId[10] = ""; } settings;

#include "configfile_impl.inc"

static int failures = 0;
static int checks = 0;
#define CHECK(cond) do { checks++; if(!(cond)) { failures++; printf("ÉCHEC %s:%d : %s\n", __FILE__, __LINE__, #cond); } } while(0)
#define CHECK_STR(a, b) do { checks++; if(strcmp((a), (b)) != 0) { failures++; printf("ÉCHEC %s:%d : \"%s\" != \"%s\"\n", __FILE__, __LINE__, (a), (b)); } } while(0)

struct TestFile : public ConfigFile {
  using ConfigFile::begin;
  size_t pos() { return this->file.position(); }
};

static const char *NAME20 = "Volet chambre nord12"; // 20 caractères : remplit exactement name[21]
static const char *HOST31 = "espsomfy-salon-rez-de-chaussee1"; // 31 caractères : remplit hostname[32]

// Séquence représentative du format : en-tête, enregistrement de pièce et tous les types de champs.
// Les valeurs restent dans les largeurs prévues, le fichier produit doit donc être identique octet
// pour octet à celui des versions publiées (UPSTREAM_SAMPLE).
static void writeSample(TestFile &f) {
  config_header_t hdr;
  hdr.version = 24; hdr.length = SHADE_HDR_SIZE;
  hdr.roomRecordSize = ROOM_REC_SIZE; hdr.roomRecords = 2;
  hdr.shadeRecordSize = SHADE_REC_SIZE; hdr.shadeRecords = 32;
  hdr.groupRecordSize = GROUP_REC_SIZE; hdr.groupRecords = 16;
  hdr.repeaterRecordSize = REPEATER_REC_SIZE; hdr.repeaterRecords = 1;
  hdr.settingsRecordSize = 245; hdr.netRecordSize = 1234; hdr.transRecordSize = TRANS_REC_SIZE;
  f.writeHeader(hdr);
  // Pièce : id, nom pleine longueur, ordre de tri.
  f.writeUInt8(1); f.writeString(NAME20, 21); f.writeUInt8(0, CFG_REC_END);
  // Pièce : nom vide.
  f.writeUInt8(2); f.writeString("", 21); f.writeUInt8(255, CFG_REC_END);
  f.writeUInt8(0); f.writeUInt8(255);
  f.writeUInt16(0); f.writeUInt16(65535);
  f.writeUInt32(0); f.writeUInt32(16777215); f.writeUInt32(2147483647);
  f.writeInt8(-128); f.writeInt8(127); f.writeInt8(-1);
  f.writeBool(true); f.writeBool(false);
  f.writeFloat(-1.0f, 5); f.writeFloat(100.0f, 5); f.writeFloat(47.25f, 5);
  f.writeFloat(433.42f, 3); f.writeFloat(99.97f, 2);
  f.writeVarString(HOST31); f.writeVarString(""); f.writeVarString("pool.ntp.org");
  f.writeVarString("CET-1CEST,M3.5.0,M10.5.0/3");
  f.writeUInt8(42, CFG_REC_END);
}

static void checkSample(TestFile &f) {
  CHECK(f.readHeader());
  CHECK(f.pos() == SHADE_HDR_SIZE);
  CHECK(f.header.version == 24);
  CHECK(f.header.length == SHADE_HDR_SIZE);
  CHECK(f.header.roomRecordSize == ROOM_REC_SIZE);
  CHECK(f.header.roomRecords == 2);
  CHECK(f.header.shadeRecordSize == SHADE_REC_SIZE);
  CHECK(f.header.shadeRecords == 32);
  CHECK(f.header.groupRecordSize == GROUP_REC_SIZE);
  CHECK(f.header.groupRecords == 16);
  CHECK(f.header.repeaterRecordSize == REPEATER_REC_SIZE);
  CHECK(f.header.repeaterRecords == 1);
  CHECK(f.header.settingsRecordSize == 245);
  CHECK(f.header.netRecordSize == 1234);
  CHECK(f.header.transRecordSize == TRANS_REC_SIZE);
  CHECK_STR(f.header.serverId, "a1b2c3d4e");
  char name[21];
  size_t start = f.pos();
  CHECK(f.readUInt8(99) == 1);
  CHECK(f.readString(name, sizeof(name))); CHECK_STR(name, NAME20);
  CHECK(f.readUInt8(99) == 0);
  CHECK(f.pos() - start == ROOM_REC_SIZE);
  start = f.pos();
  CHECK(f.readUInt8(99) == 2);
  CHECK(f.readString(name, sizeof(name))); CHECK_STR(name, "");
  CHECK(f.readUInt8(99) == 255);
  CHECK(f.pos() - start == ROOM_REC_SIZE);
  CHECK(f.readUInt8(99) == 0); CHECK(f.readUInt8(99) == 255);
  CHECK(f.readUInt16(99) == 0); CHECK(f.readUInt16(99) == 65535);
  CHECK(f.readUInt32(99) == 0); CHECK(f.readUInt32(99) == 16777215); CHECK(f.readUInt32(99) == 2147483647);
  CHECK(f.readInt8(99) == -128); CHECK(f.readInt8(99) == 127); CHECK(f.readInt8(99) == -1);
  CHECK(f.readBool(false) == true); CHECK(f.readBool(true) == false);
  CHECK(f.readFloat(9) == -1.0f); CHECK(f.readFloat(9) == 100.0f); CHECK(f.readFloat(9) == 47.25f);
  CHECK(fabsf(f.readFloat(9) - 433.42f) < 0.0005f); CHECK(fabsf(f.readFloat(9) - 99.97f) < 0.005f);
  char host[32], ntp[65], tz[65];
  CHECK(f.readVarString(host, sizeof(host))); CHECK_STR(host, HOST31);
  CHECK(f.readVarString(host, sizeof(host))); CHECK_STR(host, "");
  CHECK(f.readVarString(ntp, sizeof(ntp))); CHECK_STR(ntp, "pool.ntp.org");
  CHECK(f.readVarString(tz, sizeof(tz))); CHECK_STR(tz, "CET-1CEST,M3.5.0,M10.5.0/3");
  CHECK(f.readUInt8(99) == 42);
  CHECK(f.pos() == LittleFS.files["/sample.cfg"].size());
}

// Échantillon écrit par le firmware publié (rstrouse/ESPSomfy-RTS eb75868) avec writeSample() :
// tout lecteur doit le relire, tout écrivain doit le reproduire à l'identique.
static const char UPSTREAM_SAMPLE[] =
#include "upstream_sample.inc"
;

static void testUpstreamFormat() {
  settings = {};
  strcpy(settings.serverId, "a1b2c3d4e");
  TestFile w;
  CHECK(w.begin("/sample.cfg", false));
  writeSample(w);
  w.end();
  const std::string &written = LittleFS.files["/sample.cfg"];
  if(getenv("DUMP_SAMPLE")) {
    for(char c : written) {
      if(c == '\n') printf("\\n\"\n\"");
      else if(c == '"') printf("\\\"");
      else putchar(c);
    }
    return;
  }
  CHECK(written == std::string(UPSTREAM_SAMPLE, sizeof(UPSTREAM_SAMPLE) - 1));
  TestFile r;
  CHECK(r.begin("/sample.cfg", true));
  checkSample(r);
  r.end();
  // Relecture du fichier publié lui-même.
  LittleFS.files["/sample.cfg"] = std::string(UPSTREAM_SAMPLE, sizeof(UPSTREAM_SAMPLE) - 1);
  CHECK(r.begin("/sample.cfg", true));
  checkSample(r);
  r.end();
}

// Valeurs hors largeur : tronquées à l'écriture sans casser l'alignement des champs suivants.
static void testOverflow() {
  TestFile w;
  CHECK(w.begin("/long.cfg", false));
  w.writeString("Un nom de volet beaucoup trop long", 21);
  w.writeUInt8(7);
  w.writeString("", 21, CFG_REC_END);
  w.end();
  CHECK(LittleFS.files["/long.cfg"].size() == 21 + 4 + 21);
  TestFile r;
  CHECK(r.begin("/long.cfg", true));
  char name[21];
  CHECK(r.readString(name, sizeof(name))); CHECK_STR(name, "Un nom de volet beau");
  CHECK(r.readUInt8(99) == 7);
  CHECK(r.readString(name, sizeof(name))); CHECK_STR(name, "");
  r.end();
  // Champ trop large dans le fichier (écrit par une version qui ne tronquait pas) : le surplus est
  // ignoré, le séparateur consommé, le tampon reste terminé.
  LittleFS.files["/long.cfg"] = "Un nom de volet beaucoup trop long,  7,\"" + std::string(40, 'x') + "\", 9,";
  CHECK(r.begin("/long.cfg", true));
  CHECK(r.readString(name, sizeof(name))); CHECK_STR(name, "Un nom de volet beau");
  CHECK(r.readUInt8(99) == 7);
  char ip[24];
  CHECK(r.readVarString(ip, sizeof(ip))); CHECK(strlen(ip) == sizeof(ip) - 1);
  CHECK(r.readUInt8(99) == 9);
  r.end();
}

// Fin de fichier : la lecture échoue et la valeur par défaut est rendue.
static void testEof() {
  LittleFS.files["/eof.cfg"] = "  1,";
  TestFile r;
  CHECK(r.begin("/eof.cfg", true));
  CHECK(r.readUInt8(99) == 1);
  CHECK(r.readUInt8(99) == 99);
  CHECK(r.readUInt16(1234) == 1234);
  r.end();
}

int main() {
  testUpstreamFormat();
  if(getenv("DUMP_SAMPLE")) return 0;
  testOverflow();
  testEof();
  printf("%d vérifications, %d échec(s)\n", checks, failures);
  return failures ? 1 : 0;
}
